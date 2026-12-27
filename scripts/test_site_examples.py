"""Check the language examples embedded in the site's landing page."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def main():
    compiler = Path(sys.argv[1]).resolve(strict=True)
    site = Path(__file__).resolve().parents[1] / "site"
    page = (site / "src/pages/HomePage.tsx").read_text(encoding="utf-8")
    pattern = r'file: "(\w+\.agni)",\s+docSlug: "[^"]+",(?:\s+(?:output|command): (?:"[^"]*"|`(?:\\.|[^`])*`),)*\s+code: `((?:\\.|[^`])+)`'
    blocks = re.findall(pattern, page)
    if not blocks or len(blocks) != page.count("code: `"):
        raise SystemExit("Could not locate every homepage example")
    failed = []
    with tempfile.TemporaryDirectory(prefix="agni-site-") as folder:
        for name, snippet in blocks:
            path = Path(folder) / name
            path.write_text(snippet.replace("\\`", "`") + "\n", encoding="utf-8")
            print(f"Checking {name}", flush=True)
            if subprocess.run([compiler, "check", path, "--no-daemon"], cwd=folder).returncode:
                failed.append(name)
    if failed:
        raise SystemExit("Failed examples: " + ", ".join(failed))


if __name__ == "__main__":
    main()
