#include "sema/types/CRepresentation.hpp"

#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "Target.hpp"

namespace Agni
{

namespace
{
// H3.1b2 (spec section 15 C interop, D699): a `c struct` field type:
// fixed-width numbers, raw pointers, sized arrays of those, other `c struct`s.
// Native bool / char / enums, views, owners, references, results and native
// structs need a C-facing wrapper (E0609). R6a.7 slice 2: `T*?` / `(extern C fn
// ..)?` in a C signature crosses as one C pointer (None = null;
// lowering/c_abi.cpp c_pass `nullable`). H4.2c (D889): stored as that one word
// everywhere (Type::null_niche), so it is a c struct field too.
auto IsCCompatible(const Program& program, const Type& t, std::set<std::string>& openDistinct) -> bool
{
    switch (t.m_Form)
    {
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
        return true;
    case Type::Form::Optional:
        return t.NullNiche();
    case Type::Form::FnPointer:
        // R6a.7: `extern C fn(..)` is a code pointer with the C convention
        // (WNDCLASS-style callback fields); a native `fn(..)` has the Agni
        // convention.
        return t.CFnPointer();
    case Type::Form::Array:
        return t.m_Length != Type::k_Unsized && IsCCompatible(program, *t.m_Element, openDistinct);
    case Type::Form::Named:
    {
        if (t.Numeric() || t.Simd())
        {
            return true; // H7.3: Simd = clang `vector_size` / `__m128` field
                         // layout
        }
        if (!program.m_Structures)
        {
            return false;
        }
        const auto k_Found = program.m_Structures->find(t.m_Name.Str());
        if (k_Found != program.m_Structures->end() && k_Found->second->m_CEnum)
        {
            // RF1.f (F-009): a `c enum` always has an integer repr (a non-integer
            // one is its own E0609), so it is C layout even while another module's
            // repr is still unresolved (modules resolve in order; `c_int` of a
            // later module is not yet numeric here).
            return true;
        }
        if (k_Found != program.m_Structures->end() && k_Found->second->m_Distinct)
        {
            // H3.1c (spec section 15 C ABI rule 5): a distinct has its
            // representation's ABI. A distinct cycle (`distinct A: A`) is the
            // recursive by-value E0102's to report, so a link already open here is
            // accepted rather than followed again.
            if (!openDistinct.insert(t.m_Name.Str()).second)
            {
                return true;
            }
            const bool k_Ok = IsCCompatible(program, k_Found->second->m_Fields[0].m_Type, openDistinct);
            openDistinct.erase(t.m_Name.Str());
            return k_Ok;
        }
        // H9.3d (D-C398): a generic c struct instance (`com::Object<V, T>`) may
        // hold any `T`; it is reached through pointers only, never by value in C.
        return k_Found != program.m_Structures->end() && k_Found->second->m_CLayout && !t.m_Args;
    }
    case Type::Form::SharedReference:
    case Type::Form::MutableReference:
    case Type::Form::Owner:
    case Type::Form::Result:
    case Type::Form::Parameter:
    case Type::Form::Interface:
    case Type::Form::Tuple:
        return false;
    }
    return false;
}
} // namespace
auto IsCCompatible(const Program& program, const Type& t) -> bool
{
    std::set<std::string> openDistinct;
    return IsCCompatible(program, t, openDistinct);
}
// R6a.6: the `c struct` / `c union` declaration `t` names (a C ABI record by
// value), else null.
auto CRecord(const Program& program, const Type& t) -> const Structure*
{
    if (t.m_Form != Type::Form::Named || t.m_Args || !program.m_Structures)
    {
        return nullptr;
    }
    const auto k_Found = program.m_Structures->find(t.m_Name.Str());
    return k_Found != program.m_Structures->end() && k_Found->second->m_CLayout && !k_Found->second->m_Distinct
               ? k_Found->second
               : nullptr;
}
// H7.2: an `f16` / `bf16` (or, with `simd`, a `Simd`) anywhere inside a c
// struct / c union / fixed array: the x86_64 rules in lowering/c_abi.cpp
// classify no 16-bit float part (and SysV no vector part) yet, so such a record
// cannot pass by value there. Returns what it holds.
auto CRecordHolds(const Program& program, const Type& root, bool simd) -> const char*
{
    std::vector<const Type*> pending{&root};
    std::set<std::string> seen;
    while (!pending.empty())
    {
        const Type& t = *pending.back();
        pending.pop_back();
        if (t.m_Form == Type::Form::Named && t.Half())
        {
            return "an f16 / bf16";
        }
        if (simd && t.Simd())
        {
            return "a Simd";
        }
        if (t.m_Form == Type::Form::Array && t.m_Element)
        {
            pending.push_back(t.m_Element.get());
        }
        else if (const auto* record = CRecord(program, t); record && seen.insert(t.m_Name.Str()).second)
        {
            for (const auto& field : record->m_Fields)
            {
                pending.push_back(&field.m_Type);
            }
        }
    }
    return nullptr;
}
// H3.1c: the `distinct D: T` declaration `t` names, else null.
auto DistinctStructure(const Program& program, const Type& t) -> const Structure*
{
    if (t.m_Form != Type::Form::Named || !program.m_Structures || t.Bits())
    {
        return nullptr; // a scalar name is reserved (E0101): no program-wide
                        // lookup (P2 a2)
    }
    const auto k_Found = program.m_Structures->find(t.m_Name.Str());
    return k_Found != program.m_Structures->end() && k_Found->second->m_Distinct ? k_Found->second : nullptr;
}
// R6a.7 slice 3: a `c enum` crosses the C boundary as its integer
// representation; R6a.9b: so does any `distinct D: T` over an integer (bind-c
// handles, `distinct VkBuffer: u64`).
auto IsCDistinctValue(const Program& program, const Type& t) -> bool
{
    const auto* d = DistinctStructure(program, t);
    if (!d)
    {
        return false;
    }
    const auto& repr = d->m_Fields[0].m_Type;
    if (repr.m_Form != Type::Form::Named)
    {
        return false;
    }
    // R6a.9d: a `pub type F = extern C fn(E)` alias resolves before E's repr
    // field does, so the repr may still be spelled `c_int` (any C scalar name but
    // c_bool is an integer).
    if (!repr.m_Args && program.m_Target)
    {
        if (const char* fixed = c_scalar_type(*program.m_Target, repr.m_Name.Str()))
        {
            return std::string_view(fixed) != "bool";
        }
    }
    return repr.Integer() && repr.Bits() <= 64;
}

} // namespace Agni
