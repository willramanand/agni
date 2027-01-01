"""ctest c-import (R6a.9e, history.md#r6a-os-interop Steps 9e, D-C236 / D985): `agni.toml`
`[c-import.<name>]` drives bind-c at build time into `.agni/c-import/`, and the imported
module resolves for check / LSP from that cache only.

Cases: cold `agni check` and cold LSP -> one PKG0002 "run agni build" (libclang never loaded); `agni run`
generates + runs a program that reads the bound constants / struct; warm check passes with
libclang unavailable; a header edit regenerates; the LSP sees the bindings (no diagnostic,
hover + completion on imported names). Trust boundary (D985), one reject each: `..` path,
absolute path, a junction / symlink leaving the root, bad table name, reserved-word name,
Windows device name, module paths equal ignoring case, module root `std`, one-segment module, define name / bytes / control characters, include
count, table count, total bytes, `[c-import]` in a dependency (D-C288), a header `#include` outside the roots (bind-c refusal, nothing
written), a linked cache directory.

Slice 3: agni.lock `[[c_import]]` rows + `--locked` drift (headers / output) + 8 hostile rows
(D791), `agni bind-c --vendor` builds and checks without libclang (D792), `${NAME}/sub` include
roots + 5 env rejects (D793), `clang_builtins = true` (D795). CI.3: `dylib_table` adds the
table type, 2 rejects, and adding it after vendoring is options drift.

CI.1: a header edited after `bind-c --vendor` (field, signature, comment, included header) is
PKG0007 (headers) under `build --locked`, `build --locked --no-incremental` and `check --locked`;
a plain build warns (D-CI1-1); re-vendoring clears it. `check --locked` checks cache rows too.
A `[c-import]` config edit after vendoring (define, header file, clang_builtins) is PKG0007
(options) the same way (D-CI1-2); a copied vendored package still passes. Review fixes: a
cache table's define edit not yet built is `check --locked` PKG0007 (options, "run agni build");
a vendored `${NAME}/sub` include switched to another sub is (options); a vendored manifest
without an options digest warns on a plain build and still passes `--locked`.

Usage: python -I tests/bind_c/test_c_import.py <agni> <work_dir>
"""
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

EXE = ".exe" if os.name == "nt" else ""
failures = []

MANIFEST = """[package]
name = "cimp"
version = "0.1.0"

[c-import.demo]
header = "c/demo.h"
include = ["c/inc"]
define = ["DEMO_EXTRA=7"]
"""

HEADER = """#include "extra.h"
#define DEMO_ANSWER 42
typedef struct demo_point { int x; int y; } demo_point;
"""

EXTRA = "#define DEMO_BONUS DEMO_EXTRA\n"

MAIN = """module main;
import c::demo;

fn main(): i32 {
    let p = demo::demo_point { x: 1, y: 2 };
    if (demo::DEMO_ANSWER != 42) {
        return 1;
    }
    if (demo::DEMO_BONUS != 7) {
        return 2;
    }
    if (p.y != 2) {
        return 3;
    }
    return 0;
}
"""


def expect(name, condition, detail=""):
    if condition:
        print(f"ok   {name}")
        return True
    failures.append(name)
    print(f"FAIL {name}")
    if detail:
        print(detail[-4000:])
    return False


def project(work, name, manifest=MANIFEST, header=HEADER, main=MAIN):
    root = work / name
    shutil.rmtree(root, ignore_errors=True)
    (root / "src").mkdir(parents=True)
    (root / "c" / "inc").mkdir(parents=True)
    (root / "agni.toml").write_text(manifest, encoding="utf-8")
    # LF on every host: the CRLF cases below start from a known line end.
    (root / "c" / "demo.h").write_text(header, encoding="utf-8", newline="\n")
    (root / "c" / "inc" / "extra.h").write_text(EXTRA, encoding="utf-8", newline="\n")
    (root / "src" / "main.agni").write_text(main, encoding="utf-8")
    return root


def agni_run(agni, command, root, env=None):
    return subprocess.run([str(agni), command, "--manifest-path", str(root / "agni.toml")],
                          capture_output=True, text=True, timeout=300, env=env)


def no_libclang(work):
    env = dict(os.environ)
    env["AGNI_LIBCLANG"] = str(work / "no-such-libclang" / ("libclang.dll" if os.name == "nt"
                                                            else "libclang.so"))
    return env


def link_dir(link, target):
    """A directory link without privileges: a junction on Windows, a symlink elsewhere."""
    if os.name == "nt":
        made = subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(target)],
                              capture_output=True, text=True)
        return made.returncode == 0
    try:
        os.symlink(target, link, target_is_directory=True)
        return True
    except OSError:
        return False


def build_cases(agni, work):
    root = project(work, "app")
    output = root / ".agni" / "c-import" / "c" / "demo.agni"
    cold = agni_run(agni, "check", root, no_libclang(work))
    expect("cold check -> PKG0002 run agni build, libclang not loaded, nothing generated",
           cold.returncode != 0 and "PKG0002" in cold.stdout + cold.stderr
           and "run agni build" in cold.stdout + cold.stderr
           and "libclang" not in cold.stdout + cold.stderr and not output.exists(),
           cold.stdout + cold.stderr)
    ran = agni_run(agni, "run", root)
    expect("agni run generates the c-import and the program reads it (exit 0)",
           ran.returncode == 0 and output.is_file(), ran.stdout + ran.stderr)
    text = output.read_text(encoding="utf-8") if output.is_file() else ""
    expect("generated module declares `module demo;` and binds the define-driven macro",
           "module demo;" in text and "DEMO_BONUS" in text, text[:2000])
    warm = agni_run(agni, "check", root, no_libclang(work))
    expect("warm check passes with libclang unavailable (cache only)", warm.returncode == 0,
           warm.stdout + warm.stderr)
    again = agni_run(agni, "build", root)
    expect("unchanged build -> bind-c cache hit (up to date)",
           again.returncode == 0 and "is up to date" in again.stderr, again.stdout + again.stderr)
    (root / "c" / "inc" / "extra.h").write_text(EXTRA + "#define DEMO_MORE 9\n",
                                                encoding="utf-8")
    edited = agni_run(agni, "build", root)
    expect("included header edit -> regenerated",
           edited.returncode == 0 and "is up to date" not in edited.stderr
           and "DEMO_MORE" in output.read_text(encoding="utf-8"), edited.stdout + edited.stderr)
    return root


def module_case(agni, work):
    """D-C237: `module = "vk::raw"` picks the import path."""
    manifest = MANIFEST + 'module = "vk::raw"\n'
    main = MAIN.replace("import c::demo;", "import vk::raw;").replace("demo::", "raw::")
    root = project(work, "custom", manifest=manifest, main=main)
    ran = agni_run(agni, "run", root)
    expect("module = \"vk::raw\" -> import vk::raw resolves, program exit 0",
           ran.returncode == 0 and (root / ".agni" / "c-import" / "vk" / "raw.agni").is_file(),
           ran.stdout + ran.stderr)


def lsp_session(agni, root, requests=(), env=None):
    """Runs one LSP session on `root/src/main.agni`; returns (replies by id, diagnostics)."""
    main = root / "src" / "main.agni"
    uri = main.resolve().as_uri()
    text = main.read_text(encoding="utf-8")
    messages = [
        {"jsonrpc": "2.0", "id": 1, "method": "initialize",
         "params": {"processId": None, "rootUri": root.resolve().as_uri(), "capabilities": {}}},
        {"jsonrpc": "2.0", "method": "initialized", "params": {}},
        {"jsonrpc": "2.0", "method": "textDocument/didOpen",
         "params": {"textDocument": {"uri": uri, "languageId": "agni", "version": 1,
                                     "text": text}}},
        *requests,
        {"jsonrpc": "2.0", "id": 99, "method": "shutdown", "params": None},
        {"jsonrpc": "2.0", "method": "exit", "params": None},
    ]
    payload = b""
    for message in messages:
        body = json.dumps(message).encode("utf-8")
        payload += f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body
    result = subprocess.run([str(agni), "lsp"], input=payload, capture_output=True, timeout=120,
                            cwd=root, env=env)
    replies = {}
    diagnostics = []
    data = result.stdout
    while data:
        head, _, rest = data.partition(b"\r\n\r\n")
        length = int(head.split(b":")[1])
        message = json.loads(rest[:length])
        data = rest[length:]
        if "id" in message and "method" not in message:
            replies[message["id"]] = message
        if message.get("method") == "textDocument/publishDiagnostics" and \
                message["params"]["uri"] == uri:
            diagnostics = message["params"]["diagnostics"]
    return replies, diagnostics


def lsp_case(agni, root):
    """One LSP session on the generated project: diagnostics clean, hover + completion see the
    imported names."""
    uri = (root / "src" / "main.agni").resolve().as_uri()
    # `if (demo::DEMO_ANSWER` on line 5 (0-based): hover inside the name, complete after `::`.
    replies, diagnostics = lsp_session(agni, root, [
        {"jsonrpc": "2.0", "id": 2, "method": "textDocument/hover",
         "params": {"textDocument": {"uri": uri}, "position": {"line": 5, "character": 17}}},
        {"jsonrpc": "2.0", "id": 3, "method": "textDocument/completion",
         "params": {"textDocument": {"uri": uri}, "position": {"line": 5, "character": 14}}},
        {"jsonrpc": "2.0", "id": 4, "method": "textDocument/definition",
         "params": {"textDocument": {"uri": uri}, "position": {"line": 5, "character": 17}}},
    ])
    expect("LSP: no diagnostics on the importing file", diagnostics == [], str(diagnostics))
    hover = json.dumps(replies.get(2, {}).get("result"))
    expect("LSP: hover on demo::DEMO_ANSWER shows the binding", "DEMO_ANSWER" in hover, hover)
    # R6a.9e slice 2 (D790): the C-import marker names the header; go-to-def opens the
    # generated module in the project cache.
    expect("LSP: hover marks a C import from its header",
           "C import from `demo.h`" in hover, hover)
    definition = json.dumps(replies.get(4, {}).get("result"))
    generated = (root / ".agni" / "c-import" / "c" / "demo.agni").resolve().as_uri()
    expect("LSP: go-to-definition opens the generated module",
           generated.lower() in definition.lower(), definition)
    completion = json.dumps(replies.get(3, {}).get("result"))
    expect("LSP: completion after demo:: lists bound items",
           "DEMO_BONUS" in completion and "demo_point" in completion, completion[:2000])


def lsp_cold_case(agni, work):
    """Spec Step 9e: a cold cache in the LSP is one PKG0002 "run agni build" project-context
    note (the file is analyzed standalone) and libclang is never loaded or named."""
    root = project(work, "coldlsp")
    uri = (root / "src" / "main.agni").resolve().as_uri()
    # A request makes the server finish analyzing (and publishing diagnostics) before shutdown.
    _, diagnostics = lsp_session(agni, root, [
        {"jsonrpc": "2.0", "id": 2, "method": "textDocument/hover",
         "params": {"textDocument": {"uri": uri}, "position": {"line": 5, "character": 17}}},
    ], env=no_libclang(work))
    notes = [d for d in diagnostics if d.get("code") == "project-context"]
    expect("LSP cold cache: one PKG0002 'run agni build' project-context note",
           len(notes) == 1 and "PKG0002" in notes[0]["message"]
           and "run agni build" in notes[0]["message"], str(diagnostics))
    expect("LSP cold cache: libclang never named, nothing generated",
           "libclang" not in json.dumps(diagnostics)
           and not (root / ".agni" / "c-import" / "c" / "demo.agni").exists(), str(diagnostics))


REJECTS = [
    ("`..` path", '[c-import.demo]\nheader = "../demo.h"\n', "without '..'"),
    ("absolute path", '[c-import.demo]\nheader = "C:/demo.h"\n' if os.name == "nt"
     else '[c-import.demo]\nheader = "/tmp/demo.h"\n', "without '..'"),
    ("bad table name", '[c-import."bad-name"]\nheader = "c/demo.h"\n', "ASCII identifiers"),
    ("reserved-word name", '[c-import.fn]\nheader = "c/demo.h"\n', "reserved words"),
    ("device name", '[c-import.NUL]\nheader = "c/demo.h"\n', "device names"),
    ("module case clash", '[c-import.demo]\nheader = "c/demo.h"\nmodule = "c::Two"\n'
     '[c-import.other]\nheader = "c/demo.h"\nmodule = "c::two"\n', "ignoring ASCII case"),
    ("module root std", '[c-import.demo]\nheader = "c/demo.h"\nmodule = "std::demo"\n',
     "reserved root"),
    ("one-segment module", '[c-import.demo]\nheader = "c/demo.h"\nmodule = "demo"\n',
     "at least two identifiers"),
    ("module path escape", '[c-import.demo]\nheader = "c/demo.h"\nmodule = "c::..::x"\n',
     "at least two identifiers"),
    ("define name", '[c-import.demo]\nheader = "c/demo.h"\ndefine = ["1X=2"]\n',
     "define entries"),
    ("define bytes", '[c-import.demo]\nheader = "c/demo.h"\ndefine = ["X=' + "1" * 1100 + '"]\n',
     "define entries"),
    ("define control char", '[c-import.demo]\nheader = "c/demo.h"\ndefine = ["X=\\u001b[2J"]\n',
     "define entries"),
    ("include count", '[c-import.demo]\nheader = "c/demo.h"\ninclude = [' +
     ", ".join(['"c/inc"'] * 65) + ']\n', "at most 64 entries"),
    ("table count", "".join(f'[c-import.d{i}]\nheader = "c/demo.h"\n' for i in range(65)),
     "at most 64 tables"),
    ("total bytes", '[c-import.demo]\nheader = "c/demo.h"\ndefine = [' +
     ", ".join([f'"X{i}=' + "1" * 1000 + '"' for i in range(70)]) + ']\n', "bytes together"),
    ("unknown key", '[c-import.demo]\nheader = "c/demo.h"\nscript = "x"\n', "supports only"),
    ("missing header", '[c-import.demo]\ninclude = ["c/inc"]\n', "requires a header"),
    # Slice 3 (D793): env-rooted include roots.
    ("env root name", '[c-import.demo]\nheader = "c/demo.h"\ninclude = ["${1X}/inc"]\n',
     "environment roots"),
    ("env root text after }", '[c-import.demo]\nheader = "c/demo.h"\n'
     'include = ["${CIMP_SDK}inc"]\n', "environment roots"),
    ("env sub-path ..", '[c-import.demo]\nheader = "c/demo.h"\n'
     'system_include = ["${CIMP_SDK}/../x"]\n', "without '..'"),
    ("env relative value", '[c-import.demo]\nheader = "c/demo.h"\ninclude = ["${CIMP_REL}"]\n',
     "absolute path"),
    ("clang_builtins type", '[c-import.demo]\nheader = "c/demo.h"\nclang_builtins = "yes"\n',
     "true or false"),
    # CI.3 (D-CI3-1)
    ("dylib_table name", '[c-import.demo]\nheader = "c/demo.h"\ndylib_table = "a-b"\n',
     "dylib_table must be an ASCII identifier"),
    ("dylib_table length", '[c-import.demo]\nheader = "c/demo.h"\ndylib_table = "' + "x" * 256
     + '"\n', "dylib_table must be an ASCII identifier"),
]


def reject_cases(agni, work):
    base = '[package]\nname = "cimp"\nversion = "0.1.0"\n\n'
    for name, table, message in REJECTS:
        root = project(work, "reject", manifest=base + table)
        result = agni_run(agni, "check", root)
        output = result.stdout + result.stderr
        expect(f"reject {name}: PKG0001 '{message}'",
               result.returncode != 0 and "PKG0001" in output and message in output, output)
    # D-C288: a dependency package may not declare [c-import] (only the root builds them).
    root = project(work, "depimport", manifest=base + '[dependencies]\nlib = { path = "lib" }\n')
    (root / "lib" / "src").mkdir(parents=True)
    (root / "lib" / "c").mkdir()
    (root / "lib" / "agni.toml").write_text(
        '[package]\nname = "lib"\nversion = "0.1.0"\n\n[c-import.x]\nheader = "c/x.h"\n',
        encoding="utf-8")
    (root / "lib" / "c" / "x.h").write_text("#define X 1\n", encoding="utf-8")
    (root / "lib" / "src" / "lib.agni").write_text("module lib;\n", encoding="utf-8")
    result = agni_run(agni, "check", root)
    output = result.stdout + result.stderr
    expect("reject [c-import] in a dependency: PKG0001 'only in the root package'",
           result.returncode != 0 and "PKG0001" in output
           and "only in the root package" in output, output)
    # A directory link inside the package that points outside it.
    outside = work / "outside-inc"
    outside.mkdir(exist_ok=True)
    (outside / "extra.h").write_text(EXTRA, encoding="utf-8")
    root = project(work, "linked", manifest=base + '[c-import.demo]\nheader = "c/demo.h"\n'
                   'include = ["c/out"]\n')
    if link_dir(root / "c" / "out", outside):
        result = agni_run(agni, "check", root)
        output = result.stdout + result.stderr
        expect("reject link leaving the root: PKG0001 'resolves outside'",
               result.returncode != 0 and "resolves outside the package root" in output, output)
    else:
        print("skip link leaving the root (no junction / symlink support)")
    # HX1.7 (L1604): `c/inc` passes the manifest check, then (AGNI_INTERNAL_C_IMPORT_RACE seam,
    # just before bind-c) a link to a directory outside takes its name: bind-c's --confine
    # re-check refuses it and nothing is generated.
    root = project(work, "race")
    if link_dir(root / "c" / "swap", outside):
        env = dict(os.environ)
        env["AGNI_INTERNAL_C_IMPORT_RACE"] = str(root / "c" / "inc") + "|" + str(root / "c" / "swap")
        result = agni_run(agni, "build", root, env)
        output = result.stdout + result.stderr
        expect("include swapped for a link after the manifest check: bind-c --confine refusal",
               result.returncode != 0 and "resolves outside the --confine directories" in output
               and not (root / ".agni" / "c-import" / "c" / "demo.agni").exists(), output)
    else:
        print("skip include swap race (no junction / symlink support)")
    # bind-c's own inclusion-root check: the header includes a file outside every root.
    root = project(work, "escape", manifest=base + '[c-import.demo]\nheader = "c/demo.h"\n',
                   header='#include "../../outside-inc/extra.h"\n#define DEMO_ANSWER 42\n')
    result = agni_run(agni, "build", root)
    output = result.stdout + result.stderr
    expect("header #include outside the roots: bind-c refusal, nothing generated",
           result.returncode != 0 and "outside the declared include roots" in output
           and not (root / ".agni" / "c-import" / "c" / "demo.agni").exists(), output)
    # A linked `.agni/c-import` cache directory is refused before anything is written there.
    root = project(work, "cachelink")
    (root / ".agni").mkdir()
    redirected = work / "redirected-cache"
    redirected.mkdir(exist_ok=True)
    if link_dir(root / ".agni" / "c-import", redirected):
        result = agni_run(agni, "build", root)
        output = result.stdout + result.stderr
        expect("linked c-import cache directory refused, nothing written through it",
               result.returncode != 0 and not any(redirected.iterdir()), output)
    else:
        print("skip linked cache directory (no junction / symlink support)")


def crlf(path):
    """Rewrite `path` with CRLF line ends (a Windows core.autocrlf checkout), bytes exact."""
    data = path.read_bytes().replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
    path.write_bytes(data)


def lock_text(root):
    return (root / "agni.lock").read_text(encoding="utf-8")


def set_lock(root, text):
    (root / "agni.lock").write_text(text, encoding="utf-8")


def locked_build(agni, root, env=None):
    return subprocess.run([str(agni), "build", "--locked", "--manifest-path",
                           str(root / "agni.toml")], capture_output=True, text=True, timeout=300,
                          env=env)


def lock_cases(agni, work):
    """D791: agni.lock [[c_import]] rows + --locked drift; hostile rows refused (PKG0007)."""
    root = project(work, "locked")
    built = agni_run(agni, "build", root)
    text = lock_text(root) if (root / "agni.lock").is_file() else ""
    expect("build records a [[c_import]] row (name, target, generator, headers, output)",
           built.returncode == 0 and "[[c_import]]" in text and "name = 'demo'" in text
           and "headers = '" in text and "output = '" in text, built.stderr + text)
    again = locked_build(agni, root)
    expect("--locked build with an unchanged header passes", again.returncode == 0,
           again.stdout + again.stderr)
    crlf(root / "c" / "demo.h")
    crlf(root / "c" / "inc" / "extra.h")
    folded = locked_build(agni, root)
    expect("--locked build with the headers checked out as CRLF passes (same row as LF)",
           folded.returncode == 0 and lock_text(root) == text, folded.stdout + folded.stderr)
    (root / "c" / "inc" / "extra.h").write_text(EXTRA + "#define DEMO_MORE 9\n", encoding="utf-8")
    drift = locked_build(agni, root)
    output = drift.stdout + drift.stderr
    expect("--locked after a header edit -> PKG0007 drifted (headers), lock unchanged",
           drift.returncode != 0 and "PKG0007" in output and "drifted from agni.lock (headers)"
           in output and lock_text(root) == text, output)
    updated = agni_run(agni, "build", root)
    new_text = lock_text(root)
    expect("build without --locked updates the row; --locked passes again",
           updated.returncode == 0 and new_text != text and locked_build(agni, root).returncode
           == 0, updated.stdout + updated.stderr)
    rows = new_text[new_text.index("[[c_import]]"):new_text.index("[[packages]]")]
    without = new_text.replace(rows, "")
    set_lock(root, without)
    missing = locked_build(agni, root)
    expect("--locked with no row for the table -> PKG0007 'has no agni.lock row'",
           missing.returncode != 0 and "has no agni.lock row" in missing.stdout + missing.stderr,
           missing.stdout + missing.stderr)
    hostile = [
        ("bad digest", rows.replace("headers = '", "headers = 'ZZ", 1), "64 lower-case hex"),
        ("extra key", rows + "script = 'x'\n", "must be a table of"),
        ("bad name", rows.replace("name = 'demo'", "name = 'fn'"), "table name"),
        ("bad target", rows.replace("target = '", "target = '\\u001b[2J", 1), "target name"),
        ("negative generator", re.sub(r"generator = \d+", "generator = -1", rows),
         "positive integer"),
        ("repeated row", rows + rows, "repeats a name and target"),
        ("too many rows", "".join(rows.replace("name = 'demo'", f"name = 'd{i}'")
                                  for i in range(1025)), "at most 1024"),
        ("not an array", "c_import = 3\n", "array of tables"),
    ]
    for name, body, message in hostile:
        if body.startswith("c_import"):
            text = body + without
        else:
            text = without.replace("[[packages]]", body + "[[packages]]", 1)
        set_lock(root, text)
        result = agni_run(agni, "build", root)
        output = result.stdout + result.stderr
        expect(f"hostile lock row ({name}) -> PKG0007 '{message}', not echoed",
               result.returncode != 0 and "PKG0007" in output and message in output
               and "\x1b" not in output, output)
    set_lock(root, new_text)


def vendor_case(agni, work):
    """D792: agni bind-c --vendor commits outputs; later builds / checks need no libclang."""
    root = project(work, "vendored")
    vendored = subprocess.run([str(agni), "bind-c", "--vendor", "--manifest-path",
                               str(root / "agni.toml")], capture_output=True, text=True,
                              timeout=300)
    target = root / "vendor" / "c-import" / "c" / "demo.agni"
    expect("agni bind-c --vendor writes vendor/c-import/c/demo.agni + its manifest",
           vendored.returncode == 0 and target.is_file()
           and (target.parent / "demo.bind-c.toml").is_file(),
           vendored.stdout + vendored.stderr)
    shutil.rmtree(root / ".agni", ignore_errors=True)
    ran = agni_run(agni, "run", root, no_libclang(work))
    expect("vendored project runs with libclang unavailable, nothing generated in .agni",
           ran.returncode == 0 and not (root / ".agni" / "c-import" / "c" / "demo.agni").exists(),
           ran.stdout + ran.stderr)
    checked = locked_build(agni, root, no_libclang(work))
    expect("vendored project: --locked build passes without libclang", checked.returncode == 0,
           checked.stdout + checked.stderr)
    crlf(target)
    folded = locked_build(agni, root, no_libclang(work))
    expect("vendored output checked out as CRLF: --locked build still passes",
           folded.returncode == 0, folded.stdout + folded.stderr)
    target.write_text(target.read_text(encoding="utf-8") + "\n// edited\n", encoding="utf-8")
    drift = locked_build(agni, root, no_libclang(work))
    expect("hand-edited vendored output -> --locked PKG0007 drifted (output)",
           drift.returncode != 0 and "drifted from agni.lock (output)" in drift.stdout
           + drift.stderr, drift.stdout + drift.stderr)
    target.unlink()
    gone = agni_run(agni, "check", root, no_libclang(work))
    expect("vendored root with a table file missing -> PKG0002 'run agni bind-c --vendor'",
           gone.returncode != 0 and "run agni bind-c --vendor" in gone.stdout + gone.stderr,
           gone.stdout + gone.stderr)


VENDOR_HEADER = HEADER + "int demo_area(int w, int h);\n"

VENDOR_EDITS = [
    ("field added", lambda h: h.replace("int x; int y;", "int x; int y; int z;"), "demo.h"),
    ("signature changed", lambda h: h.replace("int demo_area(int w, int h);",
                                              "long demo_area(int w, int h, int d);"), "demo.h"),
    ("comment only", lambda h: h + "/* a note */\n", "demo.h"),
    ("included header", lambda h: h + "#define DEMO_MORE 9\n", "extra.h"),
]


def vendor_drift_cases(agni, work):
    """CI.1: a header edited after `agni bind-c --vendor` is drift: `--locked` build (incremental
    or not) and check fail PKG0007 (headers) naming bind-c --vendor, the lock untouched; a plain
    build warns and keeps the vendored output; re-vendoring clears it. Same rule as the
    non-vendored case: any byte change counts, a comment too."""
    root = project(work, "vdrift", header=VENDOR_HEADER)
    vendored = subprocess.run([str(agni), "bind-c", "--vendor", "--manifest-path",
                               str(root / "agni.toml")], capture_output=True, text=True,
                              timeout=300)
    expect("vendor drift: bind-c --vendor records the lock row", vendored.returncode == 0
           and "[[c_import]]" in lock_text(root), vendored.stdout + vendored.stderr)
    text = lock_text(root)
    files = {"demo.h": root / "c" / "demo.h", "extra.h": root / "c" / "inc" / "extra.h"}
    commands = [["build", "--locked"], ["build", "--locked", "--no-incremental"],
                ["check", "--locked"]]
    for label, edit, which in VENDOR_EDITS:
        path = files[which]
        original = path.read_text(encoding="utf-8")
        path.write_text(edit(original), encoding="utf-8", newline="\n")
        for command in commands:
            result = subprocess.run([str(agni), *command, "--manifest-path",
                                     str(root / "agni.toml")], capture_output=True, text=True,
                                    timeout=300, env=no_libclang(work))
            output = result.stdout + result.stderr
            expect(f"vendored + {label}: {' '.join(command)} -> PKG0007 drifted (headers), "
                   "re-vendor hint, lock unchanged",
                   result.returncode != 0 and "PKG0007" in output
                   and "[c-import.demo] drifted from agni.lock (headers)" in output
                   and "bind-c --vendor" in output and lock_text(root) == text, output)
        path.write_text(original, encoding="utf-8", newline="\n")
    clean = locked_build(agni, root, no_libclang(work))
    expect("vendored + header restored: --locked build passes", clean.returncode == 0,
           clean.stdout + clean.stderr)
    header = files["demo.h"]
    header.write_text(VENDOR_EDITS[0][1](VENDOR_HEADER), encoding="utf-8", newline="\n")
    plain = agni_run(agni, "build", root, no_libclang(work))
    expect("vendored + header edit, build without --locked: warns, keeps vendored output, "
           "lock unchanged",
           plain.returncode == 0 and "changed since it was vendored" in plain.stderr
           and lock_text(root) == text, plain.stdout + plain.stderr)
    again = subprocess.run([str(agni), "bind-c", "--vendor", "--manifest-path",
                            str(root / "agni.toml")], capture_output=True, text=True, timeout=300)
    expect("re-run bind-c --vendor after the edit: lock row updated", again.returncode == 0
           and lock_text(root) != text, again.stdout + again.stderr)
    # The re-vendored struct has the new field `z`: the program must now name it.
    main = root / "src" / "main.agni"
    main.write_text(main.read_text(encoding="utf-8").replace("{ x: 1, y: 2 }",
                                                             "{ x: 1, y: 2, z: 0 }"),
                    encoding="utf-8")
    for command in commands:
        result = subprocess.run([str(agni), *command, "--manifest-path", str(root / "agni.toml")],
                                capture_output=True, text=True, timeout=300,
                                env=no_libclang(work))
        expect(f"re-vendored: {' '.join(command)} passes", result.returncode == 0,
               result.stdout + result.stderr)


VENDOR_OPTION_EDITS = [
    ("define changed", lambda m: m.replace('"DEMO_EXTRA=7"', '"DEMO_EXTRA=8"')),
    ("define added", lambda m: m.replace('"DEMO_EXTRA=7"', '"DEMO_EXTRA=7", "DEMO_NEW=1"')),
    ("header renamed (same bytes)", lambda m: m.replace('"c/demo.h"', '"c/same.h"')),
    ("clang_builtins added", lambda m: m + "clang_builtins = true\n"),
    ("dylib_table added", lambda m: m + 'dylib_table = "DemoApi"\n'),
]


def vendor_options_cases(agni, work):
    """CI.1 (D-CI1-2): a `[c-import]` config edit after `agni bind-c --vendor` (a define, the
    header file, clang_builtins) changes what bind-c would bind without touching a header byte:
    `--locked` build and check fail PKG0007 (options) naming bind-c --vendor, the lock untouched;
    a plain build warns. The options digest spells paths relative to the package root: a copy of
    the vendored package elsewhere still passes `--locked`."""
    root = project(work, "vopts")
    shutil.copyfile(root / "c" / "demo.h", root / "c" / "same.h")
    vendored = subprocess.run([str(agni), "bind-c", "--vendor", "--manifest-path",
                               str(root / "agni.toml")], capture_output=True, text=True,
                              timeout=300)
    expect("vendor options: bind-c --vendor records the lock row and an options digest",
           vendored.returncode == 0 and "[[c_import]]" in lock_text(root)
           and re.search(r'^options = "[0-9a-f]{64}"$',
                         (root / "vendor" / "c-import" / "c" / "demo.bind-c.toml").read_text(
                             encoding="utf-8"), re.M) is not None,
           vendored.stdout + vendored.stderr)
    text = lock_text(root)
    manifest = root / "agni.toml"
    commands = [["build", "--locked"], ["check", "--locked"]]
    for label, edit in VENDOR_OPTION_EDITS:
        manifest.write_text(edit(MANIFEST), encoding="utf-8")
        for command in commands:
            result = subprocess.run([str(agni), *command, "--manifest-path", str(manifest)],
                                    capture_output=True, text=True, timeout=300,
                                    env=no_libclang(work))
            output = result.stdout + result.stderr
            expect(f"vendored + {label}: {' '.join(command)} -> PKG0007 drifted (options), "
                   "re-vendor hint, lock unchanged",
                   result.returncode != 0 and "PKG0007" in output
                   and "[c-import.demo] drifted from agni.lock (options)" in output
                   and "bind-c --vendor" in output and lock_text(root) == text, output)
    manifest.write_text(VENDOR_OPTION_EDITS[0][1](MANIFEST), encoding="utf-8")
    plain = agni_run(agni, "build", root, no_libclang(work))
    expect("vendored + define edit, build without --locked: warns, lock unchanged",
           plain.returncode == 0 and "options changed since it was vendored" in plain.stderr
           and lock_text(root) == text, plain.stdout + plain.stderr)
    manifest.write_text(MANIFEST, encoding="utf-8")
    clean = locked_build(agni, root, no_libclang(work))
    expect("vendored + options restored: --locked build passes", clean.returncode == 0,
           clean.stdout + clean.stderr)
    moved = work / "vopts-moved"
    shutil.rmtree(moved, ignore_errors=True)
    shutil.copytree(root, moved, ignore=shutil.ignore_patterns(".agni"))
    for command in commands:
        result = subprocess.run([str(agni), *command, "--manifest-path", str(moved / "agni.toml")],
                                capture_output=True, text=True, timeout=300,
                                env=no_libclang(work))
        expect(f"vendored package copied elsewhere: {' '.join(command)} passes",
               result.returncode == 0, result.stdout + result.stderr)


def vendor_duplicate_inputs_case(agni, work):
    """CI.1: a committed vendored manifest is untrusted. One listing the same 1 MiB header
    100k times (~100 GiB of reads if each were re-read) is read once: `check --locked` finishes
    quickly and, the duplicates counted once, still matches the lock."""
    big = HEADER + "/*" + "x" * (1024 * 1024) + "*/\n"
    root = project(work, "vdup", header=big)
    vendored = subprocess.run([str(agni), "bind-c", "--vendor", "--manifest-path",
                               str(root / "agni.toml")], capture_output=True, text=True,
                              timeout=300)
    expect("duplicate inputs: bind-c --vendor", vendored.returncode == 0,
           vendored.stdout + vendored.stderr)
    manifest = root / "vendor" / "c-import" / "c" / "demo.bind-c.toml"
    text = manifest.read_text(encoding="utf-8")
    entry = re.search(r'\n\[\[input\]\]\nroot = 0\npath = "demo\.h"\ndigest = "[0-9a-f]{64}"\n',
                      text)
    if not expect("duplicate inputs: vendored manifest lists demo.h", entry is not None, text):
        return
    manifest.write_text(text + entry.group(0) * 100_000, encoding="utf-8", newline="\n")
    try:
        result = subprocess.run([str(agni), "check", "--locked", "--manifest-path",
                                 str(root / "agni.toml")], capture_output=True, text=True,
                                timeout=60, env=no_libclang(work))
        expect("duplicate inputs: check --locked reads each header once and passes",
               result.returncode == 0, result.stdout + result.stderr)
    except subprocess.TimeoutExpired:
        expect("duplicate inputs: check --locked reads each header once and passes", False,
               "timed out after 60 s")


def check_locked_case(agni, work):
    """CI.1: `agni check --locked` checks the [[c_import]] rows against the cache too (no
    generation): a header edit after the last build is PKG0007 (headers)."""
    root = project(work, "checklocked")
    built = agni_run(agni, "build", root)
    expect("check --locked: build records the row", built.returncode == 0,
           built.stdout + built.stderr)
    passed = subprocess.run([str(agni), "check", "--locked", "--manifest-path",
                             str(root / "agni.toml")], capture_output=True, text=True,
                            timeout=300, env=no_libclang(work))
    expect("check --locked with unchanged headers passes", passed.returncode == 0,
           passed.stdout + passed.stderr)
    (root / "c" / "demo.h").write_text(HEADER + "/* a note */\n", encoding="utf-8", newline="\n")
    drift = subprocess.run([str(agni), "check", "--locked", "--manifest-path",
                            str(root / "agni.toml")], capture_output=True, text=True,
                           timeout=300, env=no_libclang(work))
    output = drift.stdout + drift.stderr
    expect("check --locked after a header edit -> PKG0007 drifted (headers), libclang unused",
           drift.returncode != 0 and "drifted from agni.lock (headers)" in output
           and "libclang" not in output, output)
    (root / "c" / "demo.h").write_text(HEADER, encoding="utf-8", newline="\n")
    manifest = root / "agni.toml"
    manifest.write_text(VENDOR_OPTION_EDITS[0][1](MANIFEST), encoding="utf-8")
    text = lock_text(root)
    stale = subprocess.run([str(agni), "check", "--locked", "--manifest-path", str(manifest)],
                           capture_output=True, text=True, timeout=300, env=no_libclang(work))
    output = stale.stdout + stale.stderr
    expect("check --locked after a define edit not yet built -> PKG0007 drifted (options), "
           "'run agni build', lock unchanged",
           stale.returncode != 0 and "[c-import.demo] drifted from agni.lock (options)" in output
           and "since the last build; run agni build" in output and lock_text(root) == text,
           output)
    rebuilt = agni_run(agni, "build", root)
    after = subprocess.run([str(agni), "check", "--locked", "--manifest-path", str(manifest)],
                           capture_output=True, text=True, timeout=300, env=no_libclang(work))
    expect("define edit built: check --locked passes", rebuilt.returncode == 0
           and after.returncode == 0, rebuilt.stdout + rebuilt.stderr + after.stdout + after.stderr)


def vendor_env_options_case(agni, work):
    """Review fix: an env-rooted include is digested by its sub path under the `${NAME}` root,
    so switching `${CIMP_VSDK}/inc` to `${CIMP_VSDK}/inc2` after vendoring is drift (options)."""
    sdk = work / "vendor-sdk"
    for sub in ("inc", "inc2"):
        (sdk / sub).mkdir(parents=True, exist_ok=True)
        (sdk / sub / "extra.h").write_text(EXTRA, encoding="utf-8", newline="\n")
    manifest_text = MANIFEST.replace('include = ["c/inc"]', 'include = ["${CIMP_VSDK}/inc"]')
    root = project(work, "venvopts", manifest=manifest_text)
    (root / "c" / "inc" / "extra.h").unlink()
    env = dict(no_libclang(work), CIMP_VSDK=str(sdk))
    vendored = subprocess.run([str(agni), "bind-c", "--vendor", "--manifest-path",
                               str(root / "agni.toml")], capture_output=True, text=True,
                              timeout=300, env=dict(os.environ, CIMP_VSDK=str(sdk)))
    passed = locked_build(agni, root, env)
    expect("vendored ${NAME}/sub include: bind-c --vendor, --locked build passes",
           vendored.returncode == 0 and passed.returncode == 0,
           vendored.stdout + vendored.stderr + passed.stdout + passed.stderr)
    text = lock_text(root)
    (root / "agni.toml").write_text(manifest_text.replace("/inc\"", "/inc2\""), encoding="utf-8")
    for command in (["build", "--locked"], ["check", "--locked"]):
        result = subprocess.run([str(agni), *command, "--manifest-path", str(root / "agni.toml")],
                                capture_output=True, text=True, timeout=300, env=env)
        output = result.stdout + result.stderr
        expect(f"vendored ${{NAME}}/sub switched to another sub: {' '.join(command)} -> PKG0007 "
               "drifted (options), lock unchanged",
               result.returncode != 0 and "[c-import.demo] drifted from agni.lock (options)"
               in output and lock_text(root) == text, output)


def vendor_no_options_case(agni, work):
    """Review fix: a vendored manifest without an options digest (vendored before CI.1) warns
    on a plain build that its options are unchecked; `--locked` still passes on its headers."""
    root = project(work, "vnoopts")
    vendored = subprocess.run([str(agni), "bind-c", "--vendor", "--manifest-path",
                               str(root / "agni.toml")], capture_output=True, text=True,
                              timeout=300)
    manifest = root / "vendor" / "c-import" / "c" / "demo.bind-c.toml"
    text = manifest.read_text(encoding="utf-8") if manifest.is_file() else ""
    stripped = re.sub(r'^options = "[0-9a-f]{64}"\n', "", text, flags=re.M)
    expect("no options: vendored manifest had an options line", vendored.returncode == 0
           and stripped != text, vendored.stdout + vendored.stderr + text)
    manifest.write_text(stripped, encoding="utf-8", newline="\n")
    plain = agni_run(agni, "build", root, no_libclang(work))
    expect("no options: plain build warns once, re-vendor hint",
           plain.returncode == 0
           and plain.stderr.count("was vendored before the options check") == 1
           and "bind-c --vendor" in plain.stderr, plain.stdout + plain.stderr)
    locked = locked_build(agni, root, no_libclang(work))
    expect("no options: --locked build passes (headers only)", locked.returncode == 0,
           locked.stdout + locked.stderr)


def env_root_cases(agni, work):
    """D793: `${NAME}/sub` include roots outside the package; D795 clang builtins."""
    sdk = work / "fake-sdk"
    (sdk / "inc").mkdir(parents=True, exist_ok=True)
    (sdk / "inc" / "extra.h").write_text(EXTRA, encoding="utf-8")
    manifest = MANIFEST.replace('include = ["c/inc"]', 'include = ["${CIMP_SDK}/inc"]')
    root = project(work, "envroot", manifest=manifest)
    (root / "c" / "inc" / "extra.h").unlink()
    env = dict(os.environ, CIMP_SDK=str(sdk))
    ran = agni_run(agni, "run", root, env)
    expect("include = [\"${CIMP_SDK}/inc\"] resolves outside the package, program exit 0",
           ran.returncode == 0, ran.stdout + ran.stderr)
    unset = dict(os.environ)
    unset.pop("CIMP_SDK", None)
    missing = agni_run(agni, "check", root, unset)
    expect("unset environment root -> PKG0002 'is not set', no value echoed",
           missing.returncode != 0 and "PKG0002" in missing.stdout + missing.stderr
           and "CIMP_SDK is not set" in missing.stdout + missing.stderr,
           missing.stdout + missing.stderr)
    outside = work / "outside-sdk"
    outside.mkdir(exist_ok=True)
    if link_dir(sdk / "escape", outside):
        manifest = MANIFEST.replace('include = ["c/inc"]', 'include = ["${CIMP_SDK}/escape"]')
        root = project(work, "envescape", manifest=manifest)
        result = agni_run(agni, "check", root, env)
        expect("link under the env root leaving it -> PKG0001 'resolves outside CIMP_SDK'",
               result.returncode != 0 and "resolves outside CIMP_SDK" in result.stdout
               + result.stderr, result.stdout + result.stderr)
    # HX1.7 (L1604): `${CIMP_RACE_SDK}/inc` passes the manifest check, then (race seam, just
    # before bind-c) a link to a directory outside the SDK takes its name: the --confine
    # re-check against the canonical ${NAME} value refuses it, nothing is generated.
    race_sdk = work / "race-sdk"
    (race_sdk / "inc").mkdir(parents=True, exist_ok=True)
    (race_sdk / "inc" / "extra.h").write_text(EXTRA, encoding="utf-8")
    if link_dir(race_sdk / "swap", outside):
        manifest = MANIFEST.replace('include = ["c/inc"]', 'include = ["${CIMP_RACE_SDK}/inc"]')
        root = project(work, "envrace", manifest=manifest)
        (root / "c" / "inc" / "extra.h").unlink()
        racing = dict(os.environ, CIMP_RACE_SDK=str(race_sdk),
                      AGNI_INTERNAL_C_IMPORT_RACE=str(race_sdk / "inc") + "|" + str(race_sdk / "swap"))
        result = agni_run(agni, "build", root, racing)
        output = result.stdout + result.stderr
        expect("env-rooted include swapped for a link after the manifest check: --confine refusal",
               result.returncode != 0 and "resolves outside the --confine directories" in output
               and not (root / ".agni" / "c-import" / "c" / "demo.agni").exists(), output)
    else:
        print("skip env-rooted include swap race (no junction / symlink support)")
    builtins = MANIFEST + "clang_builtins = true\n"
    header = HEADER + "#include <stddef.h>\ntypedef struct demo_span { size_t len; } demo_span;\n"
    main = MAIN.replace("    return 0;\n}", "    let s = demo::demo_span { len: 3 };\n"
                        "    if (s.len != 3) {\n        return 4;\n    }\n    return 0;\n}")
    root = project(work, "builtins", manifest=builtins, header=header, main=main)
    ran = agni_run(agni, "run", root)
    expect("clang_builtins = true -> <stddef.h> resolves, size_t field bound, exit 0",
           ran.returncode == 0, ran.stdout + ran.stderr)


def dylib_table_case(agni, work):
    # CI.3 (D-CI3-1): `dylib_table` passes --dylib-table: the module gains the table type.
    manifest = MANIFEST + 'dylib_table = "DemoApi"\n'
    header = HEADER + "int demo_twice(int x);\n"
    main = MAIN.replace("    return 0;\n}", "    let t: demo::DemoApi*? = null;\n"
                        "    if (t != null) {\n        return 5;\n    }\n    return 0;\n}")
    root = project(work, "dylibtable", manifest=manifest, header=header, main=main)
    ran = agni_run(agni, "run", root)
    output = root / ".agni" / "c-import" / "c" / "demo.agni"
    text = output.read_text(encoding="utf-8") if output.is_file() else ""
    expect("dylib_table = \"DemoApi\" -> the module declares the table, exit 0",
           ran.returncode == 0 and "pub reflect c struct DemoApi {\n"
           "    pub demo_twice: extern C fn(c_int): c_int;\n}" in text,
           ran.stdout + ran.stderr + text[-1500:])


def cache_shadow_cases(agni, work):
    """CR-001: introducing a higher-priority header without touching the old one invalidates cache."""
    base = work / "shadow"
    caller = base / "caller"
    inc1 = base / "inc1"
    inc2 = base / "inc2"
    cache = base / "cache"
    caller.mkdir(parents=True)
    inc1.mkdir(parents=True)
    inc2.mkdir(parents=True)
    (caller / "top.h").write_text('#include "pick.h"\n#define TOP_VAL PICK_VAL\n', encoding="utf-8")
    (inc2 / "pick.h").write_text("#define PICK_VAL 11\n", encoding="utf-8")

    def run_bind(header_spec):
        return subprocess.run(
            [str(agni), "bind-c", "--cimport", "--header", header_spec, "--module", "c::shadow",
             "--target", "windows-x64" if os.name == "nt" else "linux-x64",
             "--caller-dir", str(caller), "--include", str(inc1), "--include", str(inc2),
             "--cache-dir", str(cache)],
            capture_output=True, text=True, timeout=120)

    def cached_text():
        files = list(cache.glob("*.agni"))
        return files[0].read_text(encoding="utf-8") if files else ""

    first = run_bind("top.h")
    expect("shadow: initial include resolves from inc2",
           first.returncode == 0 and "PICK_VAL: c_int = 11;" in cached_text(),
           first.stdout + first.stderr + cached_text())
    # Introduce a higher-priority header in inc1 without touching top.h or inc2/pick.h.
    (inc1 / "pick.h").write_text("#define PICK_VAL 22\n", encoding="utf-8")
    warm = run_bind("top.h")
    warm_text = cached_text()
    expect("shadow: higher-priority inc1/pick.h invalidates warm cache",
           warm.returncode == 0 and "PICK_VAL: c_int = 22;" in warm_text,
           warm.stdout + warm.stderr + warm_text)
    # Introduce a caller-dir entry header shadowing inc1/entry.h.
    (inc1 / "entry.h").write_text("#define ENTRY_VAL 33\n", encoding="utf-8")
    entry_cache = base / "entry_cache"
    def run_entry():
        return subprocess.run(
            [str(agni), "bind-c", "--cimport", "--header", "entry.h", "--module", "c::entry",
             "--target", "windows-x64" if os.name == "nt" else "linux-x64",
             "--caller-dir", str(caller), "--include", str(inc1),
             "--cache-dir", str(entry_cache)],
            capture_output=True, text=True, timeout=120)
    r1 = run_entry()
    before_entry_files = set(entry_cache.glob("*.agni"))
    t1 = next(iter(before_entry_files)).read_text(encoding="utf-8") if len(before_entry_files) == 1 else ""
    expect("shadow: initial entry resolves from inc1",
           r1.returncode == 0 and "ENTRY_VAL: c_int = 33;" in t1, r1.stdout + r1.stderr + t1)
    (caller / "entry.h").write_text("#define ENTRY_VAL 44\n", encoding="utf-8")
    r2 = run_entry()
    new_entry_files = set(entry_cache.glob("*.agni")) - before_entry_files
    t2 = next(iter(new_entry_files)).read_text(encoding="utf-8") if len(new_entry_files) == 1 else ""
    expect("shadow: caller-dir entry.h invalidates warm cache",
           r2.returncode == 0 and len(new_entry_files) == 1 and "ENTRY_VAL: c_int = 44;" in t2,
           r2.stdout + r2.stderr + t2)


    # CR-001: failed __has_include lookup invalidated when the missing header appears.
    target = "windows-x64" if os.name == "nt" else "linux-x64"
    has_inc_root = work / "cr001_has_inc"
    has_inc_dir1 = has_inc_root / "inc1"
    has_inc_dir2 = has_inc_root / "inc2"
    has_inc_cache = has_inc_root / "cache"
    has_inc_dir1.mkdir(parents=True)
    has_inc_dir2.mkdir(parents=True)
    (has_inc_dir2 / "entry.h").write_text(
        '#if __has_include("opt.h")\n'
        '#include "opt.h"\n'
        '#else\n'
        '#define OPT_VAL 1\n'
        '#endif\n',
        encoding="utf-8",
    )
    def run_has_inc():
        return subprocess.run(
            [str(agni), "bind-c", "--cimport", "--header", "entry.h", "--module", "c::opt",
             "--target", target, "--caller-dir", str(has_inc_root),
             "--include", str(has_inc_dir1), "--include", str(has_inc_dir2),
             "--cache-dir", str(has_inc_cache)],
            capture_output=True, text=True, timeout=120,
        )
    hi1 = run_has_inc()
    hi1_files = list(has_inc_cache.glob("*.agni"))
    hi1_text = hi1_files[0].read_text(encoding="utf-8") if len(hi1_files) == 1 else ""
    expect("CR-001: initial __has_include miss binds fallback OPT_VAL=1",
           hi1.returncode == 0 and "OPT_VAL: c_int = 1;" in hi1_text, hi1.stdout + hi1.stderr + hi1_text)
    hi1_hit = run_has_inc()
    expect("CR-001: unchanged __has_include hits warm cache",
           hi1_hit.returncode == 0 and "is up to date" in hi1_hit.stdout, hi1_hit.stdout + hi1_hit.stderr)
    (has_inc_dir1 / "opt.h").write_text("#define OPT_VAL 2\n", encoding="utf-8")
    hi2 = run_has_inc()
    hi2_text = hi1_files[0].read_text(encoding="utf-8") if len(hi1_files) == 1 else ""
    expect("CR-001: creating previously missing opt.h invalidates cache",
           hi2.returncode == 0 and "is up to date" not in hi2.stdout and "OPT_VAL: c_int = 2;" in hi2_text,
           hi2.stdout + hi2.stderr + hi2_text)

    # CR-001: angled #include <sub.h> shadowed in inc1 when entry.h resides in inc2.
    ang_root = work / "cr001_angled"
    ang_dir1 = ang_root / "inc1"
    ang_dir2 = ang_root / "inc2"
    ang_cache = ang_root / "cache"
    ang_dir1.mkdir(parents=True)
    ang_dir2.mkdir(parents=True)
    (ang_dir2 / "entry.h").write_text('#include <sub.h>\n', encoding="utf-8")
    (ang_dir2 / "sub.h").write_text("#define ANG_SUB 10\n", encoding="utf-8")
    def run_ang():
        return subprocess.run(
            [str(agni), "bind-c", "--cimport", "--header", "entry.h", "--module", "c::ang",
             "--target", target, "--caller-dir", str(ang_root),
             "--include", str(ang_dir1), "--include", str(ang_dir2),
             "--cache-dir", str(ang_cache)],
            capture_output=True, text=True, timeout=120,
        )
    a1 = run_ang()
    a1_files = list(ang_cache.glob("*.agni"))
    a1_text = a1_files[0].read_text(encoding="utf-8") if len(a1_files) == 1 else ""
    expect("CR-001: initial angled <sub.h> resolves from inc2",
           a1.returncode == 0 and "ANG_SUB: c_int = 10;" in a1_text, a1.stdout + a1.stderr + a1_text)
    (ang_dir1 / "sub.h").write_text("#define ANG_SUB 20\n", encoding="utf-8")
    a2 = run_ang()
    a2_text = a1_files[0].read_text(encoding="utf-8") if len(a1_files) == 1 else ""
    expect("CR-001: adding inc1/sub.h shadows angled <sub.h> from inc2",
           a2.returncode == 0 and "is up to date" not in a2.stdout and "ANG_SUB: c_int = 20;" in a2_text,
           a2.stdout + a2.stderr + a2_text)

    # CR-001: nested includer dir shadows quoted #include "nest.h" previously found in inc1.
    nest_root = work / "cr001_nested"
    nest_dir1 = nest_root / "inc1"
    nest_dir2 = nest_root / "inc2" / "sub"
    nest_cache = nest_root / "cache"
    nest_dir1.mkdir(parents=True)
    nest_dir2.mkdir(parents=True)
    (nest_dir1 / "nest.h").write_text("#define NEST_VAL 5\n", encoding="utf-8")
    (nest_root / "inc2" / "entry.h").write_text('#include "sub/inner.h"\n', encoding="utf-8")
    (nest_dir2 / "inner.h").write_text('#include "nest.h"\n', encoding="utf-8")
    def run_nest():
        return subprocess.run(
            [str(agni), "bind-c", "--cimport", "--header", "entry.h", "--module", "c::nest",
             "--target", target, "--caller-dir", str(nest_root),
             "--include", str(nest_dir1), "--include", str(nest_root / "inc2"),
             "--cache-dir", str(nest_cache)],
            capture_output=True, text=True, timeout=120,
        )
    n1 = run_nest()
    n1_files = list(nest_cache.glob("*.agni"))
    n1_text = n1_files[0].read_text(encoding="utf-8") if len(n1_files) == 1 else ""
    expect("CR-001: initial nested quoted nest.h resolves from inc1",
           n1.returncode == 0 and "NEST_VAL: c_int = 5;" in n1_text, n1.stdout + n1.stderr + n1_text)
    (nest_dir2 / "nest.h").write_text("#define NEST_VAL 6\n", encoding="utf-8")
    n2 = run_nest()
    n2_text = n1_files[0].read_text(encoding="utf-8") if len(n1_files) == 1 else ""
    expect("CR-001: adding inc2/sub/nest.h shadows nested quoted include",
           n2.returncode == 0 and "is up to date" not in n2.stdout and "NEST_VAL: c_int = 6;" in n2_text,
           n2.stdout + n2.stderr + n2_text)

    # CR-001: computed #include MACRO stays conservative miss and still builds cleanly in c-interop.
    comp_root = work / "cr001_computed"
    (comp_root / "src").mkdir(parents=True)
    (comp_root / "inc").mkdir(parents=True)
    (comp_root / "inc" / "dyn.h").write_text("#define DYN_VAL 7\n", encoding="utf-8")
    (comp_root / "inc" / "entry.h").write_text('#define HDR "dyn.h"\n#include HDR\n', encoding="utf-8")
    (comp_root / "agni.toml").write_text(
        '[package]\nname = "cr001comp"\nversion = "0.1.0"\n\n'
        '[c-interop]\ninclude_dirs = ["inc"]\nheaders = { dyn = "entry.h" }\n', encoding="utf-8")
    (comp_root / "src" / "main.agni").write_text(
        'module main;\nimport c::dyn;\nfn main(): i32 { return (dyn::DYN_VAL - 7) as i32; }\n',
        encoding="utf-8")
    c_build1 = agni_run(agni, "build", comp_root)
    expect("CR-001: computed #include builds cleanly (no PKG0002)",
           c_build1.returncode == 0, c_build1.stdout + c_build1.stderr)
    c_build2 = agni_run(agni, "build", comp_root)
    expect("CR-001: computed #include misses conservatively on rebuild",
           c_build2.returncode == 0 and "is up to date" not in (c_build2.stdout + c_build2.stderr),
           c_build2.stdout + c_build2.stderr)


def shared_library_dirs_cases(agni, work):
    """CR-054: shared libraries in library_dirs / --link-dir propagate -L or /LIBPATH: cleanly."""
    sys.path.insert(0, str(Path(__file__).resolve().parent.parent.parent / "scripts"))
    import vendor_c
    clang = vendor_c.find_tool(None, ["clang"])
    if not clang:
        print("skip CR-054 shared library_dirs cases (clang not found)")
        return
    base = work / "cr054_shared"
    src_dir = base / "src"
    inc_dir = base / "inc"
    lib_dir = base / "extlib"
    src_dir.mkdir(parents=True)
    inc_dir.mkdir(parents=True)
    lib_dir.mkdir(parents=True)
    (inc_dir / "shdemo.h").write_text("int shdemo_val(void);\n", encoding="utf-8")
    c_file = base / "shdemo.c"
    c_file.write_text(
        "#ifdef _WIN32\n__declspec(dllexport)\n#endif\n"
        "int shdemo_val(void) { return 42; }\n",
        encoding="utf-8",
    )
    if os.name == "nt":
        dll_path = lib_dir / "shdemo.dll"
        imp_path = lib_dir / "shdemo.lib"
        subprocess.run(
            [clang, "-shared", str(c_file), "-o", str(dll_path), f"-Wl,/IMPLIB:{imp_path}"],
            check=True, env=vendor_c.msvc_environment(),
        )
    else:
        so_path = lib_dir / "libshdemo.so"
        subprocess.run([clang, "-shared", "-fPIC", str(c_file), "-o", str(so_path)], check=True)
    (base / "agni.toml").write_text(
        '[package]\nname = "cr054"\nversion = "0.1.0"\n\n'
        '[c-interop]\ninclude_dirs = ["inc"]\nlibrary_dirs = ["extlib"]\n'
        'libs = ["shdemo"]\nheaders = { shdemo = "shdemo.h" }\n',
        encoding="utf-8",
    )
    (src_dir / "main.agni").write_text(
        "module main;\nimport c::shdemo;\n"
        "fn main(): i32 { unsafe { return shdemo::shdemo_val() - 42; } }\n",
        encoding="utf-8",
    )
    link_line_file = base / "link_line.txt"
    env = dict(os.environ, AGNI_INTERNAL_LINK_LINE=str(link_line_file))
    built = agni_run(agni, "build", base, env=env)
    link_text = link_line_file.read_text(encoding="utf-8") if link_line_file.is_file() else ""
    if os.name == "nt":
        expect("CR-054: [c-interop] shared import lib in library_dirs links cleanly",
               built.returncode == 0 and "shdemo.lib" in link_text, built.stdout + built.stderr + link_text)
    else:
        expect("CR-054: [c-interop] shared-only lib in library_dirs emits -L and links cleanly",
               built.returncode == 0 and f"-L{lib_dir.resolve()}" in link_text and "-lshdemo" in link_text,
               built.stdout + built.stderr + link_text)

    # Verify direct --link-dir= emits platform search-path flag and invalidates cache on change.
    alt_dir = base / "altlib"
    alt_dir.mkdir()
    ll1 = base / "direct_ll1.txt"
    ll2 = base / "direct_ll2.txt"
    out_exe = base / ("direct" + EXE)
    main_standalone = base / "standalone.agni"
    main_standalone.write_text(
        'module main;\nextern C fn shdemo_val(): i32;\n'
        'fn main(): i32 { unsafe { return shdemo_val() - 42; } }\n',
        encoding="utf-8",
    )
    cache_root = base / "direct_cache"
    d1 = subprocess.run(
        [str(agni), "build", str(main_standalone), "--cache-root", str(cache_root),
         "-o", str(out_exe), f"--link-dir={lib_dir.resolve()}", "--link-lib=shdemo"],
        capture_output=True, text=True, timeout=120,
        env=dict(os.environ, AGNI_INTERNAL_LINK_LINE=str(ll1)),
    )
    ll1_text = ll1.read_text(encoding="utf-8") if ll1.is_file() else ""
    expected_flag = f"/LIBPATH:{lib_dir.resolve()}" if os.name == "nt" else f"-L{lib_dir.resolve()}"
    expect("CR-054: --link-dir emits platform linker search path flag",
           d1.returncode == 0 and expected_flag in ll1_text, d1.stdout + d1.stderr + ll1_text)
    d2 = subprocess.run(
        [str(agni), "build", str(main_standalone), "--cache-root", str(cache_root),
         "-o", str(out_exe), f"--link-dir={alt_dir.resolve()}", f"--link-dir={lib_dir.resolve()}",
         "--link-lib=shdemo"],
        capture_output=True, text=True, timeout=120,
        env=dict(os.environ, AGNI_INTERNAL_LINK_LINE=str(ll2)),
    )
    ll2_text = ll2.read_text(encoding="utf-8") if ll2.is_file() else ""
    alt_flag = f"/LIBPATH:{alt_dir.resolve()}" if os.name == "nt" else f"-L{alt_dir.resolve()}"
    expect("CR-054: changing --link-dir order invalidates cache and preserves precedence",
           d2.returncode == 0 and alt_flag in ll2_text and expected_flag in ll2_text
           and ll2_text.find(alt_flag) < ll2_text.find(expected_flag),
           d2.stdout + d2.stderr + ll2_text)


def cinterop_dedup_and_vendor_symlink_cases(agni, work):
    """CR-055 & CR-056: angled import deduplication across dirs and vendor symlink refusal."""
    # CR-055: cross-dir unresolved angled <stddef.h> (not in include_dirs/system_includes) coalesces.
    shared_root = work / "angled_shared"
    (shared_root / "src" / "a").mkdir(parents=True)
    (shared_root / "src" / "b").mkdir(parents=True)
    (shared_root / "agni.toml").write_text(
        '[package]\nname = "angshared"\nversion = "0.1.0"\n', encoding="utf-8")
    (shared_root / "src" / "a" / "one.agni").write_text(
        'module a::one;\nimport c "<stddef.h>" as cstd;\n'
        'pub fn v1(): i32 { let x: cstd::size_t = 5 as cstd::size_t; return x as i32; }\n', encoding="utf-8")
    (shared_root / "src" / "b" / "two.agni").write_text(
        'module b::two;\nimport c "<stddef.h>" as cstd;\n'
        'pub fn v2(): i32 { let x: cstd::size_t = 5 as cstd::size_t; return x as i32; }\n', encoding="utf-8")
    (shared_root / "src" / "main.agni").write_text(
        'module main;\nimport a::one;\nimport b::two;\n'
        'fn main(): i32 { return (one::v1() + two::v2()) - 10; }\n', encoding="utf-8")
    ok = agni_run(agni, "check", shared_root)
    ok_out = ok.stdout + ok.stderr
    expect("CR-055: cross-dir unresolved angled <stddef.h> coalesces cleanly",
           "conflicting C import bindings" not in ok_out
           and (ok.returncode == 0 or "--header not found inside declared roots" in ok_out),
           ok_out)

    # CR-055: shared angled import in include_dirs from two dirs coalesces and runs.
    inc_root = work / "angled_inc_shared"
    (inc_root / "src" / "a").mkdir(parents=True)
    (inc_root / "src" / "b").mkdir(parents=True)
    (inc_root / "inc").mkdir(parents=True)
    (inc_root / "inc" / "common.h").write_text("#define COMMON_VAL 5\n", encoding="utf-8")
    (inc_root / "agni.toml").write_text(
        '[package]\nname = "angincshared"\nversion = "0.1.0"\n\n'
        '[c-interop]\ninclude_dirs = ["inc"]\n', encoding="utf-8")
    (inc_root / "src" / "a" / "one.agni").write_text(
        'module a::one;\nimport c "<common.h>" as common;\n'
        'pub fn v1(): i32 { return common::COMMON_VAL as i32; }\n', encoding="utf-8")
    (inc_root / "src" / "b" / "two.agni").write_text(
        'module b::two;\nimport c "<common.h>" as common;\n'
        'pub fn v2(): i32 { return common::COMMON_VAL as i32; }\n', encoding="utf-8")
    (inc_root / "src" / "main.agni").write_text(
        'module main;\nimport a::one;\nimport b::two;\n'
        'fn main(): i32 { return (one::v1() + two::v2()) - 10; }\n', encoding="utf-8")
    ok_inc = agni_run(agni, "run", inc_root)
    expect("CR-055: angled <common.h> from two dirs coalesces cleanly",
           ok_inc.returncode == 0, ok_inc.stdout + ok_inc.stderr)

    # CR-055: same alias and same resolved header with differing include_dirs must conflict.
    diff_root = work / "angled_diff_inc"
    (diff_root / "src").mkdir(parents=True)
    (diff_root / "inc1").mkdir(parents=True)
    (diff_root / "inc2").mkdir(parents=True)
    (diff_root / "inc1" / "common.h").write_text('#include "cfg.h"\n#define CVAL CFG_X\n', encoding="utf-8")
    (diff_root / "inc1" / "cfg.h").write_text("#define CFG_X 1\n", encoding="utf-8")
    (diff_root / "inc2" / "cfg.h").write_text("#define CFG_X 2\n", encoding="utf-8")
    (diff_root / "agni.toml").write_text(
        '[package]\nname = "angdiff"\nversion = "0.1.0"\n\n'
        '[c-interop]\ninclude_dirs = ["inc1"]\nheaders = { common = "<common.h>" }\n\n'
        '[c-interop.alt]\ninclude_dirs = ["inc2"]\nheaders = { common = "<common.h>" }\n',
        encoding="utf-8")
    (diff_root / "src" / "main.agni").write_text("module main;\nfn main(): i32 { return 0; }\n", encoding="utf-8")
    conflict = agni_run(agni, "build", diff_root)
    expect("CR-055: same resolved header with differing include_dirs rejected",
           conflict.returncode != 0 and "conflicting C import bindings" in (conflict.stdout + conflict.stderr),
           conflict.stdout + conflict.stderr)

    # CR-056: bind-c --vendor on [c-interop] refuses symlinked vendor directory and preserves outside files.
    vroot = work / "cinterop_vendor_sym"
    outside = work / "cinterop_outside"
    (vroot / "src").mkdir(parents=True)
    (vroot / "inc").mkdir(parents=True)
    (vroot / "vendor").mkdir(parents=True)
    (outside / "c").mkdir(parents=True)
    sentinel_cx = outside / "c" / "demo.agni"
    sentinel_man = outside / "c" / "demo.bind-c.toml"
    sentinel_cx.write_text("// keep-cx\n", encoding="utf-8")
    sentinel_man.write_text("# keep-man\n", encoding="utf-8")
    (vroot / "inc" / "demo.h").write_text("#define DEMO_SYM 9\n", encoding="utf-8")
    (vroot / "agni.toml").write_text(
        '[package]\nname = "cinteropsym"\nversion = "0.1.0"\n\n'
        '[c-interop]\ninclude_dirs = ["inc"]\nheaders = { demo = "demo.h" }\n', encoding="utf-8")
    (vroot / "src" / "main.agni").write_text("module main;\nfn main(): i32 { return 0; }\n", encoding="utf-8")
    if link_dir(vroot / "vendor" / "c-import", outside):
        res = subprocess.run([str(agni), "bind-c", "--vendor", "--manifest-path", str(vroot / "agni.toml")],
                             capture_output=True, text=True, timeout=300)
        expect("CR-056: [c-interop] bind-c --vendor refuses symlinked vendor/c-import dir",
               res.returncode != 0 and "PKG0002" in (res.stdout + res.stderr)
               and sentinel_cx.read_text(encoding="utf-8") == "// keep-cx\n"
               and sentinel_man.read_text(encoding="utf-8") == "# keep-man\n"
               and not (vroot / ".agni" / "c-import" / "c" / "demo.agni").exists(),
               res.stdout + res.stderr)
    else:
        print("skip CR-056 vendor dir symlink (no junction / symlink support)")


def main():
    agni, work = (Path(arg).resolve() for arg in sys.argv[1:3])
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    os.environ["CIMP_SDK"] = str(work)
    os.environ["CIMP_REL"] = "relative/dir"
    root = build_cases(agni, work)
    lock_cases(agni, work)
    vendor_case(agni, work)
    vendor_drift_cases(agni, work)
    vendor_options_cases(agni, work)
    vendor_duplicate_inputs_case(agni, work)
    check_locked_case(agni, work)
    vendor_env_options_case(agni, work)
    vendor_no_options_case(agni, work)
    env_root_cases(agni, work)
    dylib_table_case(agni, work)
    cache_shadow_cases(agni, work)
    shared_library_dirs_cases(agni, work)
    cinterop_dedup_and_vendor_symlink_cases(agni, work)
    lsp_case(agni, root)
    lsp_cold_case(agni, work)
    module_case(agni, work)
    reject_cases(agni, work)
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all c-import cases pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
