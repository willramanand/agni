"""Compare the private socket helpers against the host SDK without exporting test hooks."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


def reference(compiler, output, source):
    cache = compiler.parent / "CMakeCache.txt"
    values = {}
    if cache.exists():
        values = dict(re.findall(r"^(CRUX_CLANG|CRUX_HOST_INCLUDE|CRUX_HOST_LIB):\w+=(.*)$",
                                 cache.read_text(encoding="utf-8"), re.M))
    clang = values.get("CRUX_CLANG") or shutil.which("clang")
    if not clang:
        raise RuntimeError("native socket tests need clang and the host SDK")
    env = os.environ.copy()
    for key in ("INCLUDE", "LIB"):
        if values.get("CRUX_HOST_" + key):
            env[key] = values["CRUX_HOST_" + key]
    exe = output / ("socket_sdk.exe" if os.name == "nt" else "socket_sdk")
    subprocess.run([clang, "-std=c11", str(source), "-o", str(exe)],
                   cwd=output, env=env, check=True, timeout=60)
    lines = subprocess.check_output([str(exe)], text=True, cwd=output, timeout=10)
    return dict(line.split() for line in lines.splitlines())


def program(net, sdk, host=sys.platform):
    """Use the implementation's records and address conversions inside a private test unit."""
    windows = host == "win32"
    darwin = host == "darwin"
    tcp, udp, abi = [(net / (name + ".agni")).read_text(encoding="utf-8")
                     for name in ("tcp", "udp", "socket_abi")]
    # Keep these helpers internal to std. Compile just the record definitions and pure
    # conversions as part of this fixture, alongside the SDK-derived assertions.
    result = ["module main;", "import std::memory::core as memory_core;"]
    result.extend(line for line in abi.splitlines() if line.startswith("import std::net::addr::"))
    start = abi.index("pub(pkg) c struct SockAddrRaw")
    end = abi.index("\n}", abi.index("fn read_sockaddr(")) + 2
    result.append(abi[start:end].replace("pub(pkg) ", ""))

    def expect(expr, name):
        result.append(f'static_assert({expr} == {sdk[name]}, "{name}");')

    def record(text, name, key, fields):
        # Darwin and Linux use different declarations under target attributes.
        matches = re.findall(r"c struct " + name + r" \{.*?\n\}", text, re.S)
        if len(matches) == 1:
            result.append(matches[0])
        else:
            os_name = "macos" if darwin else "linux"
            tag = f'@target::os("{os_name}")\n'
            result.append(next(m for m in matches if tag + m in text))
        for kind in ("size", "align"):
            expect(f"memory_core::{kind}_of<{name}>()", key + "." + kind)
        for code, field in fields.items():
            expect(f"memory_core::offset_of<{name}>(.{field})", key + "." + code)

    expect("memory_core::size_of<SockAddrRaw>()", "v6.size")
    expect("memory_core::align_of<SockAddrRaw>()", "v6.align")
    expect("memory_core::align_of<SockAddrRaw>()", "v4.align")
    record(tcp, "WinAddrInfo" if windows else "PosixAddrInfo", "info",
           dict(addr="ai_addr", canon="ai_canonname", next="ai_next"))
    record(udp, "WsaBuf" if windows else "IoVec", "iov",
           dict(base="buf" if windows else "base", len="len"))
    fields = dict(name="name", namelen="namelen", iov="iov", iovlen="iovlen",
                  control="control", controllen="controllen", flags="flags")
    if windows:
        fields.update(iov="lp_buffers", iovlen="dw_buffer_count", control="control.buf",
                      controllen="control.len", flags="dw_flags")
    record(udp, "WsaMsg" if windows else "MsgHdr", "msg", fields)
    record(udp, "WsaCMsgHdr" if windows else "CMsgHdr", "cmsg",
           dict(len="cmsg_len", level="cmsg_level", kind="cmsg_type") if windows else
           dict(len="len", level="level", kind="kind"))
    for name in ("SendControl", "RecvControl"):
        result.append(re.search(r"@layout::align\(\d+\)\nstruct " + name + r" \{.*?\n\}",
                                udp, re.S).group())
        result.append(f'static_assert(memory_core::align_of<{name}>() >= {sdk["cmsg.align"]}, "{name}");')
    for flag in ("MSG_TRUNC", "MSG_CTRUNC"):
        result.extend(re.findall(r'@target::os\("\w+"\)\nconst ' + flag + r': \w+ = \w+;', udp))
        expect(flag, flag)
    if not windows:
        result.extend(re.findall(r'@target::os\("\w+"\)\nconst CMSG_ALIGN: usize = \d+;', udp))
    append = "win_append_cmsg_i32" if windows else "posix_append_cmsg_i32"
    result.append(re.search(r"fn " + append + r"\(.*?\n\}", udp, re.S).group())
    result.extend(["fn main(): i32 {", "var raw = memory_core::c_zeroed<SockAddrRaw>();"])
    cases = [
        ("v4", "SocketAddr.v4(192, 0, 2, 17, 0x1234)"),
        ("v6", "SocketAddr.v6(Ipv6Addr.from_octets([32,1,13,184,0,1,0,2,0,3,0,4,0,5,0,6]), 0x1234)"),
        ("mapped", "v4"),
    ]
    for key, address in cases:
        mapped = "true" if key == "mapped" else "false"
        length = sdk["v4.size" if key == "v4" else "v6.size"]
        result.append(f"let {key} = {address};")
        result.append(f"assert(fill_sockaddr({key}, {mapped}, &mut raw) == {length});")
        for i, byte in enumerate(bytes.fromhex(sdk[key + ".bytes"])):
            result.append(f'assert(raw.data[{i}] == {byte}, "{key} byte {i}");')
        result.append(f"assert(read_sockaddr(&raw, {length}, {mapped}) == {key});")
    result.extend(["raw.data[0] = 255;", "raw.data[1] = 255;",
                   "assert(read_sockaddr(&raw, 16, true).port == 0);",
                   "var control = SendControl { data: [0; 64] };", "var offset: usize = 0;",
                   f"{append}(&mut control.data, &mut offset, 41, 36, 2);",
                   f'assert(offset == {sdk["cmsg.space"]});',
                   f'assert(control.data[0] == {sdk["cmsg.used"]});',
                   f'assert(control.data[{sdk["cmsg.level"]}] == 41);',
                   f'assert(control.data[{sdk["cmsg.kind"]}] == 36);',
                   f'assert(control.data[{sdk["cmsg.size"]}] == 2);',
                   "return 0;", "}"])
    return "\n".join(result)
