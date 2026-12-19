"""Check QPACK's bounded reverse lookup against its public static table."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


SOURCE = """module qpack_lookup;
import std::http::qpack;
import std::string::StringView;

fn same(a: usize?, b: usize?): bool {
    if let lhs = a {
        if let rhs = b {
            return lhs == rhs;
        }
        return false;
    }
    return b == null;
}

fn reference(name: StringView, value: StringView?): usize? {
    for (i in 0..qpack::STATIC_TABLE_LEN) {
        if let entry = qpack::static_entry(i) {
            if (entry.0 != name) {
                continue;
            }
            if let wanted = value {
                if (entry.1 != wanted) {
                    continue;
                }
            }
            return i;
        }
    }
    return null;
}

fn main(): i32 {
    if (qpack::STATIC_TABLE_LEN != 99) {
        return 1;
    }
    if let invalid = qpack::static_entry(qpack::STATIC_TABLE_LEN) {
        return 2;
    }
    for (i in 0..qpack::STATIC_TABLE_LEN) {
        if let row = qpack::static_entry(i) {
            let name = row.0;
            if (!same(qpack::find_static_name(name), reference(name, null))) {
                return 3;
            }
            if (qpack::find_static_exact(name, "__unknown__") != null) {
                return 4;
            }
            for (j in 0..qpack::STATIC_TABLE_LEN) {
                if let other = qpack::static_entry(j) {
                    let value = other.1;
                    if (!same(qpack::find_static_exact(name, value), reference(name, value))) {
                        return 5;
                    }
                } else {
                    return 6;
                }
            }
        } else {
            return 7;
        }
    }
    let misses: StringView[8] = ["", "Age", "axe", ":Method", ":statuS", "x-frame-optionX",
                                  "access-control-allow-headerX", "accept-languagE"];
    for (key in misses) {
        if (qpack::find_static_name(*key) != null || qpack::find_static_exact(*key, "") != null) {
            return 8;
        }
    }
    return 0;
}
"""


def main(agni: Path) -> None:
    with tempfile.TemporaryDirectory(prefix="agni qpack lookup ") as directory:
        root = Path(directory)
        source = root / "main.agni"
        source.write_text(SOURCE, encoding="utf-8")
        program = root / ("lookup.exe" if os.name == "nt" else "lookup")
        subprocess.run([agni, "build", source, "-o", program], cwd=root, check=True, timeout=240,
                       env=dict(os.environ, AGNI_DAEMON="off"))
        subprocess.run([program], cwd=root, check=True, timeout=60)
        print("QPACK lookup passed all 99 names, 9801 name/value pairs and negative cases")


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
