#include "ffi/bind_c/Generator.hpp"
#include "ffi/bind_c/BindC.hpp"

#include <algorithm>
#include <cctype>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::BindC
{

auto Generator::WellKnown(const std::string& name) -> const char*
{
    static const std::map<std::string, const char*, std::less<>> k_Table = {
        {"size_t", "c_size"}, {"ptrdiff_t", "c_ptrdiff"}, {"intptr_t", "isize"}, {"uintptr_t", "usize"},
        {"int8_t", "i8"},     {"int16_t", "i16"},         {"int32_t", "i32"},    {"int64_t", "i64"},
        {"uint8_t", "u8"},    {"uint16_t", "u16"},        {"uint32_t", "u32"},   {"uint64_t", "u64"},
    };
    const auto k_It = k_Table.find(name);
    return k_It == k_Table.end() ? nullptr : k_It->second;
}

auto Generator::Scalar(int kind) -> const char*
{
    switch (kind)
    {
    case k_CxTypeBool:
        return "c_bool";
    case k_CxTypeCharS:
    case k_CxTypeCharU:
        return "c_char";
    case k_CxTypeSChar:
        return "c_schar";
    case k_CxTypeUChar:
        return "c_uchar";
    case k_CxTypeShort:
        return "c_short";
    case k_CxTypeUShort:
        return "c_ushort";
    case k_CxTypeInt:
        return "c_int";
    case k_CxTypeUInt:
        return "c_uint";
    case k_CxTypeLong:
        return "c_long";
    case k_CxTypeULong:
        return "c_ulong";
    case k_CxTypeLongLong:
        return "c_longlong";
    case k_CxTypeULongLong:
        return "c_ulonglong";
    case k_CxTypeInt128:
        return "i128";
    case k_CxTypeUInt128:
        return "u128";
    case k_CxTypeFloat:
        return "f32";
    case k_CxTypeDouble:
        return "f64";
    default:
        return nullptr;
    }
}

// The Agni `TxN` alias of a C vector type, or nullopt: lanes an integer or
// float, the whole 64, 128, 256 or 512 bits, and C size = alignment = lanes x
// lane size (Agni Simd layout).
auto Generator::VectorAlias(CXType type) -> std::optional<std::string>
{
    const CXType k_Lane = m_Clang.m_ClangGetCanonicalType(m_Clang.m_ClangGetElementType(type));
    const long long k_Count = m_Clang.m_ClangGetNumElements(type);
    const long long k_LaneSize = m_Clang.m_ClangTypeGetSizeOf(k_Lane);
    char kind = 0;
    switch (k_Lane.m_Kind)
    {
    case k_CxTypeFloat:
    case k_CxTypeDouble:
        kind = 'f';
        break;
    case k_CxTypeCharS:
    case k_CxTypeSChar:
    case k_CxTypeShort:
    case k_CxTypeInt:
    case k_CxTypeLong:
    case k_CxTypeLongLong:
        kind = 'i';
        break;
    case k_CxTypeCharU:
    case k_CxTypeUChar:
    case k_CxTypeUShort:
    case k_CxTypeUInt:
    case k_CxTypeULong:
    case k_CxTypeULongLong:
        kind = 'u';
        break;
    default:
        return std::nullopt;
    }
    const long long k_Bytes = k_Count * k_LaneSize;
    if (k_Count < 1 || k_LaneSize < 1 || (k_Bytes != 8 && k_Bytes != 16 && k_Bytes != 32 && k_Bytes != 64) ||
        m_Clang.m_ClangTypeGetSizeOf(type) != k_Bytes || m_Clang.m_ClangTypeGetAlignOf(type) != k_Bytes)
    {
        return std::nullopt;
    }
    return std::string(1, kind) + std::to_string(k_LaneSize * 8) + "x" + std::to_string(k_Count);
}

// A parameter: as a value, except that an array parameter is a pointer to its
// element (C11 6.7.6.3p7; Vulkan `const float blendConstants[4]`), nullable
// like any pointer.
auto Generator::MapParam(CXType type, std::string& reason) -> std::optional<std::string>
{
    const CXType k_Canonical = m_Clang.m_ClangGetCanonicalType(type);
    if (k_Canonical.m_Kind != k_CxTypeConstantArray && k_Canonical.m_Kind != k_CxTypeIncompleteArray)
    {
        return MapType(type, Use::Value, reason);
    }
    const CXType k_Element = m_Clang.m_ClangGetArrayElementType(k_Canonical);
    const auto k_Mapped = MapType(k_Element, Use::Pointee, reason);
    if (!k_Mapped)
    {
        return std::nullopt;
    }
    // Clang keeps an element's qualifiers on the array type itself (`T* const
    // p[]`).
    if (!m_Clang.m_ClangIsConstQualifiedType(k_Element) && !m_Clang.m_ClangIsConstQualifiedType(k_Canonical) &&
        !m_Clang.m_ClangIsConstQualifiedType(type))
    {
        return *k_Mapped + "*?";
    }
    // `T* const p[]` = `const (T*)*` (see map_type's pointer case, D-C374).
    return k_Mapped->ends_with('*') ? "(const (" + *k_Mapped + ")*)?" : "(const " + *k_Mapped + "*)?";
}

// Agni spelling of `type`, or nullopt with `reason` set. A pointer in a
// function signature is nullable (`T*?`, D-C251): C may pass or return NULL
// and an Agni `T*` is never null. COM HRESULT has a fixed ABI. A Windows
// header can spell it as long, but c_long changes width when the generated
// module is checked on LP64.
auto Generator::FixedHresult(const std::string& name, CXType type) const -> bool
{
    if (!m_Com || name != "HRESULT")
    {
        return false;
    }
    const auto k_Canonical = m_Clang.m_ClangGetCanonicalType(type);
    return (k_Canonical.m_Kind == k_CxTypeInt || k_Canonical.m_Kind == k_CxTypeLong) &&
           m_Clang.m_ClangTypeGetSizeOf(k_Canonical) == 4;
}

auto Generator::MapType(CXType type, Use use, std::string& reason) -> std::optional<std::string>
{
    if (use == Use::Field && Nullability(type) == "nonnull")
    {
        use = Use::Alias; // D890: a `T* _Nonnull` field keeps the header's
                          // promise: `T*`
    }
    type = Unwrap(type);
    if (const char* name = Scalar(type.m_Kind))
    {
        return std::string(name);
    }
    if (type.m_Kind == k_CxTypeWChar && m_Clang.m_ClangTypeGetSizeOf(type) == 2)
    {
        // H9.3 (Bstr): a 2-byte wchar_t (Windows: WCHAR / OLECHAR / BSTR) is a
        // UTF-16 unit. A 4-byte one (glibc) stays unbound.
        return std::string("u16");
    }
    switch (type.m_Kind)
    {
    case k_CxTypeTypedef:
    {
        const CXCursor k_Declaration = m_Clang.m_ClangGetTypeDeclaration(type);
        const std::string k_Name = Spelling(k_Declaration);
        // A pointer typedef used in a signature or a field is nullable too
        // (D-C251, D889): `HANDLE?`. C fn pointer typedefs too (`callback?`); a
        // `distinct` handle is no pointer.
        bool nullable =
            (use == Use::Value || use == Use::Field) && m_Clang.m_ClangGetCanonicalType(type).m_Kind == k_CxTypePointer;
        if (const char* known = WellKnown(k_Name))
        {
            return std::string(known) + (nullable ? "?" : "");
        }
        if (const auto k_It = m_Typedefs.find(CursorLocation(k_Declaration)); k_It != m_Typedefs.end())
        {
            if (k_It->second.empty())
            {
                reason = "uses typedef " + k_Name + ", which is not bound";
                return std::nullopt;
            }
            if (use != Use::Pointee && m_OpaqueNames.contains(k_It->second))
            {
                reason = "uses incomplete type " + k_Name + " by value";
                return std::nullopt;
            }
            nullable = nullable && !m_Distincts.contains(k_It->second);
            return k_It->second + (nullable ? "?" : "");
        }
        // A typedef in an external header has no local alias to reference.
        if (FixedHresult(k_Name, type))
        {
            return std::string("i32");
        }
        return MapType(m_Clang.m_ClangGetCanonicalType(type), use, reason);
    }
    case k_CxTypeRecord:
    {
        const CXCursor k_Declaration = m_Clang.m_ClangGetTypeDeclaration(type);
        const CXCursor k_Definition = m_Clang.m_ClangGetCursorDefinition(k_Declaration);
        if (Invalid(k_Definition))
        {
            // Incomplete `struct T`: an opaque type, usable only behind a
            // pointer.
            if (use != Use::Pointee)
            {
                reason = "uses incomplete type " + ClangType(type) + " by value";
                return std::nullopt;
            }
            const std::string k_Tag = Spelling(k_Declaration);
            if (const auto k_It = m_Opaques.find(k_Tag); k_It != m_Opaques.end())
            {
                return k_It->second;
            }
            if (!AsciiCIdentifier(k_Tag) || !Claim(AgniName(k_Tag), "opaque struct", k_Tag))
            {
                reason = "uses " + ClangType(type) + ", which is not bound";
                return std::nullopt;
            }
            m_Opaques[k_Tag] = AgniName(k_Tag);
            m_OpaqueNames.insert(AgniName(k_Tag));
            m_Items.push_back("pub c opaque " + AgniName(k_Tag) + ";\n");
            Note("opaque", AgniName(k_Tag), k_Tag, Origin(k_Declaration));
            return AgniName(k_Tag);
        }
        if ((k_Definition.m_Kind == k_CxCursorStructDecl || k_Definition.m_Kind == k_CxCursorUnionDecl) &&
            !m_Clang.m_ClangCursorIsAnonymous(k_Definition))
        {
            // A record used before its own top-level visit (pointer field,
            // typedef first).
            const std::string k_Name = Spelling(k_Definition);
            Record(k_Definition, k_Name, k_Name);
        }
        if (const auto k_It = m_Records.find(CursorLocation(k_Definition)); k_It != m_Records.end())
        {
            if (!k_It->second.empty())
            {
                return k_It->second;
            }
        }
        reason = "uses " + ClangType(type) + ", which is not bound";
        return std::nullopt;
    }
    case k_CxTypePointer:
    {
        const CXType k_Pointee = m_Clang.m_ClangGetPointeeType(type);
        const CXType k_Canonical = m_Clang.m_ClangGetCanonicalType(k_Pointee);
        if (k_Canonical.m_Kind == k_CxTypeFunctionProto || k_Canonical.m_Kind == k_CxTypeFunctionNoProto)
        {
            auto signature = FnPointer(k_Pointee, reason);
            if (!signature)
            {
                return std::nullopt;
            }
            if (use == Use::Alias)
            {
                return signature;
            }
            return "(" + *signature + ")" + (use == Use::Pointee ? "" : "?");
        }
        std::string inner;
        if (k_Canonical.m_Kind == k_CxTypeVoid)
        {
            inner = "void";
        }
        else
        {
            const auto k_Mapped = MapType(k_Pointee, Use::Pointee, reason);
            if (k_Mapped)
            {
                inner = *k_Mapped;
            }
            else if (m_ComSlot && k_Canonical.m_Kind == k_CxTypeRecord)
            {
                // H9.3b: a COM method taking a pointer to a record bind-c cannot
                // express yet (D3D12_CLEAR_VALUE: anonymous union) keeps the method
                // callable with an untyped pointer (null, or memory the caller lays
                // out).
                inner = "void";
                reason.clear();
            }
            else
            {
                return std::nullopt;
            }
        }
        std::string pointer;
        if (m_Clang.m_ClangIsConstQualifiedType(k_Pointee))
        {
            // RF1.m (Rhift F-027, D-C374): `T* const*` (ExecuteCommandLists) is a
            // const pointer to `T*`: `const (T*)*`. Unparenthesized `const T**`
            // would read as C `const T**`, which a `T**` must never coerce to
            // (unsound).
            pointer = inner.ends_with('*') ? "const (" + inner + ")*" : "const " + inner + "*";
        }
        else
        {
            pointer = inner + "*";
        }
        if (use == Use::Alias)
        {
            return pointer;
        }
        if (use == Use::Pointee)
        {
            return pointer.starts_with("const ") ? "(" + pointer + ")" : pointer;
        }
        return pointer.starts_with("const ") ? "(" + pointer + ")?" : pointer + "?";
    }
    case k_CxTypeConstantArray:
    {
        if (use == Use::Value)
        {
            reason = "array by value outside a struct field";
            return std::nullopt;
        }
        // Elements of a field array are nullable like the field (`(T*?)[4]`);
        // elsewhere bare.
        const auto k_Element =
            MapType(m_Clang.m_ClangGetArrayElementType(type), use == Use::Field ? Use::Field : Use::Alias, reason);
        if (!k_Element)
        {
            return std::nullopt;
        }
        const std::string k_Size = "[" + std::to_string(m_Clang.m_ClangGetArraySize(type)) + "]";
        return k_Element->ends_with('?') ? "(" + *k_Element + ")" + k_Size : *k_Element + k_Size;
    }
    case k_CxTypeEnum:
    {
        const CXCursor k_Definition = m_Clang.m_ClangGetCursorDefinition(m_Clang.m_ClangGetTypeDeclaration(type));
        if (!Invalid(k_Definition) && !m_Clang.m_ClangCursorIsAnonymous(k_Definition))
        {
            EnumDecl(k_Definition, Spelling(k_Definition));
        }
        if (const auto k_It = m_Enums.find(CursorLocation(k_Definition)); k_It != m_Enums.end())
        {
            if (!k_It->second.empty())
            {
                return k_It->second;
            }
        }
        reason = "uses " + ClangType(type) + ", which is not bound";
        return std::nullopt;
    }
    case k_CxTypeVector:
    case k_CxTypeExtVector:
        // RF2.b2: a clang / gcc vector whose lanes fill 64-512 bits = the Agni
        // `TxN` alias with the same size and alignment (the `crux_f32x4`
        // typedef of a generated header).
        if (auto lanes = VectorAlias(type))
        {
            return lanes;
        }
        reason = "C vector " + ClangType(type) + " has no same-layout " + std::string(BrandTitle()) + " Simd alias";
        return std::nullopt;
    default:
        reason = "C type " + ClangType(type) + " has no " + std::string(BrandTitle()) + " binding yet";
        return std::nullopt;
    }
}

// A null cursor (no definition: incomplete type).
// CXCursor_FirstInvalid..LastInvalid.
auto Generator::Invalid(CXCursor cursor) -> bool
{
    return cursor.m_Kind >= 70 && cursor.m_Kind <= 73;
}

// H6.1: the Agni ABI name of a function type's convention (`C`, `win64`,
// `sysv64`, `vectorcall`), or null when Agni has none. The target's own
// convention, and x64
// `__stdcall` / `__fastcall` (which x86-64 compilers treat as C), are `C`;
// `ms_abi` off Windows is `win64`, `sysv_abi` on Windows `sysv64`. Asks the
// canonical type: unwrap() takes an attributed type's *modified* type, which
// is the function before `__attribute__((ms_abi))` applied, so its convention
// is the default.
auto Generator::CConvention(CXType function) const -> const char*
{
    const int k_Convention = m_Clang.m_ClangGetFunctionTypeCallingConv(m_Clang.m_ClangGetCanonicalType(function));
    if (k_Convention == k_CxCallingConvC || k_Convention == k_CxCallingConvX86StdCall ||
        k_Convention == k_CxCallingConvX86FastCall ||
        k_Convention == (m_Windows ? k_CxCallingConvWin64 : k_CxCallingConvX8664SysV))
    {
        return "C";
    }
    if (k_Convention == k_CxCallingConvWin64)
    {
        return "win64";
    }
    if (k_Convention == k_CxCallingConvX8664SysV)
    {
        return "sysv64";
    }
    if (k_Convention == k_CxCallingConvX86VectorCall && m_Windows)
    {
        return "vectorcall";
    }
    return nullptr;
}

// `extern C fn(A, B): R` for a C function type (R6a.7); parts map like a
// signature, so pointers inside are nullable (R6a.7 slice 2). `parts`
// (H9.3d): each parameter's Agni type in order (`this`, then a member-form
// result pointer) and, last, the result type (empty = none), for thunk
// definitions.
auto Generator::FnPointer(CXType function, std::string& reason, std::vector<std::string>* parts)
    -> std::optional<std::string>
{
    const CXType k_Written = function; // keeps a `sysv_abi` / `ms_abi` attribute for c_convention
    function = Unwrap(function);
    if (m_Clang.m_ClangGetCanonicalType(function).m_Kind != k_CxTypeFunctionProto)
    {
        reason = "function pointer without a prototype";
        return std::nullopt;
    }
    if (m_Clang.m_ClangIsFunctionTypeVariadic(function))
    {
        reason = "variadic function pointers are not supported by bind-c";
        return std::nullopt;
    }
    const char* abi = CConvention(k_Written);
    if (!abi)
    {
        reason = std::string("function pointer convention has no ") + std::string(BrandTitle()) + " ABI name";
        return std::nullopt;
    }
    std::string result = std::string("extern ") + abi + " fn(";
    const int k_Count = m_Clang.m_ClangGetNumArgTypes(function);
    // H9.3b: a COM vtable slot (`com_this_` set) takes a non-null `this: X*`,
    // and an aggregate result is the member form (D-C71): MSVC methods return
    // records through a hidden pointer after `this` and hand it back, unlike a
    // C function's register return.
    const std::string k_ThisType = m_ComThis.empty() ? "" : m_ComThis + "*";
    // Nested function types (a callback parameter) are plain C again.
    struct Restore
    {
        std::string& m_Slot;
        std::string m_Value;
        ~Restore()
        {
            m_Slot = std::move(m_Value);
        }
    };
    const Restore k_Restore{m_ComThis, std::exchange(m_ComThis, std::string())};
    const CXType k_ResultType = m_Clang.m_ClangGetResultType(function);
    std::string memberResult;
    if (!k_ThisType.empty() && m_Clang.m_ClangGetCanonicalType(k_ResultType).m_Kind == k_CxTypeRecord)
    {
        const auto k_Record = MapType(k_ResultType, Use::Pointee, reason);
        if (!k_Record)
        {
            return std::nullopt;
        }
        memberResult = *k_Record + "*";
    }
    for (int i = 0; i < k_Count; ++i)
    {
        auto mapped = MapParam(m_Clang.m_ClangGetArgType(function, static_cast<unsigned>(i)), reason);
        if (!mapped)
        {
            return std::nullopt;
        }
        if (i == 0 && !k_ThisType.empty())
        {
            if (*mapped != k_ThisType + "?")
            {
                reason = "COM method whose first parameter is not " + k_ThisType;
                return std::nullopt;
            }
            mapped = k_ThisType;
        }
        result += (i ? ", " : "") + *mapped;
        if (parts)
        {
            parts->push_back(*mapped);
        }
        if (i == 0 && !memberResult.empty())
        {
            result += ", " + memberResult;
            if (parts)
            {
                parts->push_back(memberResult);
            }
        }
    }
    result += ')';
    if (!memberResult.empty())
    {
        if (parts)
        {
            parts->push_back(memberResult);
        }
        return result + ": " + memberResult;
    }
    if (m_Clang.m_ClangGetCanonicalType(k_ResultType).m_Kind != k_CxTypeVoid)
    {
        const auto k_Mapped = MapType(k_ResultType, Use::Value, reason);
        if (!k_Mapped)
        {
            return std::nullopt;
        }
        result += ": " + *k_Mapped;
        if (parts)
        {
            parts->push_back(*k_Mapped);
        }
    }
    else if (parts)
    {
        parts->emplace_back();
    }
    return result;
}

auto Generator::ClangType(CXType type) const -> std::string
{
    std::string spelled = Text(m_Clang, m_Clang.m_ClangGetTypeSpelling(type));
    // An anonymous record spells as `struct (unnamed at <absolute host
    // path>:L:C)`: never print that (machine-dependent output, leaks local
    // paths into committed bindings).
    if (spelled.find("(unnamed") != std::string::npos || spelled.find("(anonymous") != std::string::npos)
    {
        return "an anonymous struct or union";
    }
    // Only an ASCII-safe spelling reaches the output.
    for (const char k_C : spelled)
    {
        if (static_cast<unsigned char>(k_C) < 0x20 || static_cast<unsigned char>(k_C) > 0x7e)
        {
            return "a C type";
        }
    }
    return spelled;
}

} // namespace Agni::BindC
