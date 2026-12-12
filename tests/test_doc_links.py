"""Self-test for scripts/check_doc_links.py bare doc-name rule (`README.md` in backticks, no path).

Usage: python -I tests/test_doc_links.py <work_dir>
Builds a tiny fake repo in work_dir: one real cited doc passes, one planted dead name fails.
"""
import os
import shutil
import subprocess
import sys

SCRIPT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "scripts", "check_doc_links.py")


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)


def run(root):
    proc = subprocess.run([sys.executable, "-I", SCRIPT, root], capture_output=True, text=True)
    return proc.returncode, proc.stdout


def main():
    work = os.path.abspath(sys.argv[1])
    shutil.rmtree(work, ignore_errors=True)
    record = os.path.join(work, "docs", "architecture", "real-doc.md")
    header = "# Real\n\n> Status — proposed. Reviewed at `123456789`.\n"
    write(record, header)
    write(os.path.join(work, "docs", "manual", "01-tour.md"), "# Tour\n")
    write(os.path.join(work, "ROADMAP.md"), "Planned: `future-doc.md`.\n")
    page = os.path.join(work, "docs", "architecture", "cite.md")
    write(page, header + "\nSee `real-doc.md` \"Steps\" and `01-tour.md:3`.\n")
    code, out = run(work)
    if code != 0:
        print("FAIL: real names reported dead:\n" + out)
        return 1
    write(page, header + "\nSee `real-doc.md` and `planted-dead.md` \"one copy\".\n")
    code, out = run(work)
    if code != 1 or "doc planted-dead.md" not in out or "real-doc.md" in out:
        print(f"FAIL: planted dead name not caught (exit {code}):\n" + out)
        return 1
    write(page, header)
    for state in ("implemented", "accepted", "superseded", "historical"):
        write(record, header.replace("proposed", state))
        code, out = run(work)
        if code:
            print(f"FAIL: valid status {state} rejected\n" + out)
            return 1
    for text, expected in [
        ("# Missing\n", "expected architecture status"),
        (header.replace("proposed", "maybe"), "expected architecture status"),
        (header.replace("123456789", "main"), "review revision"),
        (header + "\nStatus: design\n", "conflicting architecture status"),
        (header + "\n[bad](file:///C:/old/README.md)\n", "machine-local link"),
    ]:
        write(record, text)
        code, out = run(work)
        if code != 1 or expected not in out:
            print(f"FAIL: did not detect {expected}\n" + out)
            return 1
    shutil.rmtree(work, ignore_errors=True)
    print("test_doc_links: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
