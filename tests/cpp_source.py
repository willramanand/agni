"""Layout-independent source checks shared by compiler regression tests."""

import re

CPP_SUFFIXES = frozenset({".cpp", ".cc", ".hpp", ".h", ".inc", ".def"})


def source_paths(root, suffixes=CPP_SUFFIXES):
    paths = [p for p in sorted(root.rglob("*"))
             if p.suffix.lower() in suffixes and p.is_file()]
    if not paths:
        raise AssertionError(f"No C++ sources under {root}")
    return paths


def borrow_sources(root):
    """Check one borrow entry point and every private rule in its directory."""
    paths = source_paths(root)
    drivers = [p for p in paths if p.relative_to(root).as_posix() in
               ("borrowing.cpp", "borrowing.cc", "borrow/check_borrows.cpp", "borrow/check_borrows.cc")]
    if len(drivers) != 1:
        raise AssertionError(f"Expected one borrow implementation, got {drivers}")
    return [p for p in paths if p == drivers[0] or p.relative_to(root).parts[0] == "borrow"]


def parser_sources(root):
    """Producer paths for diagnostics, including private syntax helpers."""
    paths = source_paths(root)
    names = [p.relative_to(root).as_posix() for p in paths]
    drivers = [name for name in names if name in
               ("parser.cpp", "parser.cc", "syntax/parser.cpp", "syntax/parser.cc")]
    if len(drivers) != 1:
        raise AssertionError(f"Expected one parser implementation, got {drivers}")
    return [name for name in names if name == drivers[0] or name.startswith("syntax/")]


# Respect quoted comment delimiters and braces. Keep simple string literals
# for annotation and environment checks, mask other literals as one token.
LEXEME = re.compile(
    r'//[^\n]*|/\*.*?\*/|R"(?P<delim>[^()\\\s]{0,16})\((?P<raw>.*?)\)(?P=delim)"|'
    r'"(?:\\.|[^"\\\n])*"|(?<!\w)\'(?:\\.|[^\'\\\n])*\'', re.S)


def without_comments(text):
    def mask(match):
        token = match[0]
        if token.startswith("/"):
            return " "
        if match["raw"] is not None:
            return '"' + match["raw"] + '"' if re.fullmatch(r"[.$\w]+", match["raw"]) else '""'
        return token

    return LEXEME.sub(mask, text.replace("\\\n", ""))


def compact(text):
    def mask(match):
        return match[0] if re.fullmatch(r'"[.$\w]+"', match[0]) else '""'

    code = LEXEME.sub(mask, without_comments(text))
    code = re.sub(r'(?<=[.$\w])"\s*"(?=[.$\w])', '', code)
    # Do not merge adjacent identifiers, e.g. "const auto fault".
    return re.sub(r"(?<=\w)(\s+)(?=\w)|\s+", lambda m: " " if m[1] else "", code)


def blocks(text, prefix):
    """Yield the spans enclosed by a matching braced statement."""
    for start in re.finditer(r"\b" + re.escape(prefix + "{"), text):
        depth = 1
        for brace in re.finditer("[{}]", text[start.end():]):
            depth += 1 if brace[0] == "{" else -1
            if not depth:
                yield start.end(), start.end() + brace.start()
                break
        else:
            raise AssertionError(f"Unclosed block after {prefix}")


def enclosing_blocks(code, position):
    stack = []
    for brace in re.finditer("[{}]", code[:position]):
        if brace[0] == "{":
            stack.append(brace.start())
        elif stack:
            stack.pop()
    return stack


def check_ir_parser(root):
    calls = []
    inputs = []
    for path in source_paths(root):
        source = path.read_text(encoding="utf-8")
        if "LLVMParseIRInContext2" not in source and "ir_fault" not in source:
            continue
        code = compact(source)
        reads = list(re.finditer(r'\bfault=ir_fault\(EnvironmentValue\("AGNI_INTERNAL_IR_FAULT"\)\);', code))
        inputs.extend([path] * len(reads))
        for call in re.finditer(r"\bLLVMParseIRInContext2\)*\(", code):
            scopes = enclosing_blocks(code, call.start())
            if not scopes or not code[:scopes[-1]].endswith("if(fault==IrFault::Text&&cgu==0)"):
                raise AssertionError(f"{path}: IR parser outside the first-CGU text fault guard")
            if len(reads) != 1 or reads[0].start() >= scopes[-1]:
                raise AssertionError(f"{path}: missing prior internal fault input")
            parent = enclosing_blocks(code, reads[0].start())
            if parent != scopes[:len(parent)]:
                raise AssertionError(f"{path}: internal fault input in unrelated scope")
            calls.append(path)
    # An unrelated read in a different translation unit cannot establish
    # that this call uses the internal fault value.
    if len(calls) != 1 or inputs != calls:
        raise AssertionError(f"Expected one IR parser call with its internal fault input: {calls}, {inputs}")


D_BUCKET = re.compile(
    r'"std\.(?:env|io\.?|thread|crash|os\.signal|fmt|sys\.vendor\.|flags|hash|'
    r'memory\.arena|dylib|cell|sync\.mutex|sync\.once)"')


def sets_hooks(body, prefix):
    for name in ("args", "ignore_sigpipe", "main_thread", "executable"):
        destination = prefix + name
        value = destination + "||posix" if name in ("args", "ignore_sigpipe") else "true"
        if f'if(*a.text=="{name}"){{{destination}={value};' not in body:
            return False
    return True


def check_runtime_hooks(root):
    owners = {"hooks.": [], "": []}
    vendor = []
    for path in source_paths(root):
        source = path.read_text(encoding="utf-8")
        if not any(word in source for word in ("runtime", "vendor", "std.", '"std"')):
            continue
        code = compact(source)
        # The parser's implicit import and the sealed contract registry
        # contain names as data, independently of hook dispatch.
        dispatch = code.replace('m.imports.push_back({"std.io","$io",span,{},false});', "")
        dispatch = re.sub(r'\{"\w+","std\.[\w.]+","[\w.]+",\d+,\d+,ContractRole::\w+\}', "", dispatch)
        match = D_BUCKET.search(dispatch)
        if match:
            raise AssertionError(f"{path}: unexpected D-bucket name {match[0]}")
        if 'if(a.space=="link"&&a.name=="vendor"){marked_vendor=true;' in code:
            vendor.append(path)
        for begin, end in blocks(code, "for(const auto&a:f.annotations)"):
            body = code[begin:end]
            if not body.startswith('if(a.space!="runtime"||a.name!="hook"||!a.text){continue;}'):
                continue
            for prefix, paths in owners.items():
                if sets_hooks(body, prefix):
                    paths.append(path)
    if any(len(paths) != 1 for paths in owners.values()) or len(vendor) != 1:
        raise AssertionError(f"Expected lowering and cache hook dispatch and vendor demand: {owners}, {vendor}")
