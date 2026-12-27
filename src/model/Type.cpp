#include "model/Type.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "language/Capabilities.hpp"
#include "model/StorageLayout.hpp"
#include "model/TypeName.hpp"
#include "abi/CallingConvention.hpp"

namespace Agni
{

namespace
{
// Composite types interned by the identity of their parts' names: building
// `Result<A, B>`, `A[4]`, `A?` or `&A` again from the same parts returns the
// first Type (sharing its name and children) instead of spelling the name once
// more. Resolved types reach here with shared names (alias expansions, nominal
// types, canonical primitives), so each use of a long alias costs O(1); only a
// new distinct type spells a new name, and those bytes are counted. The parts'
// alias spellings are part of the key: the stored Type keeps its parts, and a
// diagnostic about `B?` must name `B`, not the alias of whichever use built it
// first.
struct TypePartKey
{
    uint64_t m_Name = 0;
    SymbolId m_Spelling = k_EmptySymbolId;
    Type::Form m_Form = Type::Form::Named;
    bool m_SelfSpelled = false;
    bool m_ShareQualified = false;
    SymbolId m_ParameterScope = k_EmptySymbolId;
    const TypeTraits* m_Traits = nullptr;
    const Type* m_Element = nullptr;
    const Type* m_Error = nullptr;
    const std::vector<TypeArgument>* m_Args = nullptr;
    const std::vector<Type>* m_Params = nullptr;
    const Expr* m_LengthExpr = nullptr;
    uint64_t m_Length = 0;
    SymbolId m_LengthText = k_EmptySymbolId;
    auto operator==(const TypePartKey&) const -> bool = default;
};
inline auto MakePartKey(const Type& t) noexcept -> TypePartKey
{
    return {t.m_Name.MemoKey(),      t.m_Spelling.Id(),    t.m_Form,          t.m_SelfSpelled,    t.m_ShareQualified,
            t.m_ParameterScope.Id(), t.m_Traits.get(),     t.m_Element.get(), t.m_Error.get(),    t.m_Args.get(),
            t.m_Params.get(),        t.m_LengthExpr.get(), t.m_Length,        t.m_LengthText.Id()};
}
inline auto HashPartKey(const TypePartKey& p) noexcept -> size_t
{
    size_t h = std::hash<uint64_t>{}(p.m_Name);
    h = h * 1000003u ^ std::hash<SymbolId>{}(p.m_Spelling);
    h = h * 1000003u ^ std::hash<SymbolId>{}(p.m_ParameterScope);
    h = h * 1000003u ^
        (static_cast<size_t>(p.m_Form) + (p.m_SelfSpelled ? 256u : 0u) + (p.m_ShareQualified ? 512u : 0u));
    h = h * 1000003u ^ std::hash<const void*>{}(p.m_Traits);
    h = h * 1000003u ^ std::hash<const void*>{}(p.m_Element);
    h = h * 1000003u ^ std::hash<const void*>{}(p.m_Error);
    h = h * 1000003u ^ std::hash<const void*>{}(p.m_Args);
    h = h * 1000003u ^ std::hash<const void*>{}(p.m_Params);
    h = h * 1000003u ^ std::hash<const void*>{}(p.m_LengthExpr);
    h = h * 1000003u ^ std::hash<uint64_t>{}(p.m_Length);
    return h * 1000003u ^ std::hash<SymbolId>{}(p.m_LengthText);
}
struct TypeKey
{
    Type::Form m_Form;
    TypePartKey m_Element;
    TypePartKey m_Error;
    uint64_t m_Length;
    auto operator==(const TypeKey&) const -> bool = default;
};
struct TypeKeyHash
{
    auto operator()(const TypeKey& key) const noexcept -> size_t
    {
        size_t h = HashPartKey(key.m_Element);
        h = h * 1000003u ^ HashPartKey(key.m_Error);
        h = h * 1000003u ^ std::hash<uint64_t>{}(key.m_Length);
        return h * 1000003u ^ static_cast<size_t>(key.m_Form);
    }
};
struct TypeTable
{
    std::unordered_map<TypeKey, Type, TypeKeyHash> m_Composites;
    std::unordered_map<uint64_t, Type> m_Primitives;
    size_t m_NameBytes = 0;
};
// Per thread: parsing may run on worker threads; the checker runs on one.
// Function-local so a throwing first construction reaches the caller (not
// thread start-up).
auto TypeTable() -> TypeTable&
{
    thread_local struct TypeTable table;
    return table;
}
template <class Build>
auto Interned(const TypeKey& key, Build build) -> Type
{
    auto& table = TypeTable();
    const auto k_Found = table.m_Composites.find(key);
    if (k_Found != table.m_Composites.end())
    {
        return k_Found->second;
    }
    Type made = build();
    table.m_NameBytes += made.m_Name.Size();
    return table.m_Composites.emplace(key, std::move(made)).first->second;
}
void AppendUnsigned(std::string& out, uint64_t value)
{
    char buffer[24];
    const auto [k_End, k_Ec] = std::to_chars(buffer, buffer + sizeof(buffer), value);
    if (k_Ec == std::errc{})
    {
        out.append(buffer, static_cast<size_t>(k_End - buffer));
    }
}
} // namespace
auto InternedTypeNameBytes() -> size_t
{
    return TypeTable().m_NameBytes;
}
void ResetTypeInterning()
{
    // Swapped with empty maps, not cleared: clear() keeps the bucket arrays.
    auto& table = TypeTable();
    decltype(table.m_Composites){}.swap(table.m_Composites);
    decltype(table.m_Primitives){}.swap(table.m_Primitives);
    table.m_NameBytes = 0;
}
auto IsConstArgument(const Type& t) -> bool
{
    if (t.m_Form != Type::Form::Named)
    {
        return false;
    }
    const auto& n = t.m_Name;
    return !n.Empty() && (n[0] == '-' || (n[0] >= '0' && n[0] <= '9'));
}

auto CanonicalType(const TypeName& name) -> Type
{
    auto& primitives = TypeTable().m_Primitives;
    auto found = primitives.find(name.MemoKey());
    if (found == primitives.end())
    {
        found = primitives.emplace(name.MemoKey(), Type{name}).first;
    }
    return found->second;
}
auto Type::SimdOf(const Type& lane, uint64_t lanes) -> Type
{
    char lanesBuffer[24];
    const auto [k_End, k_Ec] = std::to_chars(lanesBuffer, lanesBuffer + sizeof(lanesBuffer), lanes);
    const std::string_view k_Lanes(lanesBuffer, k_Ec == std::errc{} ? static_cast<size_t>(k_End - lanesBuffer) : 0);
    const std::string& laneName = lane.m_Name.Str();
    std::string spelled;
    spelled.reserve(5 + laneName.size() + 2 + k_Lanes.size() + 1);
    spelled.append("Simd<", 5);
    spelled.append(laneName);
    spelled.append(", ", 2);
    spelled.append(k_Lanes);
    spelled.push_back('>');
    const TypeName k_KeyName(spelled);
    auto& primitives = TypeTable().m_Primitives;
    auto found = primitives.find(k_KeyName.MemoKey());
    if (found == primitives.end())
    {
        Type made{k_KeyName};
        made.m_Element = std::make_shared<const Type>(CanonicalType(lane.m_Name));
        made.m_Length = lanes;
        found = primitives.emplace(k_KeyName.MemoKey(), std::move(made)).first;
    }
    return found->second;
}
auto SimdLayout(const Type& simd) -> StorageLayout
{
    const uint64_t k_Lane = static_cast<uint64_t>((simd.m_Element->Bits() + 7) / 8);
    return {std::bit_ceil(k_Lane * simd.m_Length), std::bit_ceil(k_Lane * simd.m_Length)};
}
auto SimdNoPadding(const Type& simd) -> bool
{
    return simd.m_Element &&
           SimdLayout(simd).m_Size * 8 == simd.m_Length * static_cast<uint64_t>(simd.m_Element->Bits());
}
auto Type::Result(Type value, Type error) -> Type
{
    return Interned({Type::Form::Result, MakePartKey(value), MakePartKey(error), 0},
                    [&]
                    {
                        return MakeResult(std::move(value), std::move(error));
                    });
}
auto Type::Array(Type element, uint64_t length, std::string_view lengthText) -> Type
{
    if (!lengthText.empty())
    {
        // Unresolved parser spelling: carries its own length expression, never
        // shared.
        return MakeArray(std::move(element), length, lengthText);
    }
    return Interned({Type::Form::Array, MakePartKey(element), {}, length},
                    [&]
                    {
                        return MakeArray(std::move(element), length, {});
                    });
}
// Per thread, for one check_borrows run (model/type.h TypeFlags): each distinct
// composite type's facts once, built from its parts' entries, so a deep alias
// costs its depth once per thread instead of once per question. A new run (or
// another program) starts the memo afresh.
struct TypeFlagsMemo
{
    struct Entry
    {
        TypeName m_Name; // keeps LongTypeName* alive while in the memo (zero ABA)
        TypeFlags m_Flags;
        bool m_Cached = false; // false: the type holds a parameter (never answered from here)
    };
    std::unordered_map<uint64_t, Entry> m_Entries;
    uint64_t m_Run = 0;
};
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- Public thread-local borrow-run memo hook.
thread_local TypeFlagsMemo* g_ActiveTypeFlags = nullptr;
namespace
{
// Whether `type`'s own node is the same in every body (not a parameter or a
// parametric instance, whose spelling names different parameters in different
// bodies).
auto BodyIndependent(const Type& type) -> bool
{
    return type.m_Form != Type::Form::Parameter &&
           !(type.m_Form == Type::Form::Named && type.m_Traits && type.m_Traits->m_Parametric);
}
} // namespace
auto MemoizedTypeFlags(const Type& type) -> const TypeFlags*
{
    auto& entries = g_ActiveTypeFlags->m_Entries;
    if (const auto k_Found = entries.find(type.m_Name.MemoKey()); k_Found != entries.end())
    {
        return k_Found->second.m_Cached ? &k_Found->second.m_Flags : nullptr;
    }
    // Parts first (a leaf part answers in O(1)); then this node's combine reads
    // their entries.
    bool cached = BodyIndependent(type);
    const TypeFlags* elemFlags = nullptr;
    const TypeFlags* errFlags = nullptr;
    if (type.m_Element)
    {
        if (type.m_Element->m_Element)
        {
            elemFlags = MemoizedTypeFlags(*type.m_Element);
            cached = cached && elemFlags != nullptr;
        }
        else
        {
            cached = cached && BodyIndependent(*type.m_Element);
        }
    }
    if (type.m_Error)
    {
        if (type.m_Error->m_Element)
        {
            errFlags = MemoizedTypeFlags(*type.m_Error);
            cached = cached && errFlags != nullptr;
        }
        else
        {
            cached = cached && BodyIndependent(*type.m_Error);
        }
    }
    TypeFlagsMemo::Entry entry{type.m_Name, {}, cached};
    if (cached)
    {
        Caps elemCaps;
        Caps errCaps;
        const Caps* elemPtr = nullptr;
        const Caps* errPtr = nullptr;
        if (type.m_Element)
        {
            elemCaps = elemFlags ? elemFlags->m_Caps : Caps::Of(*type.m_Element);
            elemPtr = &elemCaps;
        }
        if (type.m_Error)
        {
            errCaps = errFlags ? errFlags->m_Caps : Caps::Of(*type.m_Error);
            errPtr = &errCaps;
        }
        entry.m_Flags.m_Caps = Caps::Combine(type, elemPtr, errPtr);
    }
    const auto& stored = entries.emplace(type.m_Name.MemoKey(), std::move(entry)).first->second;
    return stored.m_Cached ? &stored.m_Flags : nullptr;
}
auto TypeFlagsForRun(uint64_t run) -> TypeFlagsMemo*
{
    thread_local TypeFlagsMemo memo;
    if (memo.m_Run != run)
    {
        memo.m_Entries.clear();
        memo.m_Run = run;
    }
    return &memo;
}
auto TypeFlagsRun(const TypeFlagsMemo& memo) -> uint64_t
{
    return memo.m_Run;
}
auto Type::Compose(Form form, Type element) -> Type
{
    return Interned({form, MakePartKey(element), {}, 0},
                    [&]
                    {
                        return MakeComposite(form, std::move(element));
                    });
}
// The normal spelling retains the shape. Append the opaque leaves in traversal
// order, with their capabilities at this point in checking. Named instances and
// Results carry their keys.
void AppendParameterKey(std::string& name, const Type& type, std::string_view owner)
{
    if (type.m_Form == Type::Form::Named || type.m_Form == Type::Form::Result)
    {
        return;
    }
    if (type.m_Form == Type::Form::Parameter)
    {
        const auto* traits = type.m_Traits.get();
        const unsigned k_Bits = traits ? 1u | (traits->m_Copyable ? 2u : 0u) | (traits->m_Borrows ? 4u : 0u) |
                                             (traits->m_MutableBorrows ? 8u : 0u) | (traits->m_Linear ? 16u : 0u) |
                                             (traits->m_LinearRoot ? 32u : 0u) | (traits->m_Share ? 64u : 0u) |
                                             (traits->m_Transfer ? 128u : 0u) | (traits->m_ReloadSafe ? 256u : 0u) |
                                             (traits->m_Plain ? 512u : 0u)
                                       : 0u;
        // Same-module instances already start with the fully qualified owner. Keep
        // just the site in that case. Cross-module parameters retain the full
        // module name.
        std::string_view scope = type.m_ParameterScope;
        if (!owner.empty() && scope.size() > owner.size() && scope[owner.size()] == ':' && scope.starts_with(owner))
        {
            scope.remove_prefix(owner.size() + 1);
        }
        name.append("@{", 2);
        name.append(scope);
        name.push_back(':');
        AppendUnsigned(name, k_Bits);
        name.push_back('}');
        return;
    }
    if (type.m_Element)
    {
        AppendParameterKey(name, *type.m_Element, owner);
    }
    if (type.m_Error)
    {
        AppendParameterKey(name, *type.m_Error, owner);
    }
    if (type.m_Params)
    {
        for (const auto& p : *type.m_Params)
        {
            AppendParameterKey(name, p, owner);
        }
    }
}
auto Type::MakeResult(Type value, Type error) -> Type
{
    Type result;
    result.m_Form = Form::Result;
    // result_shape registers the payloads by this name before any enclosing
    // instance is formed. Both the explicit Result<T, E> and the T fails E
    // spelling come here.
    const std::string& valueName = value.m_Name.Str();
    const std::string& errorName = error.m_Name.Str();
    std::string name;
    name.reserve(7 + valueName.size() + 1 + errorName.size() + 1);
    name.append("Result<", 7);
    name.append(valueName);
    AppendParameterKey(name, value);
    name.push_back(',');
    name.append(errorName);
    AppendParameterKey(name, error);
    name.push_back('>');
    result.m_Name = name;
    result.m_Element = std::make_shared<const Type>(std::move(value));
    result.m_Error = std::make_shared<const Type>(std::move(error));
    result.m_Traits = std::make_shared<TypeTraits>();
    result.m_Traits->m_Enumeration = true;
    return result;
}
auto Type::MakeArray(Type element, uint64_t length, std::string_view lengthText) -> Type
{
    Type result;
    result.m_Form = Form::Array;
    result.m_Length = length;
    result.m_LengthText = lengthText;
    char countBuffer[24];
    std::string_view countView;
    if (length != k_Unsized)
    {
        if (result.m_LengthText.Empty())
        {
            const auto [k_End, k_Ec] = std::to_chars(countBuffer, countBuffer + sizeof(countBuffer), length);
            countView =
                std::string_view(countBuffer, k_Ec == std::errc{} ? static_cast<size_t>(k_End - countBuffer) : 0);
        }
        else
        {
            countView = result.m_LengthText.Str();
        }
    }
    const bool k_Group = element.m_Form == Form::Optional || element.Reference() || element.m_Form == Form::Owner ||
                         element.m_Form == Form::FnPointer;
    const std::string& elemName = element.m_Name.Str();
    std::string name;
    name.reserve((k_Group ? 2 : 0) + elemName.size() + 1 + countView.size() + 1);
    if (k_Group)
    {
        name.push_back('(');
    }
    name.append(elemName);
    if (k_Group)
    {
        name.push_back(')');
    }
    name.push_back('[');
    name.append(countView);
    name.push_back(']');
    result.m_Name = name;
    result.m_Element = std::make_shared<const Type>(std::move(element));
    return result;
}
auto Type::MakeComposite(Form form, Type element) -> Type
{
    Type result;
    result.m_Form = form;
    std::string name;
    if ((form == Form::SharedReference || form == Form::MutableReference) && element.m_Form == Form::Array &&
        element.m_Length == k_Unsized)
    {
        const std::string_view k_Prefix = form == Form::SharedReference ? "Slice<" : "SliceMut<";
        const std::string& inner = element.m_Element->m_Name.Str();
        name.reserve(k_Prefix.size() + inner.size() + 1);
        name.append(k_Prefix);
        name.append(inner);
        name.push_back('>');
    }
    else if (form == Form::Optional)
    {
        const bool k_Group = element.m_Form == Form::Optional || element.m_Form == Form::ConstPointer ||
                             element.m_Form == Form::FnPointer;
        const std::string& inner = element.m_Name.Str();
        name.reserve((k_Group ? 2 : 0) + inner.size() + 1);
        if (k_Group)
        {
            name.push_back('(');
        }
        name.append(inner);
        if (k_Group)
        {
            name.push_back(')');
        }
        name.push_back('?');
    }
    else if (form == Form::Pointer || form == Form::ConstPointer)
    {
        // `T*`, `const T*`; `const` qualifies the innermost pointee (spec grammar
        // notes).
        const std::string_view k_Prefix = form == Form::ConstPointer ? "const " : "";
        const bool k_Group = element.m_Form == Form::Optional || element.Reference() || element.m_Form == Form::Owner ||
                             (form == Form::ConstPointer && element.Pointer());
        const std::string& inner = element.m_Name.Str();
        name.reserve(k_Prefix.size() + (k_Group ? 2 : 0) + inner.size() + 1);
        name.append(k_Prefix);
        if (k_Group)
        {
            name.push_back('(');
        }
        name.append(inner);
        if (k_Group)
        {
            name.push_back(')');
        }
        name.push_back('*');
    }
    else if (form == Form::SharedReference && element.m_ShareQualified)
    {
        result.m_Name = "&(" + element.m_Name + "+Share)";
    }
    else
    {
        const std::string_view k_Prefix = form == Form::SharedReference    ? "&("
                                          : form == Form::MutableReference ? "&mut ("
                                                                           : "own (";
        const std::string& inner = element.m_Name.Str();
        name.reserve(k_Prefix.size() + inner.size() + 1);
        name.append(k_Prefix);
        name.append(inner);
        name.push_back(')');
    }
    result.m_Name = name;
    result.m_Element = std::make_shared<const Type>(std::move(element));
    return result;
}
auto Type::FnAbi() const -> Agni::Abi
{
    if (!CFnPointer())
    {
        return Agni::Abi::C;
    }
    const std::string& spelled = m_Name.Str();
    const size_t k_Start = std::string_view("extern ").size();
    return Agni::ParseAbi(std::string_view(spelled).substr(k_Start, spelled.find(' ', k_Start) - k_Start))
        .value_or(Agni::Abi::C);
}
auto Type::FunctionPointer(std::vector<Type> params, Type result, bool cAbi, bool variadic, Agni::Abi abi) -> Type
{
    Type made;
    made.m_Form = Form::FnPointer;
    const std::string_view k_AbiName = cAbi ? std::string_view(Agni::AbiName(abi)) : std::string_view{};
    const bool k_HasResult = result.m_Name != "void";
    size_t nameSize = (cAbi ? 7 + k_AbiName.size() + 4 : 3) + 1; // prefix + ')'
    for (size_t i = 0; i < params.size(); ++i)
    {
        nameSize += (i != 0 ? 1 : 0) + params[i].m_Name.Size();
    }
    if (variadic)
    {
        nameSize += params.empty() ? 3 : 4;
    }
    if (k_HasResult)
    {
        nameSize += 1 + result.m_Name.Size();
    }
    std::string name;
    name.reserve(nameSize);
    if (cAbi)
    {
        name.append("extern ", 7);
        name.append(k_AbiName);
        name.append(" fn(", 4);
    }
    else
    {
        name.append("fn(", 3);
    }
    for (size_t i = 0; i < params.size(); ++i)
    {
        if (i != 0)
        {
            name.push_back(',');
        }
        name.append(params[i].m_Name.Str());
    }
    if (variadic)
    {
        name.append(params.empty() ? "..." : ",...");
    }
    name.push_back(')');
    if (k_HasResult)
    {
        name.push_back(':');
        name.append(result.m_Name.Str());
    }
    made.m_Name = name;
    made.m_Params = std::make_shared<const std::vector<Type>>(std::move(params));
    made.m_Element = std::make_shared<const Type>(std::move(result));
    return made;
}
auto Type::CVariadic() const -> bool
{
    if (!CFnPointer())
    {
        return false;
    }
    // The parameter list's own closing parenthesis (a parameter may be a fn type
    // itself).
    const std::string_view k_Spelled = m_Name.Str();
    size_t depth = 0;
    for (size_t i = k_Spelled.find(" fn(") + 3; i < k_Spelled.size(); ++i)
    {
        if (k_Spelled[i] == '(')
        {
            ++depth;
        }
        else if (k_Spelled[i] == ')' && --depth == 0)
        {
            return k_Spelled.substr(0, i).ends_with("...");
        }
    }
    return false;
}
auto Type::MapSignature(const std::function<Type(const Type&)>& map) const -> Type
{
    if (!SignatureLeaf())
    {
        return *this;
    }
    std::vector<Type> mapped;
    mapped.reserve(m_Params->size());
    for (const auto& p : *m_Params)
    {
        mapped.push_back(map(p));
    }
    Type result = m_Element ? map(*m_Element) : Type{"void"};
    if (m_Form == Form::Interface)
    {
        const std::string& spelled = m_Name.Str();
        const size_t k_Paren = spelled.find('(');
        return FnInterfaceType(spelled.substr(0, k_Paren), std::move(mapped), std::move(result), FnInterfaceTransfer());
    }
    return FunctionPointer(std::move(mapped), std::move(result), CFnPointer(), CVariadic(), FnAbi());
}
auto Type::FnInterfaceType(const std::string& kind, std::vector<Type> params, Type result, bool transfer) -> Type
{
    Type made = FunctionPointer(std::move(params), std::move(result));
    made.m_Form = Form::Interface;
    const std::string_view k_Sig = std::string_view(made.m_Name.Str()).substr(2);
    const std::string_view k_Suffix = transfer ? std::string_view("+Transfer") : std::string_view{};
    std::string name;
    name.reserve(kind.size() + k_Sig.size() + k_Suffix.size());
    name.append(kind);
    name.append(k_Sig);
    name.append(k_Suffix);
    made.m_Name = name; // `fn(..)` -> `Fn(..)`
    return made;
}
auto Type::Tuple(std::vector<Type> elements) -> Type
{
    Type made;
    made.m_Form = Form::Tuple;
    size_t nameSize = 2; // '(' + ')'
    for (size_t i = 0; i < elements.size(); ++i)
    {
        nameSize += (i != 0 ? 2 : 0) + elements[i].m_Name.Size();
    }
    std::string name;
    name.reserve(nameSize);
    name.push_back('(');
    for (size_t i = 0; i < elements.size(); ++i)
    {
        if (i != 0)
        {
            name.append(", ", 2);
        }
        name.append(elements[i].m_Name.Str());
    }
    name.push_back(')');
    made.m_Name = name;
    made.m_Params = std::make_shared<const std::vector<Type>>(std::move(elements));
    return made;
}
// Hot in lowering (every IR type query): dispatch on the length first, then
// compare against fixed-length views, instead of a chain of strlen + compare
// calls.
auto Type::Bits() const -> int
{
    using namespace std::string_view_literals;
    const std::string_view k_N = m_Name.Str();
    switch (k_N.size())
    {
    case 2:
        return k_N == "i8"sv || k_N == "u8"sv ? 8 : 0;
    case 3:
        if (k_N == "i16"sv || k_N == "u16"sv || k_N == "f16"sv)
        {
            return 16;
        }
        if (k_N == "i32"sv || k_N == "u32"sv || k_N == "f32"sv)
        {
            return 32;
        }
        return k_N == "i64"sv || k_N == "u64"sv || k_N == "f64"sv ? 64 : 0;
    case 4:
        if (k_N == "i128"sv || k_N == "u128"sv)
        {
            return 128;
        }
        if (k_N == "char"sv)
        {
            return 32;
        }
        if (k_N == "bf16"sv)
        {
            return 16;
        }
        return k_N == "bool"sv ? 1 : 0;
    case 5:
        return k_N == "isize"sv || k_N == "usize"sv ? 64 : 0;
    default:
        return 0;
    }
}

} // namespace Agni
