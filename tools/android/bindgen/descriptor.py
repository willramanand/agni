"""Versioned JSON binding descriptor parser and JVM descriptor validator."""

from __future__ import annotations

import json
import re
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Tuple


class DescriptorError(Exception):
    """Raised when a binding descriptor fails schema or structural validation."""


ALLOWED_ADAPTERS = frozenset({
    "direct_scalar",
    "scalar_checked",
    "utf8_strict",
    "utf8_ime",
    "byte_array_region",
    "direct_buffer_sync",
    "session_open",
    "session_close",
    "session_call",
    "async_submit",
    "async_cancel",
    "custom",
})

ALLOWED_PARAM_ROLES = frozenset({
    "scalar",
    "session_token",
    "utf8_strict",
    "utf8_ime",
    "byte_array",
    "direct_buffer",
    "disjoint_mut_ptr",
    "sync_callback",
    "out_status",
    "out_value",
    "length",
    "flag",
})

# Only tightly controlled leaf JVM object types cross the JNI boundary.
ALLOWED_JVM_OBJECT_TYPES = frozenset({
    "java/lang/String",
    "java/nio/ByteBuffer",
})

ALLOWED_JVM_ARRAY_TYPES = frozenset({
    "[B",  # byte[]
})

_IDENT_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
_PKG_SEG_RE = re.compile(r"^[a-z][a-z0-9_]*$")
_APP_ID_RE = re.compile(r"^[a-z][a-z0-9_]*(\.[a-z][a-z0-9_]*)+$")
_LIB_RE = re.compile(r"^[a-zA-Z_][a-zA-Z0-9_]*$")
_JVM_CLASS_RE = re.compile(r"^[a-z][a-z0-9_]*(\.[a-z][a-z0-9_]*)*\.[A-Z][A-Za-z0-9_]*$")


@dataclass(frozen=True)
class JvmType:
    descriptor: str  # e.g. "J", "Ljava/lang/String;", "[B", "V"
    is_array: bool = False
    is_object: bool = False

    @property
    def is_primitive(self) -> bool:
        return not self.is_array and not self.is_object

    @property
    def object_binary_name(self) -> Optional[str]:
        if self.is_object and self.descriptor.startswith("L") and self.descriptor.endswith(";"):
            return self.descriptor[1:-1]
        return None


@dataclass(frozen=True)
class ParsedJvmDescriptor:
    raw: str
    params: Tuple[JvmType, ...]
    return_type: JvmType


@dataclass(frozen=True)
class ParameterSpec:
    name: str
    role: str
    disjoint_group: Optional[str] = None
    lifetime: Optional[str] = None
    max_bytes: int = 16 * 1024 * 1024
    alignment: int = 0
    endian: str = "any"


@dataclass(frozen=True)
class MethodSpec:
    name: str
    descriptor: str
    parsed_descriptor: ParsedJvmDescriptor
    c_export: str
    adapter: str
    is_static: bool = False
    session_kind: int = 1
    result_type: Optional[str] = None
    parameters: Tuple[ParameterSpec, ...] = ()
    allow_ime_wtf8: bool = False
    doc: str = ""
    c_adapter_fn: Optional[str] = None


@dataclass(frozen=True)
class BindingDescriptor:
    schema: int
    library: str
    class_dot_name: str
    namespace: str
    application_id: str
    emit_on_unload: bool
    methods: Tuple[MethodSpec, ...]
    expected_abi_symbol: Optional[str] = None
    min_android_api: int = 28
    kotlin_package: str = field(init=False)
    kotlin_simple_name: str = field(init=False)
    jvm_binary_name: str = field(init=False)

    def __post_init__(self) -> None:
        parts = self.class_dot_name.split(".")
        object.__setattr__(self, "kotlin_package", ".".join(parts[:-1]))
        object.__setattr__(self, "kotlin_simple_name", parts[-1])
        object.__setattr__(self, "jvm_binary_name", "/".join(parts))


def parse_jvm_descriptor(desc: str) -> ParsedJvmDescriptor:
    """Parse a strict JVM method descriptor (rejecting generics and object graphs)."""
    if not isinstance(desc, str) or not desc.startswith("("):
        raise DescriptorError(f"invalid JVM descriptor '{desc}': must start with '('")
    if "<" in desc or ">" in desc:
        raise DescriptorError(f"unsupported generic syntax in JVM descriptor '{desc}'")

    close = desc.find(")")
    if close == -1:
        raise DescriptorError(f"invalid JVM descriptor '{desc}': missing ')'")

    params_raw = desc[1:close]
    ret_raw = desc[close + 1 :]
    if not ret_raw:
        raise DescriptorError(f"invalid JVM descriptor '{desc}': missing return type")

    def read_one(s: str, pos: int, allow_void: bool) -> Tuple[JvmType, int]:
        if pos >= len(s):
            raise DescriptorError(f"truncated JVM descriptor '{desc}'")
        ch = s[pos]
        if ch == "V":
            if not allow_void:
                raise DescriptorError(f"void ('V') not allowed as parameter in '{desc}'")
            return JvmType("V"), pos + 1
        if ch in "ZBSCIJFD":
            return JvmType(ch), pos + 1
        if ch == "[":
            # Only allow single-dimensional byte array [B
            if pos + 1 < len(s) and s[pos + 1] == "[":
                raise DescriptorError(
                    f"multi-dimensional array rejected in JVM descriptor '{desc}'"
                )
            elem, next_pos = read_one(s, pos + 1, allow_void=False)
            arr_desc = "[" + elem.descriptor
            if arr_desc not in ALLOWED_JVM_ARRAY_TYPES:
                raise DescriptorError(
                    f"unsupported array type '{arr_desc}' in '{desc}' "
                    f"(allowed: {sorted(ALLOWED_JVM_ARRAY_TYPES)})"
                )
            return JvmType(arr_desc, is_array=True), next_pos
        if ch == "L":
            semi = s.find(";", pos + 1)
            if semi == -1:
                raise DescriptorError(f"unterminated object descriptor in '{desc}'")
            cls = s[pos + 1 : semi]
            if not cls or "." in cls or " " in cls:
                raise DescriptorError(f"invalid JVM binary class name '{cls}' in '{desc}'")
            if cls not in ALLOWED_JVM_OBJECT_TYPES:
                raise DescriptorError(
                    f"unsupported object graph type 'L{cls};' in '{desc}' "
                    f"(allowed: {sorted(ALLOWED_JVM_OBJECT_TYPES)})"
                )
            return JvmType(f"L{cls};", is_object=True), semi + 1
        raise DescriptorError(f"invalid type code '{ch}' in JVM descriptor '{desc}'")

    params: List[JvmType] = []
    pos = 0
    while pos < len(params_raw):
        jt, pos = read_one(params_raw, pos, allow_void=False)
        params.append(jt)

    ret_type, ret_end = read_one(ret_raw, 0, allow_void=True)
    if ret_end != len(ret_raw):
        raise DescriptorError(f"trailing characters in JVM descriptor '{desc}'")

    return ParsedJvmDescriptor(raw=desc, params=tuple(params), return_type=ret_type)


def _require_str(obj: dict, key: str, ctx: str) -> str:
    val = obj.get(key)
    if not isinstance(val, str) or not val:
        raise DescriptorError(f"{ctx}: missing or empty string field '{key}'")
    return val


def load_descriptor(path: Path) -> BindingDescriptor:
    """Load and validate a versioned binding descriptor JSON file."""
    try:
        raw_text = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise DescriptorError(f"failed to read descriptor '{path}': {exc}") from exc

    try:
        data = json.loads(raw_text)
    except json.JSONDecodeError as exc:
        raise DescriptorError(f"invalid JSON in descriptor '{path}': {exc}") from exc

    if not isinstance(data, dict):
        raise DescriptorError("descriptor root must be a JSON object")

    schema = data.get("schema")
    if schema != 1:
        raise DescriptorError(f"unsupported descriptor schema '{schema}' (expected 1)")

    library = _require_str(data, "library", "descriptor")
    if not _LIB_RE.match(library):
        raise DescriptorError(f"invalid library name '{library}'")

    class_name = _require_str(data, "class", "descriptor")
    if not _JVM_CLASS_RE.match(class_name):
        raise DescriptorError(
            f"invalid Kotlin/JVM class name '{class_name}': "
            "must be lowercase dot-separated package + UpperCamelCase class"
        )

    namespace = _require_str(data, "namespace", "descriptor")
    if not _APP_ID_RE.match(namespace):
        raise DescriptorError(f"invalid namespace '{namespace}'")

    application_id = _require_str(data, "application_id", "descriptor")
    if not _APP_ID_RE.match(application_id):
        raise DescriptorError(f"invalid application_id '{application_id}'")

    # Distinct app ID vs namespace sanity check: class must belong under namespace.
    class_pkg = ".".join(class_name.split(".")[:-1])
    if class_pkg != namespace and not class_pkg.startswith(namespace + "."):
        raise DescriptorError(
            f"class package '{class_pkg}' must reside inside namespace '{namespace}'"
        )

    emit_on_unload = data.get("emit_on_unload", False)
    if not isinstance(emit_on_unload, bool):
        raise DescriptorError("descriptor.emit_on_unload must be a boolean")

    min_android_api = data.get("min_android_api", 28)
    if not isinstance(min_android_api, int) or isinstance(min_android_api, bool) or min_android_api < 21:
        raise DescriptorError("descriptor.min_android_api must be an integer >= 21")

    expected_abi_symbol = data.get("expected_abi_symbol")
    if expected_abi_symbol is not None and (
        not isinstance(expected_abi_symbol, str) or not _IDENT_RE.match(expected_abi_symbol)
    ):
        raise DescriptorError("descriptor.expected_abi_symbol must be a valid C identifier")

    raw_methods = data.get("methods")
    if not isinstance(raw_methods, list) or not raw_methods:
        raise DescriptorError("descriptor.methods must be a non-empty list")

    methods: List[MethodSpec] = []
    seen_signatures: Dict[Tuple[str, str], str] = {}
    seen_static_by_name: Dict[str, bool] = {}

    for idx, entry in enumerate(raw_methods):
        ctx = f"methods[{idx}]"
        if not isinstance(entry, dict):
            raise DescriptorError(f"{ctx} must be a JSON object")

        if "type_params" in entry or "generics" in entry:
            raise DescriptorError(f"{ctx}: generics are not supported across JNI bindings")

        name = _require_str(entry, "name", ctx)
        if not _IDENT_RE.match(name):
            raise DescriptorError(f"{ctx}: invalid method name '{name}'")

        desc = _require_str(entry, "descriptor", ctx)
        parsed = parse_jvm_descriptor(desc)

        c_export = _require_str(entry, "c_export", ctx)
        if not _IDENT_RE.match(c_export):
            raise DescriptorError(f"{ctx}: invalid C export symbol '{c_export}'")

        adapter = _require_str(entry, "adapter", ctx)
        if adapter not in ALLOWED_ADAPTERS:
            raise DescriptorError(
                f"{ctx}: unsupported adapter '{adapter}' (allowed: {sorted(ALLOWED_ADAPTERS)})"
            )

        # Spec §7.1: Kotlin internal object `external fun` without @JvmStatic is an
        # instance method `(JNIEnv*, jobject, ...)`. Default is strictly False.
        is_static = entry.get("is_static", False)
        if not isinstance(is_static, bool):
            raise DescriptorError(f"{ctx}.is_static must be a boolean")

        if name in seen_static_by_name and seen_static_by_name[name] != is_static:
            raise DescriptorError(
                f"{ctx}: method '{name}' mixes static and instance signatures"
            )
        seen_static_by_name[name] = is_static

        sig_key = (name, desc)
        if sig_key in seen_signatures:
            raise DescriptorError(f"{ctx}: duplicate method signature '{name}{desc}'")
        seen_signatures[sig_key] = c_export

        session_kind = entry.get("session_kind", 1)
        if not isinstance(session_kind, int) or isinstance(session_kind, bool) or not (1 <= session_kind <= 255):
            raise DescriptorError(f"{ctx}.session_kind must be an integer in 1..255")

        allow_ime_wtf8 = entry.get("allow_ime_wtf8", adapter == "utf8_ime")
        if not isinstance(allow_ime_wtf8, bool):
            raise DescriptorError(f"{ctx}.allow_ime_wtf8 must be a boolean")

        c_adapter_fn = entry.get("c_adapter_fn")
        if c_adapter_fn is not None and (not isinstance(c_adapter_fn, str) or not _IDENT_RE.match(c_adapter_fn)):
            raise DescriptorError(f"{ctx}.c_adapter_fn must be a valid C identifier")

        doc = entry.get("doc", "")
        if not isinstance(doc, str):
            raise DescriptorError(f"{ctx}.doc must be a string")

        raw_params = entry.get("parameters")
        params: List[ParameterSpec] = []
        if raw_params is not None:
            if not isinstance(raw_params, list):
                raise DescriptorError(f"{ctx}.parameters must be a list")
            if len(raw_params) != len(parsed.params):
                raise DescriptorError(
                    f"{ctx}: parameters length ({len(raw_params)}) does not match "
                    f"JVM descriptor arity ({len(parsed.params)})"
                )
            for pidx, pentry in enumerate(raw_params):
                pctx = f"{ctx}.parameters[{pidx}]"
                if not isinstance(pentry, dict):
                    raise DescriptorError(f"{pctx} must be a JSON object")
                pname = _require_str(pentry, "name", pctx)
                if not _IDENT_RE.match(pname):
                    raise DescriptorError(f"{pctx}: invalid parameter name '{pname}'")
                prole = pentry.get("role", "scalar")
                if prole not in ALLOWED_PARAM_ROLES:
                    raise DescriptorError(
                        f"{pctx}: unsupported role '{prole}' (allowed: {sorted(ALLOWED_PARAM_ROLES)})"
                    )
                disjoint = pentry.get("disjoint_group")
                lifetime = pentry.get("lifetime")
                max_bytes = pentry.get("max_bytes", 16 * 1024 * 1024)
                if not isinstance(max_bytes, int) or isinstance(max_bytes, bool) or max_bytes <= 0:
                    raise DescriptorError(f"{pctx}.max_bytes must be a positive integer")
                alignment = pentry.get("alignment", 0)
                if not isinstance(alignment, int) or isinstance(alignment, bool) or alignment < 0:
                    raise DescriptorError(f"{pctx}.alignment must be a non-negative integer")
                if alignment != 0 and (alignment & (alignment - 1)) != 0:
                    raise DescriptorError(f"{pctx}.alignment must be 0 or a power of two")
                endian = pentry.get("endian", "any")
                if endian not in ("any", "little", "big", "native"):
                    raise DescriptorError(f"{pctx}.endian must be one of any|little|big|native")
                params.append(
                    ParameterSpec(
                        name=pname,
                        role=prole,
                        disjoint_group=disjoint,
                        lifetime=lifetime,
                        max_bytes=max_bytes,
                        alignment=alignment,
                        endian=endian,
                    )
                )
        else:
            for pidx in range(len(parsed.params)):
                params.append(ParameterSpec(name=f"arg{pidx}", role="scalar"))

        methods.append(
            MethodSpec(
                name=name,
                descriptor=desc,
                parsed_descriptor=parsed,
                c_export=c_export,
                adapter=adapter,
                is_static=is_static,
                session_kind=session_kind,
                result_type=entry.get("result_type"),
                parameters=tuple(params),
                allow_ime_wtf8=allow_ime_wtf8,
                doc=doc,
                c_adapter_fn=c_adapter_fn,
            )
        )

    # Sort deterministically by (name, descriptor)
    methods_sorted = tuple(sorted(methods, key=lambda m: (m.name, m.descriptor)))

    return BindingDescriptor(
        schema=schema,
        library=library,
        class_dot_name=class_name,
        namespace=namespace,
        application_id=application_id,
        emit_on_unload=emit_on_unload,
        methods=methods_sorted,
        expected_abi_symbol=expected_abi_symbol,
        min_android_api=min_android_api,
    )
