"""Real structured C11 preprocessor + lexer + recursive-descent declaration parser.

Designed for verifying Agni `--emit-header` C headers (and general C11 headers)
without regex scraping of declarations.

Handles:
- Line splices, block/line comments, string/character literals
- Conditional preprocessor directives (#if, #ifdef, #ifndef, #elif, #else, #endif)
  with integer/defined() expression evaluation
- Object-like and function-like #define macro expansion with cycle protection
- #include directive skipping (records included headers)
- Full C11 token stream (identifiers, keywords, literals, operators, punctuation)
- Typedef resolution (with cycle detection)
- struct / union / enum / opaque forward declarations
- _Static_assert / static_assert
- Qualifiers (const, volatile, restrict, _Atomic), storage/ABI specifiers
  (extern, static, inline, __attribute__((...)), __declspec(...), _Alignas(...))
- Complex nested declarators (pointers, pointer-to-const, arrays, function pointers)
- Function prototypes including parameter names and variadic `...` detection
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Dict, List, Optional, Sequence, Set, Tuple, Union


class CParseError(Exception):
    """Raised on malformed C headers or unsupported preprocessor constructs."""

    def __init__(self, message: str, line: int = 0, col: int = 0) -> None:
        self.line = line
        self.col = col
        loc = f"line {line}:{col}: " if line > 0 else ""
        super().__init__(f"{loc}{message}")


# ---------------------------------------------------------------------------
# AST Representation
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class BuiltinType:
    name: str  # canonical e.g. "void", "bool", "int32_t", "uint64_t", "char", "float", "double", "size_t"
    is_const: bool = False
    is_volatile: bool = False


@dataclass(frozen=True)
class NamedType:
    kind: str  # "typedef" | "struct" | "union" | "enum"
    name: str
    is_const: bool = False
    is_volatile: bool = False


@dataclass(frozen=True)
class PointerType:
    pointee: "CType"
    is_const: bool = False
    is_volatile: bool = False
    is_restrict: bool = False


@dataclass(frozen=True)
class ArrayType:
    element: "CType"
    length: Optional[int] = None  # None for unsized []


@dataclass(frozen=True)
class FunctionPointerType:
    return_type: "CType"
    params: Tuple["CParam", ...]
    is_variadic: bool = False
    is_const: bool = False


CType = Union[BuiltinType, NamedType, PointerType, ArrayType, FunctionPointerType]


@dataclass(frozen=True)
class CParam:
    name: Optional[str]
    param_type: CType


@dataclass(frozen=True)
class CField:
    name: str
    field_type: CType
    bit_width: Optional[int] = None


@dataclass(frozen=True)
class RecordDecl:
    kind: str  # "struct" | "union"
    name: str
    fields: Tuple[CField, ...]
    is_forward: bool = False
    is_packed: bool = False
    line: int = 0


@dataclass(frozen=True)
class EnumDecl:
    name: Optional[str]
    members: Tuple[Tuple[str, Optional[int]], ...]
    line: int = 0


@dataclass(frozen=True)
class TypedefDecl:
    name: str
    target_type: CType
    line: int = 0


@dataclass(frozen=True)
class FunctionDecl:
    name: str
    return_type: CType
    params: Tuple[CParam, ...]
    is_variadic: bool = False
    is_static: bool = False
    is_inline: bool = False
    is_extern: bool = False
    visibility: Optional[str] = None
    attributes: Tuple[str, ...] = ()
    line: int = 0


@dataclass(frozen=True)
class VarDecl:
    name: str
    var_type: CType
    is_extern: bool = False
    is_static: bool = False
    line: int = 0


@dataclass(frozen=True)
class StaticAssertDecl:
    expr: str
    message: str
    line: int = 0


@dataclass
class CTranslationUnit:
    includes: List[str] = field(default_factory=list)
    typedefs: Dict[str, TypedefDecl] = field(default_factory=dict)
    records: Dict[Tuple[str, str], RecordDecl] = field(default_factory=dict)
    enums: List[EnumDecl] = field(default_factory=list)
    functions: Dict[str, FunctionDecl] = field(default_factory=dict)
    variables: Dict[str, VarDecl] = field(default_factory=dict)
    static_asserts: List[StaticAssertDecl] = field(default_factory=list)
    macros: Dict[str, str] = field(default_factory=dict)

    def resolve_type(self, ctype: CType, _seen: Optional[Set[str]] = None) -> CType:
        """Resolve typedef aliases recursively with cycle detection."""
        seen = set() if _seen is None else set(_seen)
        if isinstance(ctype, NamedType) and ctype.kind == "typedef":
            if ctype.name in _CANONICAL_STD_TYPEDEFS:
                return BuiltinType(
                    name=ctype.name,
                    is_const=ctype.is_const,
                    is_volatile=ctype.is_volatile,
                )
            if ctype.name in self.typedefs and ctype.name not in seen:
                seen.add(ctype.name)
                resolved = self.resolve_type(self.typedefs[ctype.name].target_type, seen)
                if ctype.is_const or ctype.is_volatile:
                    resolved = _merge_cv(resolved, ctype.is_const, ctype.is_volatile)
                return resolved
        if isinstance(ctype, PointerType):
            return PointerType(
                pointee=self.resolve_type(ctype.pointee, seen),
                is_const=ctype.is_const,
                is_volatile=ctype.is_volatile,
                is_restrict=ctype.is_restrict,
            )
        if isinstance(ctype, ArrayType):
            return ArrayType(
                element=self.resolve_type(ctype.element, seen),
                length=ctype.length,
            )
        if isinstance(ctype, FunctionPointerType):
            return FunctionPointerType(
                return_type=self.resolve_type(ctype.return_type, seen),
                params=tuple(
                    CParam(p.name, self.resolve_type(p.param_type, seen))
                    for p in ctype.params
                ),
                is_variadic=ctype.is_variadic,
                is_const=ctype.is_const,
            )
        return ctype


def _merge_cv(ctype: CType, is_const: bool, is_volatile: bool) -> CType:
    if isinstance(ctype, BuiltinType):
        return BuiltinType(ctype.name, ctype.is_const or is_const, ctype.is_volatile or is_volatile)
    if isinstance(ctype, NamedType):
        return NamedType(ctype.kind, ctype.name, ctype.is_const or is_const, ctype.is_volatile or is_volatile)
    if isinstance(ctype, PointerType):
        return PointerType(ctype.pointee, ctype.is_const or is_const, ctype.is_volatile or is_volatile, ctype.is_restrict)
    if isinstance(ctype, FunctionPointerType):
        return FunctionPointerType(ctype.return_type, ctype.params, ctype.is_variadic, ctype.is_const or is_const)
    return ctype


_CANONICAL_STD_TYPEDEFS: Set[str] = {
    "int8_t", "uint8_t",
    "int16_t", "uint16_t",
    "int32_t", "uint32_t",
    "int64_t", "uint64_t",
    "intptr_t", "uintptr_t",
    "size_t", "ssize_t", "ptrdiff_t",
    "bool", "_Bool",
    "jboolean", "jbyte", "jchar", "jshort", "jint", "jlong", "jfloat", "jdouble",
    "jsize", "jobject", "jclass", "jstring", "jbyteArray", "jthrowable",
}


def format_ctype(ctype: CType) -> str:
    """Deterministic human-readable formatting of a CType AST node."""
    if isinstance(ctype, BuiltinType):
        parts = []
        if ctype.is_const:
            parts.append("const")
        if ctype.is_volatile:
            parts.append("volatile")
        parts.append(ctype.name)
        return " ".join(parts)
    if isinstance(ctype, NamedType):
        parts = []
        if ctype.is_const:
            parts.append("const")
        if ctype.is_volatile:
            parts.append("volatile")
        if ctype.kind in ("struct", "union", "enum"):
            parts.append(ctype.kind)
        parts.append(ctype.name)
        return " ".join(parts)
    if isinstance(ctype, PointerType):
        quals = []
        if ctype.is_const:
            quals.append("const")
        if ctype.is_volatile:
            quals.append("volatile")
        if ctype.is_restrict:
            quals.append("restrict")
        suffix = (" " + " ".join(quals)) if quals else ""
        return f"{format_ctype(ctype.pointee)}*{suffix}"
    if isinstance(ctype, ArrayType):
        dim = "" if ctype.length is None else str(ctype.length)
        return f"{format_ctype(ctype.element)}[{dim}]"
    if isinstance(ctype, FunctionPointerType):
        params = ", ".join(format_ctype(p.param_type) for p in ctype.params)
        if ctype.is_variadic:
            params = f"{params}, ..." if params else "..."
        if not params:
            params = "void"
        cqual = "const " if ctype.is_const else ""
        return f"{format_ctype(ctype.return_type)} (*{cqual})({params})"
    return str(ctype)


# ---------------------------------------------------------------------------
# Lexer
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class Token:
    kind: str  # "IDENT" | "INT" | "FLOAT" | "STR" | "CHAR" | "PUNCT" | "EOF"
    text: str
    line: int
    col: int


_TWO_CHAR_PUNCT = {
    "==", "!=", "<=", ">=", "&&", "||", "<<", ">>", "->", "++", "--",
    "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "##",
}
_THREE_CHAR_PUNCT = {"...", "<<=", ">>="}

_TYPE_KEYWORDS = {
    "void", "char", "short", "int", "long", "float", "double",
    "signed", "unsigned", "bool", "_Bool",
    "struct", "union", "enum",
}
_QUAL_KEYWORDS = {"const", "volatile", "restrict", "__restrict", "__restrict__", "_Atomic"}
_STORAGE_KEYWORDS = {
    "extern", "static", "inline", "__inline", "__inline__",
    "register", "auto", "typedef", "_Thread_local",
}
_STATIC_ASSERT_KEYWORDS = {"_Static_assert", "static_assert"}


def _tokenize(text: str, start_line: int = 1) -> List[Token]:
    tokens: List[Token] = []
    n = len(text)
    i = 0
    line = start_line
    col = 1

    while i < n:
        ch = text[i]
        if ch in " \t\r\f\v":
            i += 1
            col += 1
            continue
        if ch == "\n":
            i += 1
            line += 1
            col = 1
            continue
        # Comments (if any remain outside preprocessor)
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] != "\n":
                i += 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            i += 2
            col += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                if text[i] == "\n":
                    line += 1
                    col = 1
                else:
                    col += 1
                i += 1
            if i + 1 >= n:
                raise CParseError("unterminated block comment", line, col)
            i += 2
            col += 2
            continue
        # String / char literal
        if ch in ('"', "'"):
            quote = ch
            sline, scol = line, col
            start = i
            i += 1
            col += 1
            while i < n:
                c = text[i]
                if c == "\\" and i + 1 < n:
                    if text[i + 1] == "\n":
                        line += 1
                        col = 1
                    else:
                        col += 2
                    i += 2
                    continue
                if c == "\n":
                    line += 1
                    col = 1
                else:
                    col += 1
                i += 1
                if c == quote:
                    break
            else:
                raise CParseError(f"unterminated literal starting with {quote}", sline, scol)
            kind = "STR" if quote == '"' else "CHAR"
            tokens.append(Token(kind, text[start:i], sline, scol))
            continue
        # Identifier
        if ch.isalpha() or ch == "_":
            sline, scol = line, col
            start = i
            while i < n and (text[i].isalnum() or text[i] == "_"):
                i += 1
                col += 1
            tokens.append(Token("IDENT", text[start:i], sline, scol))
            continue
        # Number
        if ch.isdigit():
            sline, scol = line, col
            start = i
            is_float = False
            while i < n and (text[i].isalnum() or text[i] in "._"):
                if text[i] == ".":
                    is_float = True
                i += 1
                col += 1
            tokens.append(Token("FLOAT" if is_float else "INT", text[start:i], sline, scol))
            continue
        # Punctuation
        sline, scol = line, col
        if i + 3 <= n and text[i : i + 3] in _THREE_CHAR_PUNCT:
            tokens.append(Token("PUNCT", text[i : i + 3], sline, scol))
            i += 3
            col += 3
            continue
        if i + 2 <= n and text[i : i + 2] in _TWO_CHAR_PUNCT:
            tokens.append(Token("PUNCT", text[i : i + 2], sline, scol))
            i += 2
            col += 2
            continue
        tokens.append(Token("PUNCT", ch, sline, scol))
        i += 1
        col += 1

    tokens.append(Token("EOF", "", line, col))
    return tokens


# ---------------------------------------------------------------------------
# Preprocessor (structured line-based + expression evaluator + macro expander)
# ---------------------------------------------------------------------------

@dataclass
class _Macro:
    name: str
    params: Optional[List[str]]  # None => object-like
    body: List[Token]


_DEFAULT_MACROS: Dict[str, str] = {
    "__STDC__": "1",
    "__STDC_VERSION__": "201112L",
    "__GNUC__": "18",
    "__clang__": "1",
    "__ANDROID__": "1",
    "__LP64__": "1",
}


class _PpExprParser:
    """Evaluates C preprocessor #if / #elif constant expressions."""

    def __init__(self, tokens: List[Token], macros: Dict[str, _Macro]) -> None:
        self.tokens = tokens
        self.pos = 0
        self.macros = macros

    def _peek(self) -> Token:
        if self.pos < len(self.tokens):
            return self.tokens[self.pos]
        return Token("EOF", "", 0, 0)

    def _next(self) -> Token:
        tok = self._peek()
        self.pos += 1
        return tok

    def parse(self) -> int:
        if self._peek().kind == "EOF":
            return 0
        return self._ternary()

    def _ternary(self) -> int:
        cond = self._log_or()
        if self._peek().text == "?":
            self._next()
            tval = self._ternary()
            if self._peek().text == ":":
                self._next()
            fval = self._ternary()
            return tval if cond != 0 else fval
        return cond

    def _log_or(self) -> int:
        val = self._log_and()
        while self._peek().text == "||":
            self._next()
            rhs = self._log_and()
            val = 1 if (val != 0 or rhs != 0) else 0
        return val

    def _log_and(self) -> int:
        val = self._bit_or()
        while self._peek().text == "&&":
            self._next()
            rhs = self._bit_or()
            val = 1 if (val != 0 and rhs != 0) else 0
        return val

    def _bit_or(self) -> int:
        val = self._bit_xor()
        while self._peek().text == "|":
            self._next()
            val |= self._bit_xor()
        return val

    def _bit_xor(self) -> int:
        val = self._bit_and()
        while self._peek().text == "^":
            self._next()
            val ^= self._bit_and()
        return val

    def _bit_and(self) -> int:
        val = self._equality()
        while self._peek().text == "&":
            self._next()
            val &= self._equality()
        return val

    def _equality(self) -> int:
        val = self._relational()
        while self._peek().text in ("==", "!="):
            op = self._next().text
            rhs = self._relational()
            val = int(val == rhs) if op == "==" else int(val != rhs)
        return val

    def _relational(self) -> int:
        val = self._shift()
        while self._peek().text in ("<", "<=", ">", ">="):
            op = self._next().text
            rhs = self._shift()
            if op == "<":
                val = int(val < rhs)
            elif op == "<=":
                val = int(val <= rhs)
            elif op == ">":
                val = int(val > rhs)
            else:
                val = int(val >= rhs)
        return val

    def _shift(self) -> int:
        val = self._additive()
        while self._peek().text in ("<<", ">>"):
            op = self._next().text
            rhs = self._additive()
            val = (val << rhs) if op == "<<" else (val >> rhs)
        return val

    def _additive(self) -> int:
        val = self._mul()
        while self._peek().text in ("+", "-"):
            op = self._next().text
            rhs = self._mul()
            val = (val + rhs) if op == "+" else (val - rhs)
        return val

    def _mul(self) -> int:
        val = self._unary()
        while self._peek().text in ("*", "/", "%"):
            op = self._next().text
            rhs = self._unary()
            if op == "*":
                val *= rhs
            elif op == "/":
                val = 0 if rhs == 0 else int(val / rhs)
            else:
                val = 0 if rhs == 0 else val % rhs
        return val

    def _unary(self) -> int:
        tok = self._peek()
        if tok.text == "!":
            self._next()
            return 0 if self._unary() != 0 else 1
        if tok.text == "-":
            self._next()
            return -self._unary()
        if tok.text == "+":
            self._next()
            return +self._unary()
        if tok.text == "~":
            self._next()
            return ~self._unary()
        return self._primary()

    def _primary(self) -> int:
        tok = self._next()
        if tok.text == "(":
            val = self._ternary()
            if self._peek().text == ")":
                self._next()
            return val
        if tok.kind == "INT":
            return _parse_c_int(tok.text)
        if tok.kind == "IDENT":
            if tok.text == "defined":
                if self._peek().text == "(":
                    self._next()
                    name = self._next().text
                    if self._peek().text == ")":
                        self._next()
                    return 1 if name in self.macros else 0
                name = self._next().text
                return 1 if name in self.macros else 0
            # Undefined identifier evaluates to 0 per C11 §6.10.1p4
            return 0
        return 0


def _parse_c_int(raw: str) -> int:
    s = raw.rstrip("uUlL")
    if not s:
        return 0
    if s.startswith(("0x", "0X")):
        return int(s, 16)
    if s.startswith(("0b", "0B")):
        return int(s, 2)
    if s.startswith("0") and len(s) > 1 and all(c in "01234567" for c in s):
        return int(s, 8)
    return int(s, 10)


def _strip_comments_and_splice(source: str) -> List[Tuple[int, str]]:
    """Strip C comments and splice backslash-continued lines while preserving line numbers."""
    # First splice backslash-newline while tracking original line numbers
    raw_lines = source.replace("\r\n", "\n").replace("\r", "\n").split("\n")
    lines: List[Tuple[int, str]] = []
    idx = 0
    in_block = False

    def clean_line(text: str) -> str:
        nonlocal in_block
        out: List[str] = []
        i = 0
        n = len(text)
        while i < n:
            if in_block:
                end = text.find("*/", i)
                if end == -1:
                    return "".join(out)
                in_block = False
                out.append(" ")
                i = end + 2
                continue
            ch = text[i]
            if ch in ('"', "'"):
                quote = ch
                out.append(ch)
                i += 1
                while i < n:
                    c = text[i]
                    out.append(c)
                    i += 1
                    if c == "\\" and i < n:
                        out.append(text[i])
                        i += 1
                        continue
                    if c == quote:
                        break
                continue
            if ch == "/" and i + 1 < n and text[i + 1] == "/":
                break
            if ch == "/" and i + 1 < n and text[i + 1] == "*":
                in_block = True
                i += 2
                continue
            out.append(ch)
            i += 1
        return "".join(out)

    while idx < len(raw_lines):
        start_line = idx + 1
        buf = raw_lines[idx]
        idx += 1
        while buf.endswith("\\") and idx < len(raw_lines):
            buf = buf[:-1] + raw_lines[idx]
            idx += 1
        cleaned = clean_line(buf)
        lines.append((start_line, cleaned))
    return lines


def _expand_macros(tokens: List[Token], macros: Dict[str, _Macro], depth: int = 0) -> List[Token]:
    if depth > 32:
        raise CParseError("macro expansion recursion limit exceeded")
    out: List[Token] = []
    i = 0
    n = len(tokens)
    while i < n:
        tok = tokens[i]
        if tok.kind == "IDENT" and tok.text in macros:
            m = macros[tok.text]
            if m.params is None:
                expanded = _expand_macros(
                    [Token(t.kind, t.text, tok.line, tok.col) for t in m.body],
                    {k: v for k, v in macros.items() if k != m.name},
                    depth + 1,
                )
                out.extend(expanded)
                i += 1
                continue
            # Function-like macro
            if i + 1 < n and tokens[i + 1].text == "(":
                j = i + 2
                args: List[List[Token]] = []
                cur: List[Token] = []
                paren = 1
                while j < n and paren > 0:
                    t = tokens[j]
                    if t.text == "(":
                        paren += 1
                        cur.append(t)
                    elif t.text == ")":
                        paren -= 1
                        if paren == 0:
                            if cur or args:
                                args.append(cur)
                        else:
                            cur.append(t)
                    elif t.text == "," and paren == 1:
                        args.append(cur)
                        cur = []
                    else:
                        cur.append(t)
                    j += 1
                if paren == 0:
                    mapping = {
                        pname: (args[k] if k < len(args) else [])
                        for k, pname in enumerate(m.params)
                    }
                    substituted: List[Token] = []
                    for bt in m.body:
                        if bt.kind == "IDENT" and bt.text in mapping:
                            substituted.extend(mapping[bt.text])
                        else:
                            substituted.append(Token(bt.kind, bt.text, tok.line, tok.col))
                    expanded = _expand_macros(
                        substituted,
                        {k: v for k, v in macros.items() if k != m.name},
                        depth + 1,
                    )
                    out.extend(expanded)
                    i = j
                    continue
        out.append(tok)
        i += 1
    return out


def _expand_pp_expr_tokens(tokens: List[Token], macros: Dict[str, _Macro]) -> List[Token]:
    """Expand macros in a #if expression while preserving `defined X` and `defined(X)`."""
    out: List[Token] = []
    i = 0
    n = len(tokens)
    while i < n:
        tok = tokens[i]
        if tok.kind == "IDENT" and tok.text == "defined":
            out.append(tok)
            i += 1
            if i < n and tokens[i].text == "(":
                out.append(tokens[i])
                i += 1
                if i < n:
                    out.append(tokens[i])
                    i += 1
                if i < n and tokens[i].text == ")":
                    out.append(tokens[i])
                    i += 1
            elif i < n:
                out.append(tokens[i])
                i += 1
            continue
        if tok.kind == "IDENT" and tok.text in macros:
            expanded = _expand_macros([tok], macros)
            out.extend(expanded)
            i += 1
            continue
        out.append(tok)
        i += 1
    return out


def _preprocess(
    source: str,
    extra_defines: Optional[Dict[str, str]] = None,
) -> Tuple[List[Token], List[str], Dict[str, str]]:
    macros: Dict[str, _Macro] = {}
    defs = dict(_DEFAULT_MACROS)
    if extra_defines:
        defs.update(extra_defines)
    for k, v in defs.items():
        toks = [t for t in _tokenize(v) if t.kind != "EOF"]
        macros[k] = _Macro(k, None, toks)

    includes: List[str] = []
    # Stack entries: (parent_active, branch_active, branch_taken)
    cond_stack: List[Tuple[bool, bool, bool]] = []

    def is_active() -> bool:
        return all(b for _, b, _ in cond_stack)

    out_tokens: List[Token] = []
    for line_no, text in _strip_comments_and_splice(source):
        stripped = text.lstrip()
        if stripped.startswith("#"):
            rest = stripped[1:].lstrip()
            if not rest:
                continue
            parts = rest.split(None, 1)
            directive = parts[0]
            arg = parts[1].strip() if len(parts) > 1 else ""

            if directive == "ifdef":
                parent = is_active()
                name = arg.split()[0] if arg else ""
                taken = parent and (name in macros)
                cond_stack.append((parent, taken, taken))
            elif directive == "ifndef":
                parent = is_active()
                name = arg.split()[0] if arg else ""
                taken = parent and (name not in macros)
                cond_stack.append((parent, taken, taken))
            elif directive == "if":
                parent = is_active()
                taken = False
                if parent:
                    expr_toks = _tokenize(arg, line_no)
                    expr_toks = _expand_pp_expr_tokens(expr_toks, macros)
                    taken = _PpExprParser(expr_toks, macros).parse() != 0
                cond_stack.append((parent, taken, taken))
            elif directive == "elif":
                if not cond_stack:
                    raise CParseError("#elif without matching #if", line_no)
                parent, _, already_taken = cond_stack.pop()
                taken = False
                if parent and not already_taken:
                    expr_toks = _tokenize(arg, line_no)
                    expr_toks = _expand_pp_expr_tokens(expr_toks, macros)
                    taken = _PpExprParser(expr_toks, macros).parse() != 0
                cond_stack.append((parent, taken, already_taken or taken))
            elif directive == "else":
                if not cond_stack:
                    raise CParseError("#else without matching #if", line_no)
                parent, _, already_taken = cond_stack.pop()
                taken = parent and not already_taken
                cond_stack.append((parent, taken, True))
            elif directive == "endif":
                if not cond_stack:
                    raise CParseError("#endif without matching #if", line_no)
                cond_stack.pop()
            elif not is_active():
                continue
            elif directive == "include":
                includes.append(arg)
            elif directive == "define":
                # Parse name[(params)] body carefully (no space before '(' means function-like)
                j = 0
                while j < len(arg) and (arg[j].isalnum() or arg[j] == "_"):
                    j += 1
                mname = arg[:j]
                if not mname:
                    raise CParseError("invalid #define", line_no)
                mparams: Optional[List[str]] = None
                body_str = ""
                if j < len(arg) and arg[j] == "(":
                    close = arg.find(")", j + 1)
                    if close == -1:
                        raise CParseError(f"unterminated macro parameter list for {mname}", line_no)
                    raw_params = arg[j + 1 : close].strip()
                    mparams = [p.strip() for p in raw_params.split(",") if p.strip()] if raw_params else []
                    body_str = arg[close + 1 :].strip()
                else:
                    body_str = arg[j:].strip()
                body_toks = [t for t in _tokenize(body_str, line_no) if t.kind != "EOF"]
                macros[mname] = _Macro(mname, mparams, body_toks)
            elif directive == "undef":
                name = arg.split()[0] if arg else ""
                macros.pop(name, None)
            elif directive in ("pragma", "line"):
                pass
            elif directive == "error":
                raise CParseError(f"#error {arg}", line_no)
            continue

        if not is_active():
            continue

        line_toks = [t for t in _tokenize(text, line_no) if t.kind != "EOF"]
        if line_toks:
            out_tokens.extend(line_toks)

    if cond_stack:
        raise CParseError("unterminated conditional directive (#if/#ifdef/#ifndef)")

    expanded = _expand_macros(out_tokens, macros)
    expanded.append(Token("EOF", "", 0, 0))

    raw_macro_map = {
        k: " ".join(t.text for t in m.body)
        for k, m in macros.items()
        if m.params is None and k not in _DEFAULT_MACROS
    }
    return expanded, includes, raw_macro_map


# ---------------------------------------------------------------------------
# Recursive-Descent C11 Declaration Parser
# ---------------------------------------------------------------------------

class _CParser:
    def __init__(self, tokens: List[Token], unit: CTranslationUnit) -> None:
        self.tokens = tokens
        self.pos = 0
        self.unit = unit
        self.typedef_names: Set[str] = set(_CANONICAL_STD_TYPEDEFS)

    def _peek(self, offset: int = 0) -> Token:
        idx = self.pos + offset
        if 0 <= idx < len(self.tokens):
            return self.tokens[idx]
        return Token("EOF", "", 0, 0)

    def _next(self) -> Token:
        tok = self._peek()
        if self.pos < len(self.tokens):
            self.pos += 1
        return tok

    def _expect(self, text: str) -> Token:
        tok = self._peek()
        if tok.text != text:
            raise CParseError(f"expected '{text}', got '{tok.text or tok.kind}'", tok.line, tok.col)
        return self._next()

    def _skip_parens(self) -> str:
        self._expect("(")
        depth = 1
        parts: List[str] = []
        while self._peek().kind != "EOF" and depth > 0:
            t = self._next()
            if t.text == "(":
                depth += 1
                parts.append("(")
            elif t.text == ")":
                depth -= 1
                if depth > 0:
                    parts.append(")")
            else:
                parts.append(t.text)
        if depth != 0:
            raise CParseError("unterminated '('", self._peek().line, self._peek().col)
        return " ".join(parts)

    def _skip_attributes(self) -> Tuple[List[str], Optional[str], bool]:
        """Parse GCC/Clang __attribute__((...)), __declspec(...), _Alignas(...)."""
        attrs: List[str] = []
        visibility: Optional[str] = None
        packed = False
        while True:
            t = self._peek()
            if t.kind == "IDENT" and t.text in ("__attribute__", "__attribute"):
                self._next()
                if self._peek().text == "(":
                    body = self._skip_parens()
                    attrs.append(body)
                    if "packed" in body:
                        packed = True
                    if "visibility" in body:
                        if "default" in body:
                            visibility = "default"
                        elif "hidden" in body:
                            visibility = "hidden"
                continue
            if t.kind == "IDENT" and t.text in ("__declspec", "_Alignas", "alignas"):
                self._next()
                if self._peek().text == "(":
                    attrs.append(f"{t.text}({self._skip_parens()})")
                continue
            break
        return attrs, visibility, packed

    def parse_all(self) -> None:
        while self._peek().kind != "EOF":
            # Handle `extern "C" { ... }` linkage specification if encountered
            if (
                self._peek().text == "extern"
                and self._peek(1).kind == "STR"
                and self._peek(1).text == '"C"'
            ):
                self._next()
                self._next()
                if self._peek().text == "{":
                    self._next()
                    while self._peek().kind != "EOF" and self._peek().text != "}":
                        self._parse_top_decl()
                    if self._peek().text == "}":
                        self._next()
                    continue
            if self._peek().text == ";":
                self._next()
                continue
            self._parse_top_decl()

    def _parse_top_decl(self) -> None:
        tok = self._peek()
        if tok.kind == "IDENT" and tok.text in _STATIC_ASSERT_KEYWORDS:
            self._parse_static_assert()
            return

        line = tok.line
        specs = self._parse_decl_specs()
        if self._peek().text == ";":
            self._next()
            return

        # Parse one or more declarators separated by ','
        while True:
            attrs_mid, vis_mid, _ = self._skip_attributes()
            decl_name, full_type, func_params, is_variadic, is_func = self._parse_declarator(specs["base_type"])
            attrs_post, vis_post, _ = self._skip_attributes()
            all_attrs = tuple(specs["attrs"] + attrs_mid + attrs_post)
            visibility = vis_post or vis_mid or specs["visibility"]

            # Skip optional initializer (= ...) on static const refs like ABI ref pointer
            if self._peek().text == "=":
                self._next()
                self._skip_initializer()

            if decl_name is not None:
                if specs["is_typedef"]:
                    self.typedef_names.add(decl_name)
                    self.unit.typedefs[decl_name] = TypedefDecl(decl_name, full_type, line)
                elif is_func:
                    self.unit.functions[decl_name] = FunctionDecl(
                        name=decl_name,
                        return_type=full_type,
                        params=tuple(func_params or ()),
                        is_variadic=is_variadic,
                        is_static=specs["is_static"],
                        is_inline=specs["is_inline"],
                        is_extern=specs["is_extern"],
                        visibility=visibility,
                        attributes=all_attrs,
                        line=line,
                    )
                else:
                    self.unit.variables[decl_name] = VarDecl(
                        name=decl_name,
                        var_type=full_type,
                        is_extern=specs["is_extern"],
                        is_static=specs["is_static"],
                        line=line,
                    )

            if self._peek().text == ",":
                self._next()
                continue
            break

        # Allow inline function body skip only if header contains static inline helper
        if self._peek().text == "{":
            self._skip_braces()
            return
        self._expect(";")

    def _skip_initializer(self) -> None:
        depth = 0
        while self._peek().kind != "EOF":
            t = self._peek()
            if t.text in ("(", "{", "["):
                depth += 1
                self._next()
            elif t.text in (")", "}", "]"):
                if depth == 0:
                    return
                depth -= 1
                self._next()
            elif depth == 0 and t.text in (",", ";"):
                return
            else:
                self._next()

    def _skip_braces(self) -> None:
        self._expect("{")
        depth = 1
        while self._peek().kind != "EOF" and depth > 0:
            t = self._next()
            if t.text == "{":
                depth += 1
            elif t.text == "}":
                depth -= 1

    def _parse_static_assert(self) -> None:
        tok = self._next()
        self._expect("(")
        expr_parts: List[str] = []
        depth = 0
        while self._peek().kind != "EOF":
            t = self._peek()
            if t.text == "(":
                depth += 1
                expr_parts.append(self._next().text)
            elif t.text == ")":
                if depth == 0:
                    break
                depth -= 1
                expr_parts.append(self._next().text)
            elif depth == 0 and t.text == ",":
                break
            else:
                expr_parts.append(self._next().text)
        msg = ""
        if self._peek().text == ",":
            self._next()
            if self._peek().kind == "STR":
                msg = self._next().text.strip('"')
        self._expect(")")
        self._expect(";")
        self.unit.static_asserts.append(StaticAssertDecl(" ".join(expr_parts), msg, tok.line))

    def _parse_decl_specs(self) -> dict:
        is_typedef = False
        is_extern = False
        is_static = False
        is_inline = False
        is_const = False
        is_volatile = False
        attrs: List[str] = []
        visibility: Optional[str] = None
        packed = False

        type_words: List[str] = []
        explicit_type: Optional[CType] = None

        while True:
            a, v, p = self._skip_attributes()
            if a or v or p:
                attrs.extend(a)
                if v:
                    visibility = v
                packed = packed or p
                continue

            tok = self._peek()
            if tok.kind != "IDENT":
                break

            w = tok.text
            if w in _STORAGE_KEYWORDS:
                self._next()
                if w == "typedef":
                    is_typedef = True
                elif w == "extern":
                    is_extern = True
                elif w == "static":
                    is_static = True
                elif w in ("inline", "__inline", "__inline__"):
                    is_inline = True
                continue
            if w in _QUAL_KEYWORDS:
                self._next()
                if w == "const":
                    is_const = True
                elif w == "volatile":
                    is_volatile = True
                continue
            if w in ("struct", "union") and explicit_type is None and not type_words:
                explicit_type = self._parse_record_spec(w, packed)
                continue
            if w == "enum" and explicit_type is None and not type_words:
                explicit_type = self._parse_enum_spec()
                continue
            if w in _TYPE_KEYWORDS and explicit_type is None:
                self._next()
                type_words.append(w)
                continue
            if w in self.typedef_names and explicit_type is None and not type_words:
                self._next()
                explicit_type = NamedType("typedef", w, is_const=is_const, is_volatile=is_volatile)
                continue
            # Also support forward-referenced unknown typedef-like name when followed by declarator
            # e.g. in standalone fragments, ONLY if next token looks like start of declarator
            break

        if explicit_type is not None:
            base = _merge_cv(explicit_type, is_const, is_volatile)
        elif type_words:
            canon = _canonicalize_builtin(type_words)
            base = BuiltinType(canon, is_const=is_const, is_volatile=is_volatile)
        else:
            tok = self._peek()
            raise CParseError(f"expected type specifier, got '{tok.text or tok.kind}'", tok.line, tok.col)

        return {
            "base_type": base,
            "is_typedef": is_typedef,
            "is_extern": is_extern,
            "is_static": is_static,
            "is_inline": is_inline,
            "attrs": attrs,
            "visibility": visibility,
            "packed": packed,
        }

    def _parse_record_spec(self, kind: str, outer_packed: bool) -> NamedType:
        kw = self._next()
        pre_attrs, _, pre_packed = self._skip_attributes()
        name = ""
        if self._peek().kind == "IDENT":
            name = self._next().text
        attrs, _, packed = self._skip_attributes()
        is_packed = outer_packed or pre_packed or packed
        if self._peek().text == "{":
            self._next()
            fields: List[CField] = []
            while self._peek().kind != "EOF" and self._peek().text != "}":
                if self._peek().text == ";":
                    self._next()
                    continue
                fspecs = self._parse_decl_specs()
                while True:
                    fname, ftype, _, _, _ = self._parse_declarator(fspecs["base_type"])
                    bit_width: Optional[int] = None
                    if self._peek().text == ":":
                        self._next()
                        bw_tok = self._next()
                        bit_width = _parse_c_int(bw_tok.text)
                    self._skip_attributes()
                    if fname is not None:
                        fields.append(CField(fname, ftype, bit_width))
                    if self._peek().text == ",":
                        self._next()
                        continue
                    break
                self._expect(";")
            self._expect("}")
            _, _, post_packed = self._skip_attributes()
            is_packed = is_packed or post_packed
            rname = name or f"<anon_{kw.text}_{kw.line}>"
            self.unit.records[(kind, rname)] = RecordDecl(
                kind=kind,
                name=rname,
                fields=tuple(fields),
                is_forward=False,
                is_packed=is_packed,
                line=kw.line,
            )
            return NamedType(kind, rname)
        if not name:
            raise CParseError(f"anonymous {kind} without body", kw.line, kw.col)
        key = (kind, name)
        if key not in self.unit.records:
            self.unit.records[key] = RecordDecl(
                kind=kind, name=name, fields=(), is_forward=True, is_packed=is_packed, line=kw.line
            )
        return NamedType(kind, name)

    def _parse_enum_spec(self) -> NamedType:
        kw = self._next()
        name: Optional[str] = None
        if self._peek().kind == "IDENT":
            name = self._next().text
        if self._peek().text == "{":
            self._next()
            members: List[Tuple[str, Optional[int]]] = []
            while self._peek().kind != "EOF" and self._peek().text != "}":
                mname = self._next()
                if mname.kind != "IDENT":
                    raise CParseError(f"expected enumerator name, got '{mname.text}'", mname.line, mname.col)
                val: Optional[int] = None
                if self._peek().text == "=":
                    self._next()
                    sign = 1
                    if self._peek().text == "-":
                        sign = -1
                        self._next()
                    elif self._peek().text == "+":
                        self._next()
                    vtok = self._next()
                    if vtok.kind == "INT":
                        val = sign * _parse_c_int(vtok.text)
                members.append((mname.text, val))
                if self._peek().text == ",":
                    self._next()
            self._expect("}")
            self.unit.enums.append(EnumDecl(name=name, members=tuple(members), line=kw.line))
            return NamedType("enum", name or f"<anon_enum_{kw.line}>")
        if not name:
            raise CParseError("anonymous enum without body", kw.line, kw.col)
        return NamedType("enum", name)

    def _parse_declarator(
        self,
        base_type: CType,
        allow_abstract: bool = False,
    ) -> Tuple[Optional[str], CType, Optional[List[CParam]], bool, bool]:
        """Parse C declarator (pointers, parens, arrays, function params).

        Returns (name, type_or_return_type, func_params, is_variadic, is_top_level_func).
        """
        # Leading pointers
        cur_type = base_type
        while self._peek().text == "*":
            self._next()
            p_const = False
            p_vol = False
            p_restrict = False
            while self._peek().kind == "IDENT" and self._peek().text in _QUAL_KEYWORDS:
                q = self._next().text
                if q == "const":
                    p_const = True
                elif q == "volatile":
                    p_vol = True
                elif q in ("restrict", "__restrict", "__restrict__"):
                    p_restrict = True
            cur_type = PointerType(cur_type, is_const=p_const, is_volatile=p_vol, is_restrict=p_restrict)

        # Direct declarator: name | ( declarator ) | empty (abstract)
        name: Optional[str] = None
        is_fn_ptr_parens = False
        inner_ptr_depth = 0
        inner_ptr_const = False

        if self._peek().text == "(":
            # Distinguish `(*fn)(params)` from `(params)` (function declarator for abstract)
            if self._peek(1).text == "*" or (
                self._peek(1).kind == "IDENT"
                and self._peek(1).text not in self.typedef_names
                and self._peek(1).text not in _TYPE_KEYWORDS
                and self._peek(1).text not in _QUAL_KEYWORDS
            ):
                self._next()  # '('
                while self._peek().text == "*":
                    self._next()
                    inner_ptr_depth += 1
                    while self._peek().kind == "IDENT" and self._peek().text in _QUAL_KEYWORDS:
                        if self._next().text == "const":
                            inner_ptr_const = True
                if self._peek().kind == "IDENT":
                    name = self._next().text
                self._expect(")")
                is_fn_ptr_parens = True
        elif self._peek().kind == "IDENT":
            name = self._next().text
        elif not allow_abstract:
            return None, cur_type, None, False, False

        # Trailing array dimensions
        array_dims: List[Optional[int]] = []
        while self._peek().text == "[":
            self._next()
            if self._peek().text == "]":
                array_dims.append(None)
                self._next()
            else:
                # Parse constant integer length
                size_tok = self._next()
                length: Optional[int] = _parse_c_int(size_tok.text) if size_tok.kind == "INT" else None
                while self._peek().text != "]" and self._peek().kind != "EOF":
                    self._next()
                self._expect("]")
                array_dims.append(length)

        for dim in reversed(array_dims):
            cur_type = ArrayType(cur_type, dim)

        # Trailing function parameter list
        if self._peek().text == "(":
            params, is_variadic = self._parse_param_list()
            if is_fn_ptr_parens and inner_ptr_depth >= 1:
                fn_type: CType = FunctionPointerType(
                    return_type=cur_type,
                    params=tuple(params),
                    is_variadic=is_variadic,
                    is_const=inner_ptr_const,
                )
                for _ in range(inner_ptr_depth - 1):
                    fn_type = PointerType(fn_type)
                return name, fn_type, None, False, False
            return name, cur_type, params, is_variadic, True

        if is_fn_ptr_parens and inner_ptr_depth > 0:
            for i in range(inner_ptr_depth):
                cur_type = PointerType(cur_type, is_const=(inner_ptr_const and i == inner_ptr_depth - 1))

        return name, cur_type, None, False, False

    def _parse_param_list(self) -> Tuple[List[CParam], bool]:
        self._expect("(")
        params: List[CParam] = []
        is_variadic = False

        if self._peek().text == ")":
            self._next()
            return params, False

        # Special C rule: `(void)` means zero parameters
        if self._peek().text == "void" and self._peek(1).text == ")":
            self._next()
            self._next()
            return params, False

        while self._peek().kind != "EOF":
            if self._peek().text == "...":
                is_variadic = True
                self._next()
                break
            pspecs = self._parse_decl_specs()
            pname, ptype, _, _, _ = self._parse_declarator(pspecs["base_type"], allow_abstract=True)
            self._skip_attributes()
            params.append(CParam(pname, ptype))
            if self._peek().text == ",":
                self._next()
                continue
            break

        self._expect(")")
        return params, is_variadic


def _canonicalize_builtin(words: Sequence[str]) -> str:
    ws = list(words)
    if ws in (["void"],):
        return "void"
    if ws in (["bool"], ["_Bool"]):
        return "bool"
    if ws == ["float"]:
        return "float"
    if ws == ["double"]:
        return "double"
    if ws == ["long", "double"]:
        return "long double"
    if "char" in ws:
        if "unsigned" in ws:
            return "unsigned char"
        if "signed" in ws:
            return "signed char"
        return "char"
    long_count = ws.count("long")
    is_unsigned = "unsigned" in ws
    is_short = "short" in ws
    prefix = "unsigned " if is_unsigned else ""
    if is_short:
        return f"{prefix}short"
    if long_count >= 2:
        return f"{prefix}long long"
    if long_count == 1:
        return f"{prefix}long"
    if is_unsigned:
        return "unsigned int"
    return "int"


def parse_c_header(source: str, extra_defines: Optional[Dict[str, str]] = None) -> CTranslationUnit:
    """Parse a C11 header source string into a structured CTranslationUnit AST."""
    tokens, includes, macros = _preprocess(source, extra_defines=extra_defines)
    unit = CTranslationUnit(includes=includes, macros=macros)
    parser = _CParser(tokens, unit)
    parser.parse_all()
    return unit
