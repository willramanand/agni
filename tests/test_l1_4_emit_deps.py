"""L1.4: `--emit-deps` Makefile/Ninja depfile generation from build/check/no-op manifests.

Usage:
  python -I tests/test_l1_4_emit_deps.py [<clynxc>] [<work_dir>]
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_clynxc(explicit=None):
    if explicit:
        return Path(explicit).resolve()
    for cand in (
        REPO / "build-release" / f"clynxc{EXE}",
        REPO / "build" / f"clynxc{EXE}",
        REPO / "build" / "Release" / f"clynxc{EXE}",
    ):
        if cand.is_file():
            return cand
    raise RuntimeError("clynxc binary not found")


def unescape_depfile_token(token):
    out = []
    i = 0
    while i < len(token):
        if token[i] == "\\" and i + 1 < len(token):
            nxt = token[i + 1]
            if nxt in (" ", "\t", "#", ":"):
                out.append(nxt)
                i += 2
                continue
            if nxt == "\\" and i + 2 < len(token) and token[i + 2] in (" ", "\t", "#", ":"):
                out.append("\\")
                i += 2
                continue
        if token[i] == "$" and i + 1 < len(token) and token[i + 1] == "$":
            out.append("$")
            i += 2
            continue
        out.append(token[i])
        i += 1
    return "".join(out)


def parse_depfile(text):
    # Join Makefile line continuations (`\\\n`), then split target : deps.
    joined = text.replace("\\\r\n", " ").replace("\\\n", " ")
    # Find target separator `:` skipping escaped `\:` and Windows drive `X:\` or `X:/`.
    colon = -1
    i = 0
    while i < len(joined):
        if joined[i] == "\\" and i + 1 < len(joined):
            i += 2
            continue
        if joined[i] == ":":
            is_drive = (
                i == 1
                and joined[0].isalpha()
                and i + 1 < len(joined)
                and joined[i + 1] in ("/", "\\")
            )
            if not is_drive:
                colon = i
                break
        i += 1
    assert colon > 0, f"missing target separator in depfile:\n{text}"
    target = unescape_depfile_token(joined[:colon].strip())
    rest = joined[colon + 1 :].strip()
    deps = []
    cur = []
    i = 0
    while i < len(rest):
        ch = rest[i]
        if ch == "\\" and i + 1 < len(rest) and rest[i + 1] in (" ", "\t", "#"):
            cur.append("\\")
            cur.append(rest[i + 1])
            i += 2
        elif ch in (" ", "\t", "\r", "\n"):
            if cur:
                deps.append(unescape_depfile_token("".join(cur)))
                cur.clear()
            i += 1
        else:
            cur.append(ch)
            i += 1
    if cur:
        deps.append(unescape_depfile_token("".join(cur)))
    return target, deps


def norm_set(paths):
    return {os.path.normcase(str(Path(p).resolve())) for p in paths}


def run_clynxc(clynxc, args, cwd=None):
    return subprocess.run(
        [str(clynxc), *args],
        capture_output=True,
        text=True,
        timeout=300,
        cwd=str(cwd) if cwd else None,
    )


def main():
    clynxc = find_clynxc(sys.argv[1] if len(sys.argv) > 1 else None)
    work = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else (REPO / "build-release" / "test-l1-4")
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)

    # 1. Build with spaces in paths, imported user module, std import, and @build::embed_text.
    proj = work / "my project"
    proj.mkdir()
    asset = proj / "hello asset.txt"
    asset.write_text("hi dep", encoding="utf-8")
    helper = proj / "helper.cx"
    helper.write_text(
        "module helper;\n"
        'pub fn greeting(): i32 { let s = @build::embed_text("hello asset.txt"); return s.byte_len() as i32; }\n',
        encoding="utf-8",
    )
    extra = proj / "extra.cx"
    extra.write_text("module extra;\npub fn one(): i32 { return 1; }\n", encoding="utf-8")
    entry = proj / "main app.cx"
    entry.write_text(
        "module app;\n"
        "import helper;\n"
        "import std::string::StringView;\n"
        "fn main(): i32 { let _s = StringView.empty(); return (helper::greeting() == 6) ? 0 : 1; }\n",
        encoding="utf-8",
    )
    # Wait: use `if` instead of C ternary `? :`.
    entry.write_text(
        "module app;\n"
        "import helper;\n"
        "import std::string::StringView;\n"
        "fn main(): i32 { if (helper::greeting() == 6) { return 0; } return 1; }\n",
        encoding="utf-8",
    )

    out_dir = work / "out dir"
    exe = out_dir / f"my app{EXE}"
    depfile = out_dir / "my app.d"
    cache = work / "cache"
    timings = work / "timings.json"

    r1 = run_clynxc(
        clynxc,
        ["build", str(entry), "-o", str(exe), "--cache-root", str(cache),
         "--emit-deps", str(depfile), "--timings", str(timings)],
        cwd=proj,
    )
    assert r1.returncode == 0, f"cold build failed:\n{r1.stdout}\n{r1.stderr}"
    assert depfile.is_file(), "depfile not created on build"
    raw_dep = depfile.read_text(encoding="utf-8")
    assert "\\ " in raw_dep, f"expected escaped spaces in depfile:\n{raw_dep}"
    tgt, deps = parse_depfile(raw_dep)
    assert os.path.normcase(str(Path(tgt).resolve())) == os.path.normcase(str(exe.resolve())), (tgt, exe)
    dep_norm = norm_set(deps)
    for expected in (entry, helper, asset, REPO / "stdlib" / "std" / "string" / "view.cx"):
        assert os.path.normcase(str(expected.resolve())) in dep_norm, (expected, dep_norm)
    assert len(deps) == len(dep_norm), f"duplicate entries in depfile: {deps}"
    print("ok   1. build --emit-deps includes root, helper, embed, stdlib and escapes spaces")

    # 2. NOOP cache hit rebuild still writes identical depfile when depfile is removed.
    depfile.unlink()
    r2 = run_clynxc(
        clynxc,
        ["build", str(entry), "-o", str(exe), "--cache-root", str(cache),
         f"--emit-deps={depfile}", "--timings", str(timings)],
        cwd=proj,
    )
    assert r2.returncode == 0, f"noop rebuild failed:\n{r2.stdout}\n{r2.stderr}"
    assert depfile.is_file(), "depfile not rewritten on NOOP hit"
    tgt2, deps2 = parse_depfile(depfile.read_text(encoding="utf-8"))
    assert norm_set(deps2) == dep_norm, f"NOOP depfile mismatch:\n{deps2}\nvs\n{deps}"
    print("ok   2. NOOP hit rebuild emits identical depfile")

    # 3. Updating imports adds new module to depfile.
    entry.write_text(
        "module app;\n"
        "import helper;\n"
        "import extra;\n"
        "fn main(): i32 { if (helper::greeting() + extra::one() == 7) { return 0; } return 1; }\n",
        encoding="utf-8",
    )
    r3 = run_clynxc(
        clynxc,
        ["build", str(entry), "-o", str(exe), "--cache-root", str(cache), "--emit-deps", str(depfile)],
        cwd=proj,
    )
    assert r3.returncode == 0, f"import-update build failed:\n{r3.stdout}\n{r3.stderr}"
    _, deps3 = parse_depfile(depfile.read_text(encoding="utf-8"))
    assert os.path.normcase(str(extra.resolve())) in norm_set(deps3), deps3
    print("ok   3. updated imports appear in regenerated depfile")

    # 4. `check --emit-deps` works and refuses overwriting an input source or output binary.
    chk_dep = work / "check.d"
    r_chk = run_clynxc(clynxc, ["check", str(entry), "--emit-deps", str(chk_dep)], cwd=proj)
    assert r_chk.returncode == 0, f"check --emit-deps failed:\n{r_chk.stdout}\n{r_chk.stderr}"
    _, deps_chk = parse_depfile(chk_dep.read_text(encoding="utf-8"))
    for expected in (entry, helper, extra, asset):
        assert os.path.normcase(str(expected.resolve())) in norm_set(deps_chk)

    r_bad_in = run_clynxc(clynxc, ["build", str(entry), "-o", str(exe), "--cache-root", str(cache),
                                   "--emit-deps", str(entry)], cwd=proj)
    assert r_bad_in.returncode != 0, "expected --emit-deps <input> to fail"
    r_bad_out = run_clynxc(clynxc, ["build", str(entry), "-o", str(exe), "--cache-root", str(cache),
                                    "--emit-deps", str(exe)], cwd=proj)
    assert r_bad_out.returncode != 0, "expected --emit-deps <output> to fail"
    print("ok   4. check --emit-deps & input/output overwrite protections")

    shutil.rmtree(work, ignore_errors=True)
    print("test_l1_4_emit_deps: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
