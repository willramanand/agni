"""Signature verifier matching binding descriptors against parsed C11 ASTs."""

from __future__ import annotations

import json
import re
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, List, Optional, Tuple

from c_parser import (
    BuiltinType,
    CParam,
    CType,
    CTranslationUnit,
    FunctionDecl,
    FunctionPointerType,
    NamedType,
    PointerType,
    format_ctype,
)
from descriptor import BindingDescriptor, JvmType, MethodSpec


class VerificationError(Exception):
    """Raised on signature drift or unsafe/unsupported C export constructs."""

    def __init__(self, issues: List[str]) -> None:
        self.issues = issues
        super().__init__("\n".join(issues))


@dataclass(frozen=True)
class VerifiedMethod:
    spec: MethodSpec
    c_decl: FunctionDecl
    resolved_return: CType
    resolved_params: Tuple[Tuple[Optional[str], CType], ...]
    # For scalar_checked: True if C export takes trailing out_ptr and returns status code
    uses_out_status: bool = False
    # For string/byte_array adapters: maps JVM param index -> C param indices consumed
    c_param_mode: str = "direct"


@dataclass(frozen=True)
class VerificationReport:
    abi_symbol: Optional[str]
    verified_methods: Tuple[VerifiedMethod, ...]


_ABI_SYMBOL_RE = re.compile(r"^[A-Za-z0-9_]+_AGNI_ABI_[0-9A-Fa-f]{16}$")

# Canonical integer/float equivalence sets for LP64 Android NDK + portable C11.
_JVM_TO_C_SCALARS: Dict[str, Tuple[str, ...]] = {
    "Z": ("bool", "_Bool", "uint8_t", "jboolean"),
    "B": ("int8_t", "signed char", "char", "jbyte"),
    "S": ("int16_t", "short", "jshort"),
    "C": ("uint16_t", "unsigned short", "jchar"),
    "I": ("int32_t", "int", "jint"),
    "J": ("int64_t", "long long", "jlong"),
    "F": ("float", "jfloat"),
    "D": ("double", "jdouble"),
    "V": ("void",),
}

_STATUS_C_TYPES = ("int32_t", "int", "AgniJniStatus", "enum AgniJniStatus")
_SIZE_C_TYPES = ("size_t", "uint64_t", "int64_t", "uint32_t", "int32_t", "int", "jsize")
_BYTE_C_TYPES = ("uint8_t", "int8_t", "char", "unsigned char", "signed char", "jbyte")


def _is_const_data(t: CType) -> bool:
    return bool(getattr(t, "is_const", False))


def _canonical_name(t: CType) -> Optional[str]:
    if isinstance(t, BuiltinType):
        return t.name
    if isinstance(t, NamedType):
        return f"{t.kind} {t.name}" if t.kind in ("struct", "union", "enum") else t.name
    return None


def _is_status_type(t: CType) -> bool:
    if isinstance(t, BuiltinType) and t.name in _STATUS_C_TYPES:
        return True
    if isinstance(t, NamedType) and t.name in ("AgniJniStatus",):
        return True
    return False


def _is_size_type(t: CType) -> bool:
    return isinstance(t, BuiltinType) and t.name in _SIZE_C_TYPES


def _is_byte_ptr(t: CType, require_const: bool = False) -> bool:
    if not isinstance(t, PointerType):
        return False
    pt = t.pointee
    if require_const and not _is_const_data(pt):
        return False
    return isinstance(pt, BuiltinType) and pt.name in _BYTE_C_TYPES


def _is_scalar_match(jvm: JvmType, ctype: CType) -> bool:
    if not jvm.is_primitive:
        return False
    expected = _JVM_TO_C_SCALARS.get(jvm.descriptor)
    if not expected:
        return False
    if isinstance(ctype, BuiltinType):
        return ctype.name in expected
    return False


def _types_may_alias(a: PointerType, b: PointerType) -> bool:
    """Conservative C strict-aliasing compatibility check for mutable pointers."""
    pa, pb = a.pointee, b.pointee
    ca, cb = _canonical_name(pa), _canonical_name(pb)
    # void* or byte/char* can alias anything per C11 §6.5p7.
    if ca in ("void", "char", "unsigned char", "signed char", "uint8_t", "int8_t"):
        return True
    if cb in ("void", "char", "unsigned char", "signed char", "uint8_t", "int8_t"):
        return True
    return format_ctype(pa).replace("const ", "") == format_ctype(pb).replace("const ", "")


def _check_callback_safety(
    fn: FunctionDecl,
    method: MethodSpec,
    resolved_params: List[Tuple[Optional[str], CType]],
    issues: List[str],
) -> None:
    for idx, (pname, ptype) in enumerate(resolved_params):
        if isinstance(ptype, FunctionPointerType):
            if ptype.is_variadic:
                issues.append(
                    f"method '{method.name}' -> C '{fn.name}' param {idx} ({pname}): "
                    "variadic callback rejected"
                )
            # Reject unknown-lifetime callbacks unconditionally unless explicitly annotated synchronous.
            meta_param = method.parameters[idx] if idx < len(method.parameters) else None
            if meta_param is None or meta_param.role != "sync_callback" or meta_param.lifetime != "synchronous":
                issues.append(
                    f"method '{method.name}' -> C '{fn.name}' param {idx} ({pname}): "
                    "unknown-lifetime callback rejected (requires role='sync_callback' and lifetime='synchronous')"
                )


def _check_mutable_aliasing(
    fn: FunctionDecl,
    method: MethodSpec,
    resolved_params: List[Tuple[Optional[str], CType]],
    issues: List[str],
    skip_trailing_count: int = 0,
) -> None:
    limit = len(resolved_params) - skip_trailing_count if skip_trailing_count > 0 else len(resolved_params)
    mut_ptrs: List[Tuple[int, Optional[str], PointerType]] = []
    for idx in range(max(0, limit)):
        pname, ptype = resolved_params[idx]
        if isinstance(ptype, PointerType) and not _is_const_data(ptype.pointee):
            mut_ptrs.append((idx, pname, ptype))

    if len(mut_ptrs) < 2:
        return

    for i in range(len(mut_ptrs)):
        idx_a, name_a, ptr_a = mut_ptrs[i]
        for j in range(i + 1, len(mut_ptrs)):
            idx_b, name_b, ptr_b = mut_ptrs[j]
            if not _types_may_alias(ptr_a, ptr_b):
                continue
            # Allowed only if BOTH are C restrict OR descriptor assigns distinct disjoint_group values.
            both_restrict = ptr_a.is_restrict and ptr_b.is_restrict
            pa = method.parameters[idx_a] if idx_a < len(method.parameters) else None
            pb = method.parameters[idx_b] if idx_b < len(method.parameters) else None
            disjoint = (
                pa is not None
                and pb is not None
                and pa.disjoint_group is not None
                and pb.disjoint_group is not None
                and pa.disjoint_group != pb.disjoint_group
            )
            if not (both_restrict or disjoint):
                issues.append(
                    f"method '{method.name}' -> C '{fn.name}': potentially aliased mutable "
                    f"pointers params {idx_a} ({name_a}: {format_ctype(ptr_a)}) and "
                    f"{idx_b} ({name_b}: {format_ctype(ptr_b)}) rejected "
                    "(use const, restrict, or distinct disjoint_group annotations)"
                )


def _check_reachable_records(
    unit: CTranslationUnit,
    method: MethodSpec,
    fn: FunctionDecl,
    types: List[CType],
    issues: List[str],
) -> None:
    for t in types:
        base = t
        while isinstance(base, PointerType):
            base = base.pointee
        if isinstance(base, NamedType) and base.kind in ("struct", "union"):
            rec = unit.records.get((base.kind, base.name))
            if rec is not None and not rec.is_forward:
                if rec.is_packed:
                    issues.append(
                        f"method '{method.name}' -> C '{fn.name}': packed {rec.kind} '{rec.name}' "
                        "is rejected for JNI bindings"
                    )
                for f in rec.fields:
                    if f.bit_width is not None:
                        issues.append(
                            f"method '{method.name}' -> C '{fn.name}': bitfield '{rec.name}.{f.name}' "
                            "is rejected for JNI bindings"
                        )


def _detect_abi_symbol(unit: CTranslationUnit) -> Optional[str]:
    matches = sorted(name for name in unit.variables if _ABI_SYMBOL_RE.match(name))
    return matches[0] if matches else None


def _verify_metadata_cross_check(
    metadata_path: Path,
    descriptor: BindingDescriptor,
    unit: CTranslationUnit,
    issues: List[str],
) -> None:
    try:
        meta = json.loads(metadata_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        issues.append(f"failed to load metadata '{metadata_path}': {exc}")
        return
    if not isinstance(meta, dict):
        issues.append("metadata root must be a JSON object")
        return
    exports = meta.get("exports")
    if isinstance(exports, dict):
        for m in descriptor.methods:
            if m.c_export not in exports:
                issues.append(f"metadata missing export '{m.c_export}' required by '{m.name}'")
                continue
            em = exports[m.c_export]
            fn = unit.functions.get(m.c_export)
            if fn and isinstance(em, dict):
                if "arity" in em and em["arity"] != len(fn.params):
                    issues.append(
                        f"metadata drift for '{m.c_export}': metadata arity {em['arity']} != header arity {len(fn.params)}"
                    )
                if "variadic" in em and bool(em["variadic"]) != fn.is_variadic:
                    issues.append(f"metadata drift for '{m.c_export}': variadic mismatch")


def _verify_single_method(
    unit: CTranslationUnit,
    method: MethodSpec,
    issues: List[str],
) -> Optional[VerifiedMethod]:
    fn = unit.functions.get(method.c_export)
    if fn is None:
        issues.append(
            f"method '{method.name}{method.descriptor}': C export '{method.c_export}' "
            "not found in parsed C header"
        )
        return None

    if fn.is_static:
        issues.append(
            f"method '{method.name}': C export '{fn.name}' is declared 'static' (not externally linked)"
        )
        return None

    if fn.is_variadic:
        issues.append(
            f"method '{method.name}': variadic C export '{fn.name}(..., ...)' is rejected"
        )
        return None

    resolved_ret = unit.resolve_type(fn.return_type)
    resolved_params = [(p.name, unit.resolve_type(p.param_type)) for p in fn.params]

    all_types = [resolved_ret] + [pt for _, pt in resolved_params]
    _check_reachable_records(unit, method, fn, all_types, issues)
    _check_callback_safety(fn, method, resolved_params, issues)
    # For utf8_strict/utf8_ime returning String via trailing (out_buf, out_cap, out_len),
    # the generated adapter passes a freshly malloc'd buffer and a stack-local &out_len,
    # which are provably disjoint. Still check aliasing on all caller-facing params.
    skip_bridge_out = 0
    if (
        method.adapter in ("utf8_strict", "utf8_ime")
        and method.parsed_descriptor.return_type.object_binary_name == "java/lang/String"
        and len(resolved_params) >= 3
        and _is_byte_ptr(resolved_params[-3][1])
        and _is_size_type(resolved_params[-2][1])
        and isinstance(resolved_params[-1][1], PointerType)
        and _is_size_type(resolved_params[-1][1].pointee)
    ):
        skip_bridge_out = 3
    _check_mutable_aliasing(fn, method, resolved_params, issues, skip_trailing_count=skip_bridge_out)

    jvm_params = method.parsed_descriptor.params
    jvm_ret = method.parsed_descriptor.return_type
    adapter = method.adapter

    if adapter == "direct_scalar":
        if not _is_scalar_match(jvm_ret, resolved_ret):
            issues.append(
                f"signature drift '{method.name}': JVM return '{jvm_ret.descriptor}' "
                f"does not match C return '{format_ctype(resolved_ret)}' in '{fn.name}'"
            )
            return None
        if len(jvm_params) != len(resolved_params):
            issues.append(
                f"signature drift '{method.name}': JVM arity {len(jvm_params)} != "
                f"C arity {len(resolved_params)} in '{fn.name}'"
            )
            return None
        for idx, (jp, (cname, cp)) in enumerate(zip(jvm_params, resolved_params)):
            if not _is_scalar_match(jp, cp):
                issues.append(
                    f"signature drift '{method.name}' param {idx} ({cname}): "
                    f"JVM '{jp.descriptor}' does not match C '{format_ctype(cp)}' in '{fn.name}'"
                )
                return None
        return VerifiedMethod(method, fn, resolved_ret, tuple(resolved_params), False, "direct")

    if adapter == "scalar_checked":
        # Option A: exact scalar return & params matching JVM (e.g. checked function or status-returning)
        if len(resolved_params) == len(jvm_params) and _is_scalar_match(jvm_ret, resolved_ret):
            ok = all(_is_scalar_match(jp, cp) for jp, (_, cp) in zip(jvm_params, resolved_params))
            if not ok:
                issues.append(
                    f"signature drift '{method.name}': scalar_checked param mismatch against '{fn.name}'"
                )
                return None
            return VerifiedMethod(method, fn, resolved_ret, tuple(resolved_params), False, "direct")
        # Option B: C returns status (int32_t / AgniJniStatus) and takes trailing T* out_value
        if (
            len(resolved_params) == len(jvm_params) + 1
            and _is_status_type(resolved_ret)
            and isinstance(resolved_params[-1][1], PointerType)
            and not _is_const_data(resolved_params[-1][1].pointee)
            and _is_scalar_match(jvm_ret, resolved_params[-1][1].pointee)
        ):
            ok = all(_is_scalar_match(jp, cp) for jp, (_, cp) in zip(jvm_params, resolved_params[:-1]))
            if not ok:
                issues.append(
                    f"signature drift '{method.name}': scalar_checked leading params mismatch against '{fn.name}'"
                )
                return None
            return VerifiedMethod(method, fn, resolved_ret, tuple(resolved_params), True, "out_ptr_status")
        issues.append(
            f"signature drift '{method.name}': scalar_checked expects either matching scalar "
            f"signature or status-returning fn with trailing out pointer; got "
            f"'{format_ctype(resolved_ret)} {fn.name}({', '.join(format_ctype(t) for _, t in resolved_params)})'"
        )
        return None

    if adapter in ("utf8_strict", "utf8_ime"):
        # Expect JVM parameter list with String(s) mapped to (const uint8_t*, size_t) in C,
        # and return either V, scalar, or status with optional String/byte[] out handled in bridge.
        expected_c_arity = 0
        c_cursor = 0
        for idx, jp in enumerate(jvm_params):
            if jp.object_binary_name == "java/lang/String":
                if c_cursor + 1 >= len(resolved_params):
                    issues.append(
                        f"signature drift '{method.name}': String param {idx} expects "
                        f"(const uint8_t*, size_t) pair in '{fn.name}'"
                    )
                    return None
                _, p_ptr = resolved_params[c_cursor]
                _, p_len = resolved_params[c_cursor + 1]
                if not _is_byte_ptr(p_ptr, require_const=True) or not _is_size_type(p_len):
                    issues.append(
                        f"signature drift '{method.name}': String param {idx} mapped to invalid C types "
                        f"({format_ctype(p_ptr)}, {format_ctype(p_len)}) in '{fn.name}'; "
                        "expected (const uint8_t*, size_t)"
                    )
                    return None
                c_cursor += 2
                expected_c_arity += 2
            elif jp.is_primitive:
                if c_cursor >= len(resolved_params) or not _is_scalar_match(jp, resolved_params[c_cursor][1]):
                    issues.append(
                        f"signature drift '{method.name}': scalar param {idx} mismatch in '{fn.name}'"
                    )
                    return None
                c_cursor += 1
                expected_c_arity += 1
            else:
                issues.append(
                    f"method '{method.name}': adapter '{adapter}' does not accept param type '{jp.descriptor}'"
                )
                return None

        if jvm_ret.object_binary_name == "java/lang/String":
            # Allow (uint8_t* out, size_t out_cap, size_t* out_len) trailing output params
            rem = resolved_params[c_cursor:]
            if len(rem) == 3 and _is_byte_ptr(rem[0][1]) and not _is_const_data(rem[0][1].pointee) and _is_size_type(rem[1][1]) and isinstance(rem[2][1], PointerType) and _is_size_type(rem[2][1].pointee) and _is_status_type(resolved_ret):
                return VerifiedMethod(method, fn, resolved_ret, tuple(resolved_params), True, "utf8_out_buf")
            if len(rem) == 0 and _is_byte_ptr(resolved_ret, require_const=False):
                return VerifiedMethod(method, fn, resolved_ret, tuple(resolved_params), False, "utf8_ret_ptr")
            issues.append(
                f"signature drift '{method.name}': String return expects trailing "
                f"(uint8_t* out, size_t cap, size_t* out_len) returning status in '{fn.name}'"
            )
            return None

        if c_cursor != len(resolved_params) or not _is_scalar_match(jvm_ret, resolved_ret):
            issues.append(
                f"signature drift '{method.name}': {adapter} C signature mismatch in '{fn.name}'"
            )
            return None
        return VerifiedMethod(method, fn, resolved_ret, tuple(resolved_params), False, "utf8_in")

    if adapter == "byte_array_region":
        c_cursor = 0
        for idx, jp in enumerate(jvm_params):
            if jp.descriptor == "[B":
                if c_cursor + 1 >= len(resolved_params):
                    issues.append(
                        f"signature drift '{method.name}': byte[] param {idx} expects "
                        f"(const uint8_t*, size_t) pair in '{fn.name}'"
                    )
                    return None
                _, p_ptr = resolved_params[c_cursor]
                _, p_len = resolved_params[c_cursor + 1]
                if not _is_byte_ptr(p_ptr, require_const=False) or not _is_size_type(p_len):
                    issues.append(
                        f"signature drift '{method.name}': byte[] param {idx} expects byte pointer + size in '{fn.name}'"
                    )
                    return None
                c_cursor += 2
            elif jp.is_primitive:
                if c_cursor >= len(resolved_params) or not _is_scalar_match(jp, resolved_params[c_cursor][1]):
                    issues.append(
                        f"signature drift '{method.name}': scalar param {idx} mismatch in '{fn.name}'"
                    )
                    return None
                c_cursor += 1
            else:
                issues.append(
                    f"method '{method.name}': byte_array_region does not accept '{jp.descriptor}'"
                )
                return None
        if c_cursor != len(resolved_params) or not _is_scalar_match(jvm_ret, resolved_ret):
            issues.append(
                f"signature drift '{method.name}': byte_array_region return/arity mismatch in '{fn.name}'"
            )
            return None
        return VerifiedMethod(method, fn, resolved_ret, tuple(resolved_params), False, "byte_array_region")

    if adapter == "direct_buffer_sync":
        c_cursor = 0
        for idx, jp in enumerate(jvm_params):
            if jp.object_binary_name == "java/nio/ByteBuffer":
                if c_cursor + 1 >= len(resolved_params):
                    issues.append(
                        f"signature drift '{method.name}': ByteBuffer param {idx} expects "
                        f"(uint8_t* or const uint8_t*, size_t) pair in '{fn.name}'"
                    )
                    return None
                if not _is_byte_ptr(resolved_params[c_cursor][1]) or not _is_size_type(resolved_params[c_cursor + 1][1]):
                    issues.append(
                        f"signature drift '{method.name}': ByteBuffer param {idx} C type mismatch in '{fn.name}'"
                    )
                    return None
                c_cursor += 2
            elif jp.is_primitive:
                if c_cursor >= len(resolved_params) or not _is_scalar_match(jp, resolved_params[c_cursor][1]):
                    issues.append(
                        f"signature drift '{method.name}': scalar param {idx} mismatch in '{fn.name}'"
                    )
                    return None
                c_cursor += 1
            else:
                issues.append(
                    f"method '{method.name}': direct_buffer_sync does not accept '{jp.descriptor}'"
                )
                return None
        if c_cursor != len(resolved_params) or not _is_scalar_match(jvm_ret, resolved_ret):
            issues.append(
                f"signature drift '{method.name}': direct_buffer_sync return/arity mismatch in '{fn.name}'"
            )
            return None
        return VerifiedMethod(method, fn, resolved_ret, tuple(resolved_params), False, "direct_buffer_sync")

    if adapter in ("session_open", "session_close", "session_call", "async_submit", "async_cancel"):
        if adapter == "session_open":
            if jvm_ret.descriptor != "J":
                issues.append(f"method '{method.name}': session_open must return 'J' (opaque session token)")
                return None
        elif adapter in ("session_close", "session_call", "async_cancel"):
            if not jvm_params or jvm_params[0].descriptor != "J":
                issues.append(f"method '{method.name}': {adapter} must take session/request 'J' as first param")
                return None
        elif adapter == "async_submit":
            if jvm_ret.descriptor != "J":
                issues.append(f"method '{method.name}': async_submit must return 'J' (monotonic request ID)")
                return None
        return VerifiedMethod(method, fn, resolved_ret, tuple(resolved_params), False, adapter)

    if adapter == "custom":
        if not method.c_adapter_fn:
            issues.append(f"method '{method.name}': adapter 'custom' requires explicit 'c_adapter_fn'")
            return None
        return VerifiedMethod(method, fn, resolved_ret, tuple(resolved_params), False, "custom")

    issues.append(f"method '{method.name}': unhandled adapter '{adapter}'")
    return None


def verify_bindings(
    descriptor: BindingDescriptor,
    unit: CTranslationUnit,
    metadata_path: Optional[Path] = None,
) -> VerificationReport:
    """Verify every binding descriptor entry against parsed C11 AST (no regex scraping)."""
    issues: List[str] = []

    abi_symbol = _detect_abi_symbol(unit)
    if descriptor.expected_abi_symbol is not None:
        if abi_symbol != descriptor.expected_abi_symbol:
            issues.append(
                f"ABI hash mismatch: expected '{descriptor.expected_abi_symbol}', "
                f"header defines '{abi_symbol or '<none>'}'"
            )

    if metadata_path is not None:
        _verify_metadata_cross_check(metadata_path, descriptor, unit, issues)

    verified: List[VerifiedMethod] = []
    for method in descriptor.methods:
        vm = _verify_single_method(unit, method, issues)
        if vm is not None:
            verified.append(vm)

    if issues:
        raise VerificationError(issues)

    return VerificationReport(abi_symbol=abi_symbol, verified_methods=tuple(verified))
