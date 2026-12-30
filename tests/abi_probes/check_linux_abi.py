#!/usr/bin/env python3
"""Compile and run linux_abi_probe.c against real x86_64 and aarch64 glibc/kernel headers,
then verify every constant, syscall number, struct size, alignment, and offset in
stdlib/std/sys/posix.agni and stdlib/std/fs/root.agni.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any


REPO_ROOT = Path(__file__).resolve().parents[2]
PROBE_C = Path(__file__).resolve().parent / "linux_abi_probe.c"
INVENTORY_JSON = Path(__file__).resolve().parent / "inventory.json"
POSIX_AGNI = REPO_ROOT / "stdlib" / "std" / "sys" / "posix.agni"
FS_ROOT_AGNI = REPO_ROOT / "stdlib" / "std" / "fs" / "root.agni"


def to_wsl_path(path: Path) -> str:
    resolved = str(path.resolve()).replace("\\", "/")
    if len(resolved) >= 2 and resolved[1] == ":":
        return f"/mnt/{resolved[0].lower()}{resolved[2:]}"
    return resolved


def run_probe_for_arch(arch: str, use_wsl: bool, sysroot: str) -> dict[str, Any]:
    if use_wsl:
        wsl_src = to_wsl_path(PROBE_C)
        tmp_bin = f"/tmp/agni_linux_abi_probe_{arch}"
        if arch == "x86_64":
            compile_cmd = f"gcc -std=c11 -Wall -Wextra -Werror -o {tmp_bin} '{wsl_src}'"
            run_cmd = tmp_bin
        elif arch == "aarch64":
            compile_cmd = (
                f"aarch64-linux-gnu-gcc -std=c11 -Wall -Wextra -Werror -o {tmp_bin} '{wsl_src}'"
            )
            run_cmd = f"qemu-aarch64 -L '{sysroot}' {tmp_bin}"
        else:
            raise ValueError(f"unsupported arch: {arch}")
        cmd = [
            "wsl",
            "bash",
            "-lc",
            f"set -euo pipefail; trap 'rm -f {tmp_bin}' EXIT; {compile_cmd}; {run_cmd}",
        ]
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    else:
        with tempfile.TemporaryDirectory(prefix=f"agni_abi_{arch}_") as tmp:
            bin_path = Path(tmp) / f"probe_{arch}"
            if arch == "x86_64":
                cc = ["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-o", str(bin_path), str(PROBE_C)]
                run = [str(bin_path)]
            elif arch == "aarch64":
                cc = [
                    "aarch64-linux-gnu-gcc",
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-o",
                    str(bin_path),
                    str(PROBE_C),
                ]
                run = ["qemu-aarch64", "-L", sysroot, str(bin_path)]
            else:
                raise ValueError(f"unsupported arch: {arch}")
            cproc = subprocess.run(cc, capture_output=True, text=True, check=False)
            if cproc.returncode != 0:
                raise RuntimeError(f"compile failed ({arch}):\n{cproc.stderr}")
            proc = subprocess.run(run, capture_output=True, text=True, check=False)

    if proc.returncode != 0:
        raise RuntimeError(f"probe failed ({arch}):\n{proc.stderr}\n{proc.stdout}")
    return json.loads(proc.stdout)


def parse_int(expr: str) -> int:
    s = expr.strip().rstrip(";").strip()
    if s.startswith("0x") or s.startswith("0X"):
        return int(s, 16)
    return int(s, 10)


def extract_regex_int(text: str, pattern: str, label: str) -> int:
    m = re.search(pattern, text, re.S)
    if not m:
        raise AssertionError(f"could not extract {label} using pattern: {pattern}")
    return parse_int(m.group(1))


def extract_arch_fn_int(text: str, fn_name: str, arch: str, os_name: str = "linux") -> int:
    # Try arch-specific first
    pat_arch = (
        rf'@target::os\("{os_name}"\)\s+@target::arch\("{arch}"\)\s+'
        rf'(?:pub\(pkg\)\s+|pub\s+)?fn\s+{re.escape(fn_name)}\(\)[^{{]*\{{\s*return\s+(-?(?:0x[0-9a-fA-F]+|\d+))\s*;'
    )
    m = re.search(pat_arch, text, re.S)
    if m:
        return parse_int(m.group(1))
    # Fallback to OS-only
    pat_os = (
        rf'@target::os\("{os_name}"\)\s+'
        rf'(?:pub\(pkg\)\s+|pub\s+)?fn\s+{re.escape(fn_name)}\(\)[^{{]*\{{\s*return\s+(-?(?:0x[0-9a-fA-F]+|\d+))\s*;'
    )
    m = re.search(pat_os, text, re.S)
    if m:
        return parse_int(m.group(1))
    raise AssertionError(f"could not extract {fn_name} for {os_name}/{arch}")


def extract_os_const_int(text: str, const_name: str, os_name: str = "linux") -> int:
    pat_os = (
        rf'@target::os\("{os_name}"\)\s+'
        rf'(?:pub\(pkg\)\s+|pub\s+)?const\s+{re.escape(const_name)}\s*:\s*[^=]+=\s*(-?(?:0x[0-9a-fA-F]+|\d+))\s*;'
    )
    m = re.search(pat_os, text, re.S)
    if m:
        return parse_int(m.group(1))
    pat_plain = rf'(?:pub\(pkg\)\s+|pub\s+)?const\s+{re.escape(const_name)}\s*:\s*[^=]+=\s*(-?(?:0x[0-9a-fA-F]+|\d+))\s*;'
    m = re.search(pat_plain, text, re.S)
    if m:
        return parse_int(m.group(1))
    raise AssertionError(f"could not extract const {const_name} for {os_name}")


def extract_stat_layout(text: str, fn_name: str, struct_name: str, arch: str) -> dict[str, Any]:
    pat = (
        rf'@target::os\("linux"\)\s+@target::arch\("{arch}"\)\s+'
        rf'fn\s+{re.escape(fn_name)}\(\):\s*{re.escape(struct_name)}\s*\{{(.*?)\n\}}'
    )
    m = re.search(pat, text, re.S)
    if not m:
        raise AssertionError(f"could not extract {fn_name} for linux/{arch}")
    body = m.group(1)
    out: dict[str, Any] = {}
    for fm in re.finditer(r'(\w+)\s*:\s*(true|false|\d+)', body):
        key, val = fm.group(1), fm.group(2)
        if val in ("true", "false"):
            out[key] = val == "true"
        else:
            out[key] = int(val)
    return out


def extract_open_flags(text: str) -> dict[str, int]:
    m = re.search(
        r'@target::os\("linux"\)\s+fn\s+open_flags\(\):\s*OpenFlags\s*\{(.*?)\n\}',
        text,
        re.S,
    )
    if not m:
        raise AssertionError("could not extract linux open_flags()")
    return {k: int(v) for k, v in re.findall(r'(\w+)\s*:\s*(\d+)', m.group(1))}


def check_eq(errors: list[str], label: str, actual: Any, expected: Any) -> None:
    if actual != expected:
        errors.append(f"{label}: stdlib={actual!r} != target_header={expected!r}")


def check_arch(arch: str, probe: dict[str, Any], inventory: dict[str, Any], posix_txt: str, fs_txt: str) -> list[str]:
    errors: list[str] = []
    c = probe["constants"]
    s = probe["structs"]
    prefix = f"[{arch}]"

    # Inventory completeness check
    for st_name in inventory["checked_structs"]:
        if st_name not in s:
            errors.append(f"{prefix} missing probed struct: {st_name}")

    # Legacy syscall absence check on aarch64
    if arch == "aarch64":
        for leg in inventory["forbidden_aarch64_legacy_syscalls"]:
            if probe["legacy_syscalls_present"].get(leg, False):
                errors.append(f"{prefix} unexpected legacy syscall present: {leg}")
    for mod_sys in inventory["required_modern_syscalls"]:
        if mod_sys not in c:
            errors.append(f"{prefix} missing required modern syscall: {mod_sys}")

    # Verify posix.agni does not declare legacy x86-only syscall numbers
    if re.search(r'\bsyscall\s*\(\s*(?:2|4|6|83|87|213|232|7|57)\b', posix_txt):
        errors.append(f"{prefix} posix.agni invokes a hardcoded legacy x86_64 syscall number")

    # ---- Epoll layout & constants ----
    ep_words = extract_regex_int(
        posix_txt,
        rf'@target::os\("linux"\)\s+@target::arch\("{arch}"\)\s+pub\(pkg\)\s+const\s+EPOLL_EVENT_WORDS:\s*usize\s*=\s*(\d+);',
        "EPOLL_EVENT_WORDS",
    )
    ep = s["epoll_event"]
    check_eq(errors, f"{prefix} EPOLL_EVENT_WORDS * 4 vs sizeof(epoll_event)", ep_words * 4, ep["size"])
    check_eq(errors, f"{prefix} epoll_event.events.offset", 0, ep["fields"]["events"]["offset"])
    check_eq(errors, f"{prefix} epoll_event.events.size", 4, ep["fields"]["events"]["size"])
    check_eq(errors, f"{prefix} epoll_event.data.size", 8, ep["fields"]["data"]["size"])
    if arch == "aarch64":
        check_eq(errors, f"{prefix} sizeof(epoll_event)", ep["size"], 16)
        check_eq(errors, f"{prefix} alignof(epoll_event)", ep["align"], 8)
        check_eq(errors, f"{prefix} epoll_event.data.offset", ep["fields"]["data"]["offset"], 8)
        # Ensure EpollEvent has events: u32, pad: u32, data: u64
        m_ep = re.search(
            r'@target::os\("linux"\)\s+@target::arch\("aarch64"\)\s+c\s+struct\s+EpollEvent\s*\{(.*?)\}',
            posix_txt,
            re.S,
        )
        if not m_ep:
            errors.append(f"{prefix} missing linux/aarch64 c struct EpollEvent")
        else:
            body = m_ep.group(1)
            for field_pat in (r'events\s*:\s*u32', r'pad\s*:\s*u32', r'data\s*:\s*u64'):
                if not re.search(field_pat, body):
                    errors.append(f"{prefix} EpollEvent missing {field_pat}")
        m_pack = re.search(
            r'@target::os\("linux"\)\s+@target::arch\("aarch64"\)\s+fn\s+epoll_event_pack\([^)]*\):\s*EpollEvent\s*\{(.*?)\}',
            posix_txt,
            re.S,
        )
        if not m_pack or "pad: 0" not in m_pack.group(1):
            errors.append(f"{prefix} epoll_event_pack must explicitly initialize pad: 0")
    else:
        check_eq(errors, f"{prefix} sizeof(epoll_event)", ep["size"], 12)
        check_eq(errors, f"{prefix} epoll_event.data.offset", ep["fields"]["data"]["offset"], 4)

    # Disallow unaligned casts to EpollEvent
    if re.search(r'\.cast<\s*EpollEvent\b', posix_txt):
        errors.append(f"{prefix} posix.agni contains unsafe cast to EpollEvent")

    # Check zero-capacity guard exists in epoll_wait_tokens & epoll_wait_events
    for fn_name in ("epoll_wait_tokens", "epoll_wait_events"):
        m_fn = re.search(rf'pub\(pkg\)\s+fn\s+{fn_name}\(.*?\n\}}', posix_txt, re.S)
        if not m_fn:
            errors.append(f"{prefix} missing {fn_name}")
        elif not re.search(r'if\s*\(\s*max\s*==\s*0\s*\)\s*\{\s*return\s+ok\(0\);', m_fn.group(0)):
            errors.append(f"{prefix} {fn_name} missing zero-capacity guard before epoll_wait")

    # ---- Epoll / eventfd / timerfd constants ----
    for cname in ("EPOLL_CLOEXEC", "EPOLL_CTL_ADD", "EPOLL_CTL_DEL", "EPOLLIN", "EPOLLONESHOT", "EFD_CLOEXEC", "EFD_NONBLOCK", "TFD_CLOEXEC", "CLOCK_MONOTONIC"):
        check_eq(errors, f"{prefix} {cname}", extract_os_const_int(posix_txt, cname), c[cname])

    # Check epoll_ctl_events inline constants (EPOLLRDHUP=8192, EPOLLOUT=4)
    check_eq(errors, f"{prefix} EPOLLRDHUP", 8192, c["EPOLLRDHUP"])
    check_eq(errors, f"{prefix} EPOLLOUT", 4, c["EPOLLOUT"])
    check_eq(errors, f"{prefix} EPOLL_CTL_MOD", 3, c["EPOLL_CTL_MOD"])
    check_eq(errors, f"{prefix} EPOLLPRI", 2, c["EPOLLPRI"])
    check_eq(errors, f"{prefix} EPOLLERR", 8, c["EPOLLERR"])
    check_eq(errors, f"{prefix} EPOLLHUP", 16, c["EPOLLHUP"])

    # ---- Stat / Dirent layouts ----
    st = s["stat"]
    de = s["dirent"]
    stat_bytes = extract_os_const_int(posix_txt, "STAT_BYTES")
    if stat_bytes < st["size"]:
        errors.append(f"{prefix} STAT_BYTES ({stat_bytes}) < sizeof(struct stat) ({st['size']})")
    check_eq(errors, f"{prefix} struct stat.st_mtim.size", st["fields"]["st_mtim"]["size"], 16)
    check_eq(errors, f"{prefix} struct stat.st_mode.size", st["fields"]["st_mode"]["size"], 4)
    check_eq(errors, f"{prefix} struct stat.st_size.size", st["fields"]["st_size"]["size"], 8)
    check_eq(errors, f"{prefix} struct stat.st_dev.offset", st["fields"]["st_dev"]["offset"], 0)

    sl = extract_stat_layout(posix_txt, "stat_layout", "StatLayout", arch)
    check_eq(errors, f"{prefix} posix StatLayout.mode", sl["mode"], st["fields"]["st_mode"]["offset"])
    check_eq(errors, f"{prefix} posix StatLayout.mode16", sl["mode16"], st["fields"]["st_mode"]["size"] == 2)
    check_eq(errors, f"{prefix} posix StatLayout.size", sl["size"], st["fields"]["st_size"]["offset"])
    check_eq(errors, f"{prefix} posix StatLayout.mtime", sl["mtime"], st["fields"]["st_mtim"]["offset"])
    check_eq(errors, f"{prefix} posix StatLayout.dtype", sl["dtype"], de["fields"]["d_type"]["offset"])
    check_eq(errors, f"{prefix} posix StatLayout.dname", sl["dname"], de["fields"]["d_name"]["offset"])
    check_eq(errors, f"{prefix} posix StatLayout.dev_len", sl["dev_len"], st["fields"]["st_dev"]["size"])
    check_eq(errors, f"{prefix} posix StatLayout.ino", sl["ino"], st["fields"]["st_ino"]["offset"])
    check_eq(errors, f"{prefix} posix StatLayout.ino_len", sl["ino_len"], st["fields"]["st_ino"]["size"])

    fsl = extract_stat_layout(fs_txt, "p_stat_layout", "PosixStatLayout", arch)
    check_eq(errors, f"{prefix} fs PosixStatLayout.mode", fsl["mode"], st["fields"]["st_mode"]["offset"])
    check_eq(errors, f"{prefix} fs PosixStatLayout.mode16", fsl["mode16"], st["fields"]["st_mode"]["size"] == 2)
    check_eq(errors, f"{prefix} fs PosixStatLayout.size", fsl["size"], st["fields"]["st_size"]["offset"])
    check_eq(errors, f"{prefix} fs PosixStatLayout.mtime", fsl["mtime"], st["fields"]["st_mtim"]["offset"])
    check_eq(errors, f"{prefix} fs PosixStatLayout.dtype", fsl["dtype"], de["fields"]["d_type"]["offset"])
    check_eq(errors, f"{prefix} fs PosixStatLayout.dname", fsl["dname"], de["fields"]["d_name"]["offset"])

    # ---- Open flags ----
    of = extract_open_flags(posix_txt)
    check_eq(errors, f"{prefix} posix O_CREAT", of["creat"], c["O_CREAT"])
    check_eq(errors, f"{prefix} posix O_EXCL", of["excl"], c["O_EXCL"])
    check_eq(errors, f"{prefix} posix O_TRUNC", of["trunc"], c["O_TRUNC"])
    check_eq(errors, f"{prefix} posix O_APPEND", of["append"], c["O_APPEND"])
    check_eq(errors, f"{prefix} posix O_CLOEXEC", of["cloexec"], c["O_CLOEXEC"])
    check_eq(errors, f"{prefix} posix O_DIRECTORY", extract_arch_fn_int(posix_txt, "o_directory", arch), c["O_DIRECTORY"])
    check_eq(errors, f"{prefix} posix O_NOFOLLOW", extract_arch_fn_int(posix_txt, "o_nofollow", arch), c["O_NOFOLLOW"])
    check_eq(errors, f"{prefix} posix O_PATH", extract_arch_fn_int(posix_txt, "o_path", arch), c["O_PATH"])
    check_eq(errors, f"{prefix} posix O_NONBLOCK", extract_arch_fn_int(posix_txt, "sock_o_nonblock", arch), c["O_NONBLOCK"])

    check_eq(errors, f"{prefix} fs p_o_creat", extract_arch_fn_int(fs_txt, "p_o_creat", arch), c["O_CREAT"])
    check_eq(errors, f"{prefix} fs p_o_excl", extract_arch_fn_int(fs_txt, "p_o_excl", arch), c["O_EXCL"])
    check_eq(errors, f"{prefix} fs p_o_trunc", extract_arch_fn_int(fs_txt, "p_o_trunc", arch), c["O_TRUNC"])
    check_eq(errors, f"{prefix} fs p_o_append", extract_arch_fn_int(fs_txt, "p_o_append", arch), c["O_APPEND"])
    check_eq(errors, f"{prefix} fs p_o_cloexec", extract_arch_fn_int(fs_txt, "p_o_cloexec", arch), c["O_CLOEXEC"])
    check_eq(errors, f"{prefix} fs p_o_directory", extract_arch_fn_int(fs_txt, "p_o_directory", arch), c["O_DIRECTORY"])
    check_eq(errors, f"{prefix} fs p_o_nonblock", extract_arch_fn_int(fs_txt, "p_o_nonblock", arch), c["O_NONBLOCK"])
    check_eq(errors, f"{prefix} fs p_f_dupfd_cloexec", extract_arch_fn_int(fs_txt, "p_f_dupfd_cloexec", arch), c["F_DUPFD_CLOEXEC"])

    # ---- *at & openat2 ----
    for cname in ("AT_FDCWD", "AT_REMOVEDIR", "AT_SYMLINK_NOFOLLOW", "RESOLVE_NO_XDEV", "RESOLVE_NO_MAGICLINKS", "RESOLVE_NO_SYMLINKS", "RESOLVE_BENEATH", "RESOLVE_IN_ROOT"):
        check_eq(errors, f"{prefix} {cname}", extract_os_const_int(posix_txt, cname), c[cname])
    check_eq(errors, f"{prefix} SYS_OPENAT2", extract_os_const_int(posix_txt, "SYS_OPENAT2"), c["SYS_openat2"])
    check_eq(errors, f"{prefix} OPENAT2_HOW_SIZE", extract_os_const_int(posix_txt, "OPENAT2_HOW_SIZE"), s["open_how"]["size"])
    check_eq(errors, f"{prefix} open_how.flags.offset", 0, s["open_how"]["fields"]["flags"]["offset"])
    check_eq(errors, f"{prefix} open_how.mode.offset", 8, s["open_how"]["fields"]["mode"]["offset"])
    check_eq(errors, f"{prefix} open_how.resolve.offset", 16, s["open_how"]["fields"]["resolve"]["offset"])

    # ---- Futex ----
    check_eq(errors, f"{prefix} futex_number", extract_arch_fn_int(posix_txt, "futex_number", arch), c["SYS_futex"])
    check_eq(errors, f"{prefix} FUTEX_WAIT_PRIVATE", extract_os_const_int(posix_txt, "FUTEX_WAIT_PRIVATE"), c["FUTEX_WAIT_PRIVATE"])
    check_eq(errors, f"{prefix} FUTEX_WAKE_PRIVATE", extract_os_const_int(posix_txt, "FUTEX_WAKE_PRIVATE"), c["FUTEX_WAKE_PRIVATE"])

    # ---- Errno ----
    for cname in ("EINTR", "ENOENT", "ERANGE", "EBADF"):
        check_eq(errors, f"{prefix} {cname}", extract_os_const_int(posix_txt, cname), c[cname])
    check_eq(errors, f"{prefix} eopnotsupp", extract_arch_fn_int(posix_txt, "eopnotsupp", arch), c["EOPNOTSUPP"])
    check_eq(errors, f"{prefix} enametoolong_code", extract_arch_fn_int(posix_txt, "enametoolong_code", arch), c["ENAMETOOLONG"])
    check_eq(errors, f"{prefix} sock_eagain", extract_arch_fn_int(posix_txt, "sock_eagain", arch), c["EAGAIN"])
    check_eq(errors, f"{prefix} sock_einprogress", extract_arch_fn_int(posix_txt, "sock_einprogress", arch), c["EINPROGRESS"])
    check_eq(errors, f"{prefix} sock_ealready", extract_arch_fn_int(posix_txt, "sock_ealready", arch), c["EALREADY"])
    check_eq(errors, f"{prefix} sock_eisconn", extract_arch_fn_int(posix_txt, "sock_eisconn", arch), c["EISCONN"])
    check_eq(errors, f"{prefix} sock_enametoolong", extract_arch_fn_int(posix_txt, "sock_enametoolong", arch), c["ENAMETOOLONG"])
    check_eq(errors, f"{prefix} SOCK_EINVAL", extract_os_const_int(posix_txt, "SOCK_EINVAL"), c["EINVAL"])
    check_eq(errors, f"{prefix} fs p_enosys", extract_arch_fn_int(fs_txt, "p_enosys", arch), c["ENOSYS"])
    check_eq(errors, f"{prefix} futex ETIMEDOUT", 110, c["ETIMEDOUT"])
    check_eq(errors, f"{prefix} fs EXDEV", 18, c["EXDEV"])
    check_eq(errors, f"{prefix} fs ELOOP", 40, c["ELOOP"])
    check_eq(errors, f"{prefix} fs ENOTDIR", 20, c["ENOTDIR"])
    check_eq(errors, f"{prefix} posix EISDIR", 21, c["EISDIR"])
    check_eq(errors, f"{prefix} posix ENXIO", 6, c["ENXIO"])

    # ---- Clocks / sysconf / dlopen / flock / poll ----
    check_eq(errors, f"{prefix} monotonic_clock_id", 1, c["CLOCK_MONOTONIC"])
    check_eq(errors, f"{prefix} process_cputime_clock_id", 2, c["CLOCK_PROCESS_CPUTIME_ID"])
    check_eq(errors, f"{prefix} online_processors_name", extract_arch_fn_int(posix_txt, "online_processors_name", arch), c["_SC_NPROCESSORS_ONLN"])
    check_eq(errors, f"{prefix} rtld_flags (RTLD_NOW|RTLD_LOCAL)", extract_arch_fn_int(posix_txt, "rtld_flags", arch), c["RTLD_NOW"] | c["RTLD_LOCAL"])
    for cname in ("LOCK_SH", "LOCK_EX", "LOCK_NB", "LOCK_UN", "POLLIN", "POLLNVAL"):
        check_eq(errors, f"{prefix} {cname}", extract_os_const_int(posix_txt, cname), c[cname])
    check_eq(errors, f"{prefix} SIGKILL", 9, c["SIGKILL"])
    check_eq(errors, f"{prefix} WNOHANG", 1, c["WNOHANG"])

    # ---- Socket options ----
    for cname in ("AF_UNIX", "SOCK_STREAM", "SO_KEEPALIVE", "TCP_KEEPINTVL", "TCP_KEEPCNT", "IP_ADD_MEMBERSHIP", "IP_DROP_MEMBERSHIP", "IPV6_JOIN_GROUP", "IPV6_LEAVE_GROUP", "IP_MULTICAST_LOOP", "IP_MULTICAST_TTL"):
        check_eq(errors, f"{prefix} {cname}", extract_os_const_int(posix_txt, cname), c[cname])
    check_eq(errors, f"{prefix} SOCK_CLOEXEC_LINUX", extract_os_const_int(posix_txt, "SOCK_CLOEXEC_LINUX"), c["SOCK_CLOEXEC"])
    check_eq(errors, f"{prefix} SOCK_DGRAM_LINUX", extract_os_const_int(posix_txt, "SOCK_DGRAM_LINUX"), c["SOCK_DGRAM"])
    check_eq(errors, f"{prefix} SOCK_F_SETFD", extract_os_const_int(posix_txt, "SOCK_F_SETFD"), c["F_SETFD"])
    check_eq(errors, f"{prefix} SOCK_F_GETFL", extract_os_const_int(posix_txt, "SOCK_F_GETFL"), c["F_GETFL"])
    check_eq(errors, f"{prefix} SOCK_F_SETFL", extract_os_const_int(posix_txt, "SOCK_F_SETFL"), c["F_SETFL"])
    check_eq(errors, f"{prefix} SOCK_FD_CLOEXEC", extract_os_const_int(posix_txt, "SOCK_FD_CLOEXEC"), c["FD_CLOEXEC"])
    check_eq(errors, f"{prefix} sock_sol_socket", extract_arch_fn_int(posix_txt, "sock_sol_socket", arch), c["SOL_SOCKET"])
    check_eq(errors, f"{prefix} sock_so_error", extract_arch_fn_int(posix_txt, "sock_so_error", arch), c["SO_ERROR"])
    check_eq(errors, f"{prefix} sock_so_rcvtimeo", extract_arch_fn_int(posix_txt, "sock_so_rcvtimeo", arch), c["SO_RCVTIMEO"])
    check_eq(errors, f"{prefix} sock_so_sndtimeo", extract_arch_fn_int(posix_txt, "sock_so_sndtimeo", arch), c["SO_SNDTIMEO"])
    check_eq(errors, f"{prefix} sock_msg_nosignal", extract_arch_fn_int(posix_txt, "sock_msg_nosignal", arch), c["MSG_NOSIGNAL"])
    check_eq(errors, f"{prefix} tcp_keepidle_opt", extract_arch_fn_int(posix_txt, "tcp_keepidle_opt", arch), c["TCP_KEEPIDLE"])

    # ---- mmap / madvise / rlimit ----
    for cname in ("PROT_NONE", "PROT_READ", "PROT_WRITE", "MAP_PRIVATE", "MADV_DONTDUMP", "RLIMIT_AS", "RLIMIT_CPU", "RLIMIT_NOFILE", "RLIMIT_FSIZE"):
        check_eq(errors, f"{prefix} {cname}", extract_os_const_int(posix_txt, cname), c[cname])
    check_eq(errors, f"{prefix} map_anon", extract_arch_fn_int(posix_txt, "map_anon", arch), c["MAP_ANONYMOUS"])

    # ---- Struct sizes / offsets ----
    check_eq(errors, f"{prefix} Timespec size", 16, s["timespec"]["size"])
    check_eq(errors, f"{prefix} Timespec.tv_nsec offset", 8, s["timespec"]["fields"]["tv_nsec"]["offset"])
    check_eq(errors, f"{prefix} itimerspec size", 32, s["itimerspec"]["size"])
    check_eq(errors, f"{prefix} SockTimeval size", 16, s["timeval"]["size"])
    check_eq(errors, f"{prefix} PollFd size", 8, s["pollfd"]["size"])
    if s["pthread_attr_t"]["size"] > 64:
        errors.append(f"{prefix} pthread_attr_t size ({s['pthread_attr_t']['size']}) > posix.agni buffer (64)")
    check_eq(errors, f"{prefix} PosixSockAddrUn size", 110, s["sockaddr_un"]["size"])
    check_eq(errors, f"{prefix} sockaddr_un.sun_path offset", 2, s["sockaddr_un"]["fields"]["sun_path"]["offset"])
    check_eq(errors, f"{prefix} IpMreq size", 8, s["ip_mreq"]["size"])
    check_eq(errors, f"{prefix} Ipv6Mreq size", 20, s["ipv6_mreq"]["size"])
    check_eq(errors, f"{prefix} IoVec size", 16, s["iovec"]["size"])
    check_eq(errors, f"{prefix} MsgHdr size", 56, s["msghdr"]["size"])
    check_eq(errors, f"{prefix} MsgHdr.msg_iov offset", 16, s["msghdr"]["fields"]["msg_iov"]["offset"])
    check_eq(errors, f"{prefix} MsgHdr.msg_control offset", 32, s["msghdr"]["fields"]["msg_control"]["offset"])
    check_eq(errors, f"{prefix} MsgHdr.msg_flags offset", 48, s["msghdr"]["fields"]["msg_flags"]["offset"])
    check_eq(errors, f"{prefix} MMsgHdr size", 64, s["mmsghdr"]["size"])
    check_eq(errors, f"{prefix} MMsgHdr.msg_len offset", 56, s["mmsghdr"]["fields"]["msg_len"]["offset"])
    check_eq(errors, f"{prefix} RLimit size", 16, s["rlimit"]["size"])
    check_eq(errors, f"{prefix} inotify_event header size", 16, s["inotify_event"]["size"])
    check_eq(errors, f"{prefix} inotify_event.name offset", 16, s["inotify_event"]["fields"]["name"]["offset"])

    # ---- stat mode bits / d_type ----
    check_eq(errors, f"{prefix} S_IFMT", 61440, c["S_IFMT"])
    check_eq(errors, f"{prefix} S_IFREG", 32768, c["S_IFREG"])
    check_eq(errors, f"{prefix} S_IFDIR", 16384, c["S_IFDIR"])
    check_eq(errors, f"{prefix} S_IFLNK", 40960, c["S_IFLNK"])
    check_eq(errors, f"{prefix} DT_UNKNOWN", 0, c["DT_UNKNOWN"])
    check_eq(errors, f"{prefix} DT_DIR", 4, c["DT_DIR"])
    check_eq(errors, f"{prefix} DT_REG", 8, c["DT_REG"])
    check_eq(errors, f"{prefix} DT_LNK", 10, c["DT_LNK"])

    # ---- seek whence ----
    check_eq(errors, f"{prefix} SEEK_SET", 0, c["SEEK_SET"])
    check_eq(errors, f"{prefix} SEEK_CUR", 1, c["SEEK_CUR"])
    check_eq(errors, f"{prefix} SEEK_END", 2, c["SEEK_END"])

    return errors


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--arch", default="x86_64,aarch64", help="Comma-separated arch list")
    parser.add_argument("--sysroot", default="/usr/aarch64-linux-gnu", help="AArch64 sysroot for qemu-aarch64")
    parser.add_argument("--use-wsl", action="store_true", default=(os.name == "nt"))
    parser.add_argument("--dump-json", action="store_true")
    args = parser.parse_args()

    inventory = json.loads(INVENTORY_JSON.read_text(encoding="utf-8"))
    posix_txt = POSIX_AGNI.read_text(encoding="utf-8")
    fs_txt = FS_ROOT_AGNI.read_text(encoding="utf-8")

    arches = [a.strip() for a in args.arch.split(",") if a.strip()]
    all_errors: list[str] = []
    probes: dict[str, dict[str, Any]] = {}

    for arch in arches:
        probe = run_probe_for_arch(arch, args.use_wsl, args.sysroot)
        probes[arch] = probe
        all_errors.extend(check_arch(arch, probe, inventory, posix_txt, fs_txt))

    if args.dump_json:
        print(json.dumps(probes, indent=2))

    if all_errors:
        print(f"ABI CHECK FAILED ({len(all_errors)} mismatch(es)):", file=sys.stderr)
        for e in all_errors:
            print(f"  - {e}", file=sys.stderr)
        return 1

    print(f"ABI CHECK OK: {', '.join(arches)} ({len(inventory['checked_structs'])} structs, all constants & syscalls verified)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
