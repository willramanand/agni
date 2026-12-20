"""Generate the Agni capability report and the two public feature tables."""
import argparse
import json
from pathlib import Path
import re
import sys
import tomllib

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "features.toml"
STAGES = {"parser", "checker", "borrow", "snapshot", "lsp", "lowering", "formatter"}
STATUSES = ("stable", "limited", "experimental", "unsupported", "planned", "removed")
BEGIN = "<!-- BEGIN generated feature inventory -->"
END = "<!-- END generated feature inventory -->"
# Probes are test functions with fixed behavior. A table edit cannot turn a
# successful CLI invocation into a rejection or reuse another feature's probe.
CLI_PAIRS = {
    "formatter": ("@formatter", "@bad_formatter", "E0004"),
    "language_server": ("@lsp", "@bad_lsp", "E0202"),
    "documentation": ("@doc", "@bad_doc", "E0702"),
    "local_modules": ("@sources", "@missing_plan", "E0005"),
    "target_conditions": ("@cross_check", "@bad_target", "E0901"),
    "native_linking": ("@native", "@missing_symbol", "E9002"),
    "parallel_codegen": ("@llvm_objects", "@bad_jobs", "E0005"),
    "cross_compilation": ("@cross_object", "@cross_link", "E0901"),
    "C_ABI_execution": ("@host_c", "@unsafe_host_c", "E0830"),
    "binding_generation": ("@bind", "@binding_collision", "E0611"),
    "packages": ("@project", "@bad_project", "PKG0002"),
}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def repo_file(name):
    path = ROOT / name
    require(not Path(name).is_absolute() and path.resolve().is_relative_to(ROOT) and path.is_file(),
            f"missing repository file {name!r}")


def names(key, row):
    return [key, *row.get("also", [])]


def cli_contracts(key):
    if key not in CLI_PAIRS:
        return {}
    positive, negative, code = CLI_PAIRS[key]
    return {positive: None, negative: code}


def validate(data):
    meta = data["inventory"]
    require(meta["schema_version"] == "2.0", "unexpected capability schema")
    registry = (ROOT / "src/diagnostic_index.inc").read_text(encoding="utf-8")
    codes = set(re.findall(r"^DIAGNOSTIC\((E\d{4}),", registry, re.M))
    reserved = set(re.findall(r'^DIAGNOSTIC\((E\d{4}), "reserved for ', registry, re.M))
    require(reserved == set(meta["reserved_diagnostics"]), "reserved diagnostic list differs from registry")
    targets = set(re.findall(r'TargetDescription\{\s*"([^"]+)"', (ROOT / "src/target.cpp").read_text(encoding="utf-8")))
    require("compiler" not in data and "project" not in data, "use one [cli] table")
    wire = data.get("cli", {})
    require(isinstance(wire, dict) and set(wire) == {
        "commands", "supported_seed_cases", "supported_syntax_seed_cases",
        "supported_c_interop_seed_cases", "sources", "language_server",
    }, "missing or unexpected CLI capability field")
    commands = wire["commands"]
    require(isinstance(commands, list) and
            all(isinstance(name, str) and re.fullmatch(r"[a-z][a-z0-9-]*", name) for name in commands) and
            len(commands) == len(set(commands)) and {"capabilities", "ui"} <= set(commands) and
            not {"migrate", "self-update", "agni", "agnic", "crux", "cruxc"} & set(commands),
            "invalid public commands")
    require(set(data["stages"]["frontend"]) == STAGES, "incomplete frontend stage map")
    for owner in data["stages"].values():
        for path in owner.values():
            repo_file(path)
    mapped = set()
    ids = set()
    require(CLI_PAIRS.keys() <= data["feature"].keys(), "missing command evidence")
    for key, row in data["feature"].items():
        for name in names(key, row):
            require(re.fullmatch(r"[A-Za-z][A-Za-z_0-9]*", name) and name not in ids, f"invalid or repeated ID {name}")
            ids.add(name)
        require(row["kind"] in ("language", "compiler", "tool", "std"), f"{key}: unknown kind")
        require(row["stages"] in data["stages"], f"{key}: missing stage map")
        if row["kind"] in ("language", "std"):
            require(row["stages"] == "frontend", f"{key}: missing frontend stages")
        if "owner" in row:
            repo_file(row["owner"])
        require(re.fullmatch("M[0-7]", row["milestone"]), f"{key}: unknown milestone")
        require(row["targets"] == ["*"] or (row["targets"] and set(row["targets"]) <= targets),
                f"{key}: invalid target list")
        require(row["status"] in STATUSES, f"{key}: unknown status")
        active = row["status"] in ("stable", "limited", "experimental")
        require(bool(row["evidence"]) == active and row["negative"], f"{key}: evidence does not match status")
        require(row["diagnostics"], f"{key}: missing diagnostic map")
        mapped.update(c for c in row["diagnostics"] if c.startswith("E"))
        for test in [*row["evidence"], *(n["test"] for n in row["negative"])]:
            if test.endswith(".agni"):
                repo_file(test)
        for case in row["negative"]:
            code = case["code"]
            require(code in row["diagnostics"] and (code in codes or re.fullmatch(r"PKG\d{4}", code)),
                    f"{key}: unmapped rejection {code}")
        cli = [(test, None) for test in row["evidence"] if test.startswith("@")]
        cli += [(n["test"], n["code"]) for n in row["negative"] if n["test"].startswith("@")]
        require(len(cli) == len(dict(cli)) and dict(cli) == cli_contracts(key),
                f"{key}: missing or incompatible CLI evidence")
        if row["status"] == "limited":
            require(any(n.get("limit") for n in row["negative"]), f"{key}: missing checked limit")
    require(mapped == codes - reserved, f"diagnostic map mismatch {sorted(mapped ^ (codes - reserved))}")
    require(data["feature"]["generators"]["status"] == "removed", "gen fn is removed")


def fields(data):
    """Generated wire fields. An absent version means no historical claim was made."""
    meta = data["inventory"]
    features = {}
    for key, row in data["feature"].items():
        limits = [{"code": n["code"], "description": n["limit"]} for n in row["negative"] if n.get("limit")]
        for name in names(key, row):
            features[name] = {"title": row["title"], "kind": row["kind"], "status": row["status"], "targets": row["targets"],
                              "since": row.get("since"), "limits": limits, "requires": row.get("requires", [])}
    return {"schema_version": meta["schema_version"], "edition": meta.get("edition"),
            "minimum_compiler_version": meta.get("minimum_compiler_version"), "features": features,
            **data["cli"]}


def header(data):
    # Keep generated literals small and the CLI independent of a TOML install.
    lines = ["// Generated by scripts/gen_features.py from features.toml.", "#pragma once",
             "#include <ostream>", "", "namespace crux::inventory {", "inline void write(std::ostream& out) {"]

    def emit(body):
        require(')json"' not in body and len(body) < 16000, "invalid generated literal")
        lines.append('    out << R"json(' + body + ')json";')

    for index, (field, value) in enumerate(fields(data).items()):
        prefix = ("," if index else "") + json.dumps(field) + ":"
        if field == "features":
            emit(prefix + "{")
            for i, (key, record) in enumerate(value.items()):
                emit(("," if i else "") + json.dumps(key) + ":" + json.dumps(record, separators=(",", ":")))
            emit("}")
        else:
            emit(prefix + json.dumps(value, separators=(",", ":")))
    lines.extend(["}", ""])
    lines.append("} // namespace crux::inventory")
    return "\n".join(lines) + "\n"


def summary(data):
    yield "| Scope | " + " | ".join(status.title() for status in STATUSES) + " |"
    yield "| --- |" + " ---: |" * len(STATUSES)
    records = fields(data)["features"].values()
    for kind, title in (("language", "Language"), ("std", "Standard library"),
                        ("compiler", "Compiler"), ("tool", "Project tool")):
        group = [r["status"] for r in records if r["kind"] == kind]
        yield f"| {title} | " + " | ".join(str(group.count(status)) for status in STATUSES) + " |"


def appendix(data):
    yield "| Stage | Feature IDs | Status | Targets | Scope and checked limits |"
    yield "| --- | --- | --- | --- | --- |"
    for key, row in data["feature"].items():
        ids = ", ".join(f"`{name}`" for name in names(key, row))
        targets = "All profiles" if row["targets"] == ["*"] else ", ".join(row["targets"])
        notes = [n["limit"] + " (" + n["code"] + ")" for n in row["negative"] if n.get("limit")]
        detail = row["title"] + (". " + " ".join(notes) if notes else "")
        yield f"| {row['milestone']} | {ids} | {row['status']} | {targets} | {detail} |"


def table(path, rows):
    source = path.read_text(encoding="utf-8")
    require(source.count(BEGIN) == source.count(END) == 1 and source.index(BEGIN) < source.index(END),
            f"{path}: expected one ordered pair of generated table markers")
    return source.split(BEGIN)[0] + "\n".join([BEGIN, *rows, END]) + source.split(END)[1]


def generate(data, check=True):
    validate(data)
    readme = ROOT / "README.md"
    spec = ROOT / "docs/Agni_Language_Spec.md"
    outputs = {ROOT / "src/language/feature_inventory.inc": header(data),
               readme: table(readme, summary(data)), spec: table(spec, appendix(data))}
    for path, text in outputs.items():
        if check:
            require(path.is_file() and path.read_text(encoding="utf-8") == text,
                    f"{path} is stale. Run scripts/gen_features.py")
        else:
            path.write_text(text, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    try:
        generate(tomllib.loads(SOURCE.read_text(encoding="utf-8")), args.check)
    except (KeyError, ValueError, OSError) as error:
        sys.exit(f"features.toml: {error}")
