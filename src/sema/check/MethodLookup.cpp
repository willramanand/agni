#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace Agni
{

namespace
{
constexpr size_t k_MaxParentExpansionDepth = 32;

auto IsCanonicalTupleIndex(std::string_view name) -> std::optional<size_t>
{
    if (name.empty() || (name.size() > 1 && name[0] == '0'))
    {
        return std::nullopt;
    }
    size_t idx = 0;
    for (const char k_Ch : name)
    {
        const auto k_C = static_cast<unsigned char>(k_Ch);
        if (k_C < '0' || k_C > '9')
        {
            return std::nullopt;
        }
        const size_t k_Digit = static_cast<size_t>(k_C - '0');
        if (idx > (std::numeric_limits<size_t>::max() - k_Digit) / 10)
        {
            return std::nullopt;
        }
        idx = idx * 10 + k_Digit;
    }
    return idx;
}

struct ExpandedAssocBound
{
    Unit* m_Owner = nullptr;
    const Interface* m_Interface = nullptr;
    std::vector<Type> m_Args;
    std::string m_Key;
    size_t m_Depth = 0;
};

auto FindInterfaceUnitForLookup(const Program& program, const Interface* interface) -> Unit*
{
    if (!interface)
    {
        return nullptr;
    }
    for (const auto& u : program.m_Units)
    {
        if (u->m_Module.m_Name == interface->m_ModuleName)
        {
            return u.get();
        }
    }
    return nullptr;
}

auto TypeMentionsSelf(const Program& program, const Type& t) -> bool
{
    if ((t.m_Form == Type::Form::Named || t.m_Form == Type::Form::Parameter) && t.m_Name == "Self" && !t.m_Args)
    {
        return true;
    }
    if (t.m_Form == Type::Form::Named)
    {
        if (t.m_Args)
        {
            return std::ranges::any_of(*t.m_Args,
                                       [&](const TypeArgument& a)
                                       {
                                           return TypeMentionsSelf(program, a.m_Type);
                                       });
        }
        if (const auto k_S = program.m_Structures->find(t.m_Name);
            k_S != program.m_Structures->end() && k_S->second->m_InstanceOf)
        {
            return std::ranges::any_of(k_S->second->m_InstanceArgs,
                                       [&](const Type& a)
                                       {
                                           return TypeMentionsSelf(program, a);
                                       });
        }
        if (const auto k_E = program.m_Enumerations->find(t.m_Name);
            k_E != program.m_Enumerations->end() && k_E->second->m_InstanceOf)
        {
            return std::ranges::any_of(k_E->second->m_InstanceArgs,
                                       [&](const Type& a)
                                       {
                                           return TypeMentionsSelf(program, a);
                                       });
        }
        return false;
    }
    return (t.m_Element && TypeMentionsSelf(program, *t.m_Element)) ||
           (t.m_Error && TypeMentionsSelf(program, *t.m_Error)) ||
           (t.m_Params && std::ranges::any_of(*t.m_Params,
                                              [&](const Type& tp)
                                              {
                                                  return TypeMentionsSelf(program, tp);
                                              }));
}

auto SubstituteSelfInType(Program& program, const Type& t, const Type& selfType) -> Type
{
    if (!TypeMentionsSelf(program, t))
    {
        return t;
    }
    if ((t.m_Form == Type::Form::Named || t.m_Form == Type::Form::Parameter) && t.m_Name == "Self" && !t.m_Args)
    {
        return selfType;
    }
    if (t.m_Form == Type::Form::Named)
    {
        if (t.m_Args && !t.m_Args->empty())
        {
            std::vector<TypeArgument> newArgs;
            newArgs.reserve(t.m_Args->size());
            for (const auto& a : *t.m_Args)
            {
                newArgs.push_back(
                    TypeArgument{SubstituteSelfInType(program, a.m_Type, selfType), a.m_Value, a.m_Span, a.m_Resolved});
            }
            Type copy = t;
            copy.m_Args = std::make_shared<TypeArguments>(std::move(newArgs));
            return copy;
        }
        return SubstituteInstanceType(program, t,
                                      [&](const Type& arg)
                                      {
                                          return SubstituteSelfInType(program, arg, selfType);
                                      });
    }
    if (t.m_Form == Type::Form::Tuple && t.m_Params)
    {
        std::vector<Type> elems;
        elems.reserve(t.m_Params->size());
        bool changed = false;
        for (const auto& elem : *t.m_Params)
        {
            Type mapped = SubstituteSelfInType(program, elem, selfType);
            if (mapped != elem)
            {
                changed = true;
            }
            elems.push_back(std::move(mapped));
        }
        return changed ? Type::Tuple(std::move(elems)) : t;
    }
    if (t.SignatureLeaf())
    {
        return t.MapSignature(
            [&](const Type& tp)
            {
                return SubstituteSelfInType(program, tp, selfType);
            });
    }
    if (!t.m_Element)
    {
        return t;
    }
    Type element = SubstituteSelfInType(program, *t.m_Element, selfType);
    if (t.m_Form == Type::Form::Result && t.m_Error)
    {
        return Type::Result(std::move(element), SubstituteSelfInType(program, *t.m_Error, selfType));
    }
    if (t.m_Form == Type::Form::Array)
    {
        return RebuildArrayType(std::move(element), t);
    }
    return Type::Compose(t.m_Form, std::move(element));
}

auto SubstituteAssocArg(Program& program, const Interface& child, const std::vector<Type>& childArgs, const Type& t,
                        const Type& selfType) -> Type
{
    Type withSelf = SubstituteSelfInType(program, t, selfType);
    if (child.m_Generics.empty())
    {
        return withSelf;
    }
    std::vector<Type> fullArgs = childArgs;
    for (size_t i = fullArgs.size(); i < child.m_Generics.size(); ++i)
    {
        const auto& def = child.m_Generics[i].m_DefaultType;
        if (!def)
        {
            break;
        }
        fullArgs.push_back(SubstituteSelfInType(program, *def, selfType));
    }
    if (fullArgs.empty())
    {
        return withSelf;
    }
    return SubstituteTypeParams(program, child.m_Generics, fullArgs, withSelf);
}

auto ExpandParamBounds(Program& program, const GenericParam& param) -> std::vector<ExpandedAssocBound>
{
    std::vector<ExpandedAssocBound> expanded;
    static const std::vector<Type> k_EmptyArgs;
    for (size_t j = 0; j < param.m_Interfaces.size(); ++j)
    {
        const auto& [k_UnitOf, k_Interface] = param.m_Interfaces[j];
        if (!k_Interface || k_Interface->m_Poisoned)
        {
            continue;
        }
        const auto& args = j < param.m_InterfaceArgs.size() ? param.m_InterfaceArgs[j] : k_EmptyArgs;
        const std::string k_Key = BoundArgumentsText(*k_Interface, args, param.m_Type);
        const bool k_Seen = std::ranges::any_of(expanded,
                                                [&](const ExpandedAssocBound& e)
                                                {
                                                    return e.m_Interface == k_Interface && e.m_Key == k_Key;
                                                });
        if (!k_Seen)
        {
            expanded.push_back(
                {k_UnitOf ? k_UnitOf : FindInterfaceUnitForLookup(program, k_Interface), k_Interface, args, k_Key, 0});
        }
    }
    for (size_t cursor = 0; cursor < expanded.size(); ++cursor)
    {
        const Interface* current = expanded[cursor].m_Interface;
        const size_t k_Depth = expanded[cursor].m_Depth;
        if (!current || current->m_Poisoned || k_Depth >= k_MaxParentExpansionDepth)
        {
            continue;
        }
        const std::vector<Type> k_CurrentArgs = expanded[cursor].m_Args;
        for (const auto& parent : current->m_Parents)
        {
            if (!parent.m_Resolved || parent.m_Resolved->m_Poisoned)
            {
                continue;
            }
            std::vector<Type> parentArgs;
            parentArgs.reserve(parent.m_Args.size());
            for (const auto& arg : parent.m_Args)
            {
                parentArgs.push_back(SubstituteAssocArg(program, *current, k_CurrentArgs, arg, param.m_Type));
            }
            const std::string k_ParentKey = BoundArgumentsText(*parent.m_Resolved, parentArgs, param.m_Type);
            const bool k_Seen =
                std::ranges::any_of(expanded,
                                    [&](const ExpandedAssocBound& e)
                                    {
                                        return e.m_Interface == parent.m_Resolved && e.m_Key == k_ParentKey;
                                    });
            if (!k_Seen)
            {
                expanded.push_back({FindInterfaceUnitForLookup(program, parent.m_Resolved), parent.m_Resolved,
                                    std::move(parentArgs), k_ParentKey, k_Depth + 1});
            }
        }
    }
    return expanded;
}
} // namespace

// These shortcuts take one unqualified type and a member. The parser keeps
// both separators as dots in text, but `::` always requires module lookup.
auto Checker::SimpleTypeMemberCall(const Expr& e) -> bool
{
    return e.m_Kind == Expr::Kind::Call && e.m_ModuleSegments == 0;
}
auto Checker::CharFromU32(const Expr& e) const -> bool
{
    const bool k_Beta = m_Module.m_LanguageMode == LanguageMode::Beta2026;
    const bool k_Call =
        e.m_Kind == Expr::Kind::Call &&
        (k_Beta ? (e.m_TypeLevelPath ? e.m_ModuleSegments == 1 : e.m_ModuleSegments == 0) : e.m_ModuleSegments == 0);
    return k_Call && e.m_Text == "char.from_u32" && !m_Scopes.HasLocalRoot(e.m_Text);
}
// D687 (H2.5, was D556 std-only): `StringView.from_utf8_unchecked(bytes)` is an ordinary
// unsafe operation (history.md#raw-memory list item 9) wherever `StringView` names the std
// type: imported (any alias) or, inside the shipped std, by its bare name.
auto Checker::RetypePrimitive(const Expr& e) const -> bool
{
    constexpr std::string_view k_Member = ".from_utf8_unchecked";
    const bool k_Beta = m_Module.m_LanguageMode == LanguageMode::Beta2026;
    const bool k_Call =
        e.m_Kind == Expr::Kind::Call &&
        (k_Beta ? (e.m_TypeLevelPath ? e.m_ModuleSegments == 1 : e.m_ModuleSegments == 0) : e.m_ModuleSegments == 0);
    if (!k_Call || e.m_TypeArgs || e.m_OwnerTypeArgs || !e.m_Text.ends_with(k_Member) ||
        m_Scopes.HasLocalRoot(e.m_Text))
    {
        return false;
    }
    const auto k_Root = e.m_Text.substr(0, e.m_Text.size() - k_Member.size());
    if (const auto k_Found = m_Unit.m_BuiltinTypes.find(k_Root); k_Found != m_Unit.m_BuiltinTypes.end())
    {
        return k_Found->second == LangItem::StringView && m_Program.LangStruct(k_Found->second);
    }
    const auto* view = m_Program.LangStruct(LangItem::StringView);
    return m_Unit.m_ShippedStd && view && k_Root == view->m_Name;
}
// H2.2c (D573): `Slice.from_raw_parts(..)` / `SliceMut.from_raw_parts_mut(..)`; DF.3c
// (D772): the split anchor `SliceMut.from_raw_parts_split(anchor, ..)`.
// RF1.j (F-016): `Slice<u8>.from_raw_parts(..)` writes the element type on the type.
auto Checker::RawViewCall(const Expr& e) const -> bool
{
    const bool k_Beta = m_Module.m_LanguageMode == LanguageMode::Beta2026;
    const bool k_Call =
        e.m_Kind == Expr::Kind::Call &&
        (k_Beta ? (e.m_TypeLevelPath ? (e.m_ModuleSegments == 1 || (e.m_TypeArgsOnType && e.m_ModuleSegments == 0))
                                     : e.m_ModuleSegments == 0)
                : e.m_ModuleSegments == 0);
    return k_Call && (!e.m_TypeArgs || e.m_TypeArgsOnType) && !e.m_OwnerTypeArgs &&
           (e.m_Text == "Slice.from_raw_parts" || e.m_Text == "SliceMut.from_raw_parts_mut" ||
            e.m_Text == "SliceMut.from_raw_parts_split") &&
           !m_Scopes.HasLocalRoot(e.m_Text);
}
void Checker::ExpandName(E& e)
{
    if (e->m_Kind != Expr::Kind::Name || e->m_Text.find('.') == std::string::npos || !m_Scopes.HasLocalRoot(e->m_Text))
    {
        return;
    }
    const auto k_Text = e->m_Text;
    const auto k_Span = e->m_Span;
    size_t dot = k_Text.find('.');
    auto base = MakeExpr();
    base->m_Kind = Expr::Kind::Name;
    base->m_Text = k_Text.substr(0, dot);
    base->m_Span = k_Span;
    while (dot != std::string::npos)
    {
        const size_t k_Start = dot + 1;
        dot = k_Text.find('.', k_Start);
        auto member = MakeExpr();
        member->m_Kind = Expr::Kind::Member;
        member->m_Text = k_Text.substr(k_Start, dot - k_Start);
        member->m_Span = k_Span;
        member->m_Args.push_back(std::move(base));
        base = std::move(member);
    }
    e = std::move(base);
}
// R4c c5 (D472): `Pair<u8, u64> { .. }` / `new Pair<..> { .. }` (args on a struct
// literal) and `Opt<u8>.some { .. }` / `Opt<u8>.none` (args on a generic enum's variant
// path) name instances; other args on a type (`Pair<u8>.make()`) wait for slice 2.
// A struct literal's written type: its args (`Pair<u8, u64> { .. }`), or for a bare
// generic name the expected instance of that template (`let p: Pair<u8, u64> = Pair {..}`).
// c5 slice 7 (D485): a bare generic literal (`Pair { a: 1u8, b: 2 }`) with no expected
// instance infers the template's params from its field values like a generic call infers
// from its args: a value that tells its type (name, borrow, typed literal) without being
// checked binds first, anything else is checked alone (`2` -> i32) and coerced after.
// `checked` marks the args already checked. Templates with const params need args.
// `Opt.some { .. }` naming a generic enum template bare (no `Opt<u8>.some`).
auto Checker::BareGenericVariant(const Expr& e) -> const Enumeration*
{
    const auto k_Dot = e.m_Text.find_last_of('.');
    if (k_Dot == std::string::npos || k_Dot == 0 || (e.m_TypeArgs && e.m_TypeArgsOnType))
    {
        return nullptr;
    }
    Module* owner = nullptr;
    return FindTemplate(m_Program, m_Unit, e.m_Text.substr(0, k_Dot), &owner).second;
}
auto Checker::InferLiteral(E& e, const std::optional<Type>& expected, std::vector<bool>& checked) -> std::optional<Type>
{
    if (e->m_TypeArgs || e->m_Text.empty() || e->m_Args.empty())
    {
        return {};
    }
    Module* owner = nullptr;
    // A variant payload `Opt.some { v: .. }` infers the enum's instance the same way.
    const Enumeration* variantOf = nullptr;
    const std::vector<Field>* fields = nullptr;
    std::string templateName = e->m_Text;
    if (const auto k_Dot = e->m_Text.find_last_of('.'); k_Dot != std::string::npos && k_Dot != 0)
    {
        if (const auto* en = FindTemplate(m_Program, m_Unit, e->m_Text.substr(0, k_Dot), &owner).second)
        {
            for (const auto& v : en->m_Variants)
            {
                if (v.m_Name == e->m_Text.substr(k_Dot + 1))
                {
                    variantOf = en;
                    fields = &v.m_Fields;
                    templateName = e->m_Text.substr(0, k_Dot);
                }
            }
        }
    }
    const Structure* generic = variantOf ? nullptr : FindTemplate(m_Program, m_Unit, e->m_Text, &owner).first;
    // A re-export in an incomplete std::ops overlay cannot redirect range syntax.
    if (e->m_Text == k_RangeAlias || e->m_Text == k_InclusiveRangeAlias)
    {
        const auto k_Role = e->m_Text == k_RangeAlias ? LangItem::Range : LangItem::RangeInclusive;
        if (!m_Program.IsLangItem(k_Role, generic))
        {
            FailNonthrowing(m_S, "E0801",
                            "missing shipped lang item '" + std::string(LangItemSpec(k_Role).Name()) + "'", e->m_Span);
            return {};
        }
    }
    if (!generic && !variantOf)
    {
        return {};
    }
    if (generic)
    {
        fields = &generic->m_Fields;
    }
    if (expected)
    {
        const void* of = nullptr;
        if (const auto k_Found = m_Program.m_Structures->find(expected->m_Name);
            k_Found != m_Program.m_Structures->end())
        {
            of = k_Found->second->m_InstanceOf;
        }
        else if (const auto k_En = m_Program.m_Enumerations->find(expected->m_Name);
                 k_En != m_Program.m_Enumerations->end())
        {
            of = k_En->second->m_InstanceOf;
        }
        if (of && (of == generic || of == variantOf))
        {
            return {};
        }
    }
    const auto& generics = generic ? generic->m_Generics : variantOf->m_Generics;
    for (const auto& p : generics)
    {
        if (p.m_ConstType)
        {
            return {};
        }
    }
    Function shape;
    shape.m_Generics = generics;
    Bindings bound(shape.m_Generics.size());
    checked.assign(e->m_Args.size(), false);
    const auto k_PatternOf = [&](size_t i) -> const Type*
    {
        for (const auto& f : *fields)
        {
            if (f.m_Name == e->m_FieldNames[i])
            {
                return &f.m_Type;
            }
        }
        return nullptr;
    };
    for (size_t i = 0; i < e->m_Args.size(); ++i)
    {
        const Type* pattern = k_PatternOf(i);
        if (!pattern || !MentionsUnbound(shape, *pattern, bound))
        {
            continue;
        }
        Bindings trial = bound;
        std::optional<Type> told;
        {
            const bool k_Outer = m_InferHint;
            m_InferHint = true;
            told = Hint(e->m_Args[i]);
            m_InferHint = k_Outer;
            if (Aborted())
            {
                return {};
            }
        }
        if (told && Unify(shape, *pattern, *told, trial))
        {
            bound = std::move(trial);
        }
        if (Aborted())
        {
            return {};
        }
        if (!MentionsUnbound(shape, *pattern, bound))
        {
            continue;
        }
        Expression(e->m_Args[i]);
        if (Aborted())
        {
            return {};
        }
        checked[i] = true;
        const bool k_Unified = Unify(shape, *pattern, e->m_Args[i]->m_Type, bound);
        if (Aborted())
        {
            return {};
        }
        if (!k_Unified)
        {
            FailNonthrowing(m_S, "E0102",
                            "field '" + e->m_FieldNames[i] + "' of '" + e->m_Text + "' is " +
                                DisplayType(e->m_Args[i]->m_Type) + ", which does not fit " + DisplayType(*pattern),
                            e->m_Args[i]->m_Span);
            return {};
        }
    }
    std::vector<Type> args;
    for (size_t i = 0; i < bound.size(); ++i)
    {
        const auto& slot = bound[i];
        if (!slot)
        {
            std::string message = "cannot infer type parameter '" + shape.m_Generics[i].m_Name + "' of '" +
                                  templateName + "' from its fields; write ";
            message += templateName;
            message += "<..>";
            message += e->m_Text.substr(templateName.size());
            message += " { .. }";
            FailNonthrowing(m_S, "E0102", message, e->m_Span);
            return {};
        }
        const Type& boundType = *slot;
        if (!shape.m_Generics[i].m_Ref && !shape.m_Generics[i].m_OwnedBound && !shape.m_Generics[i].m_FnSignature &&
            StoresBorrow(boundType))
        {
            RejectBorrowedArgument(m_Program, m_S, e->m_Span, generics[i], boundType, templateName,
                                   BoundOwner(m_Program, generics), false);
            return {};
        }
        if (!shape.m_Generics[i].m_Ref && shape.m_Generics[i].m_FnSignature && shape.m_Generics[i].m_TransferBound &&
            StoresBorrow(boundType))
        {
            auto diagnostic = DiagnosticRules::Error(
                m_S, DiagnosticRules::k_BorrowTransferCapture, e->m_Span,
                "closure for '" + shape.m_Generics[i].m_Name + "' in '" + templateName +
                    "' borrows its captures, but a Transfer closure may outlive this frame "
                    "(move them in with `fn [move x, ..]`)",
                "pass-closure", "Pass a closure whose captures own their data for the lifetime of the task.");
            if (diagnostic.m_Facts)
            {
                diagnostic.m_Facts->m_Place = shape.m_Generics[i].m_Name;
            }
            RecordStop(m_S, std::move(diagnostic));
            return {};
        }
        args.push_back(boundType);
    }
    Type result = InstantiateType(m_Program, generic, variantOf, std::move(args), &m_Unit, e->m_Span);
    if (Aborted())
    {
        return {};
    }
    return result;
}
auto Checker::LiteralType(const Expr& e, const std::optional<Type>& expected) -> Type
{
    Type written{e.m_Text};
    if (e.m_TypeArgs && !e.m_TypeArgsOnType)
    {
        written.m_Args = e.m_TypeArgs;
        return ResolveType(m_Program, m_Unit, written, e.m_Span);
    }
    Module* owner = nullptr;
    if (const auto* generic = FindTemplate(m_Program, m_Unit, e.m_Text, &owner).first; generic && expected)
    {
        if (const auto k_Found = m_Program.m_Structures->find(expected->m_Name);
            k_Found != m_Program.m_Structures->end() && k_Found->second->m_InstanceOf == generic)
        {
            return *expected;
        }
    }
    return ResolveType(m_Program, m_Unit, written, e.m_Span);
}
auto Checker::TemplatePath(const Expr& e) -> bool
{
    if (e.m_Kind != Expr::Kind::Name && e.m_Kind != Expr::Kind::Initializer)
    {
        return false;
    }
    Module* owner = nullptr;
    // D477: a generic alias names its target's instance in a literal / variant path
    // (`Twin<u8> { .. }`, `OptA<u8>.some { .. }`); what it expands to is checked there.
    if (!e.m_TypeArgsOnType)
    {
        return e.m_Kind == Expr::Kind::Initializer && (FindTemplate(m_Program, m_Unit, e.m_Text, &owner).first ||
                                                       FindGenericAlias(m_Program, m_Unit, e.m_Text, &owner));
    }
    const auto k_Dot = e.m_Text.find_last_of('.');
    return k_Dot != std::string::npos && k_Dot != 0 &&
           (FindTemplate(m_Program, m_Unit, e.m_Text.substr(0, k_Dot), &owner).second ||
            FindGenericAlias(m_Program, m_Unit, e.m_Text.substr(0, k_Dot), &owner));
}
// c5 slice 6 (D483): `Twin<u8>.make()` through a generic alias calls the target template's
// method on the expanded instance (`Pair<u8, u8>.make()`). An alias whose target template
// lives in another module keeps E0901.
// The text naming `name` of module `module_name` from this unit (own module, an imported
// symbol, or an imported module's alias), or "" when it has none.
auto Checker::SpellingFromUnit(const std::string& moduleName, const std::string& name) -> std::string
{
    if (moduleName == m_Module.m_Name)
    {
        return name;
    }
    if (const auto* symbol = FindImportedSymbol(m_Unit, name);
        symbol && symbol->m_Name == name && m_Program.m_Units[symbol->m_Unit]->m_Module.m_Name == moduleName)
    {
        return name;
    }
    for (const auto& [k_Alias, k_Index] : m_Unit.m_Imports)
    {
        if (m_Program.m_Units[k_Index]->m_Module.m_Name == moduleName)
        {
            std::string spelled = k_Alias;
            spelled += '.';
            spelled += name;
            return spelled;
        }
    }
    // F-031: reached through an alias only (neither the target nor its module imported).
    for (size_t index = 0; index < m_Program.m_Units.size(); ++index)
    {
        if (m_Program.m_Units[index]->m_Module.m_Name == moduleName)
        {
            return HiddenUnitPrefix(index) + '.' + name;
        }
    }
    return {};
}
// D476 + RF2.d.2 (F-031): `Alias<A>.m()` / `Alias.m()` through a type alias calls the
// target's method: the text becomes the target's template (`Flags.empty`) and its args
// move onto the type, as if written `Flags<Feature>.empty()`.
void Checker::AliasOwnerCall(const E& e)
{
    const bool k_HasOwnerArgs = e->m_OwnerTypeArgs != nullptr;
    const bool k_Beta = m_Module.m_LanguageMode == LanguageMode::Beta2026;
    const bool k_HasMemberArgsOnly = !k_HasOwnerArgs && e->m_TypeArgs && !e->m_TypeArgsOnType;
    if (e->m_Kind != Expr::Kind::Call || (k_HasMemberArgsOnly && !k_Beta))
    {
        return;
    }
    const auto k_Dot = e->m_Text.find_last_of('.');
    if (k_Dot == std::string::npos || k_Dot == 0)
    {
        return;
    }
    const auto k_Head = e->m_Text.substr(0, e->m_Text.find('.'));
    for (auto i = m_Scopes.ReverseBegin(); i != m_Scopes.ReverseEnd(); ++i)
    {
        if (i->contains(k_Head))
        {
            return; // a local value, not a type
        }
    }
    const auto k_AliasArgs = k_HasOwnerArgs ? e->m_OwnerTypeArgs : (k_HasMemberArgsOnly ? nullptr : e->m_TypeArgs);
    Module* owner = nullptr;
    const TypeAlias* alias = FindGenericAlias(m_Program, m_Unit, e->m_Text.substr(0, k_Dot), &owner, !k_AliasArgs);
    if (!alias || !owner || (alias->m_Generics.empty() != !k_AliasArgs))
    {
        return;
    }
    Type written{e->m_Text.substr(0, k_Dot)};
    written.m_Args = k_AliasArgs;
    const Type k_Instance = ResolveLocalType(m_Program, m_Unit, m_Scopes, written, e->m_Span);
    if (Aborted())
    {
        return;
    }
    if (!k_AliasArgs)
    {
        const std::string* name = nullptr;
        const std::string* moduleName = nullptr;
        const std::vector<Type>* args = nullptr;
        if (const auto k_St = m_Program.m_Structures->find(k_Instance.m_Name); k_St != m_Program.m_Structures->end())
        {
            const auto* own = k_St->second->m_InstanceOf ? k_St->second->m_InstanceOf : k_St->second;
            name = &own->m_Name;
            moduleName = &own->m_ModuleName;
            args = k_St->second->m_InstanceOf ? &k_St->second->m_InstanceArgs : nullptr;
        }
        else if (const auto k_En = m_Program.m_Enumerations->find(k_Instance.m_Name);
                 k_En != m_Program.m_Enumerations->end())
        {
            const auto* own = k_En->second->m_InstanceOf ? k_En->second->m_InstanceOf : k_En->second;
            name = &own->m_Name;
            moduleName = &own->m_ModuleName;
            args = k_En->second->m_InstanceOf ? &k_En->second->m_InstanceArgs : nullptr;
        }
        if (!name)
        {
            return;
        }
        const auto k_Spelled = SpellingFromUnit(*moduleName, *name);
        if (k_Spelled.empty())
        {
            return;
        }
        e->m_Text = k_Spelled + e->m_Text.substr(k_Dot);
        if (k_Beta && e->m_TypeLevelPath)
        {
            e->m_ModuleSegments = static_cast<size_t>(std::ranges::count(e->m_Text, '.'));
        }
        else if (HiddenUnitIndex(k_Spelled.substr(0, k_Spelled.find('.'))))
        {
            e->m_ModuleSegments = 1; // the hidden prefix is the module path
        }
        if (args)
        {
            auto rewritten = std::make_shared<TypeArguments>();
            for (const auto& a : *args)
            {
                rewritten->push_back(TypeArgument{a, nullptr, e->m_Span, true});
            }
            if (k_HasMemberArgsOnly)
            {
                e->m_OwnerTypeArgs = std::move(rewritten);
            }
            else
            {
                e->m_TypeArgs = std::move(rewritten);
                e->m_TypeArgsOnType = true;
            }
        }
        return;
    }
    const std::string* name = nullptr;
    const std::string* moduleName = nullptr;
    const std::vector<Type>* args = nullptr;
    if (const auto k_St = m_Program.m_Structures->find(k_Instance.m_Name);
        k_St != m_Program.m_Structures->end() && k_St->second->m_InstanceOf)
    {
        name = &k_St->second->m_InstanceOf->m_Name;
        moduleName = &k_St->second->m_InstanceOf->m_ModuleName;
        args = &k_St->second->m_InstanceArgs;
    }
    else if (const auto k_En = m_Program.m_Enumerations->find(k_Instance.m_Name);
             k_En != m_Program.m_Enumerations->end() && k_En->second->m_InstanceOf)
    {
        name = &k_En->second->m_InstanceOf->m_Name;
        moduleName = &k_En->second->m_InstanceOf->m_ModuleName;
        args = &k_En->second->m_InstanceArgs;
    }
    if (!name || *moduleName != owner->m_Name)
    {
        return;
    }
    const auto k_Start = k_Dot > 1 ? e->m_Text.rfind('.', k_Dot - 1) : std::string::npos;
    const auto k_Prefix = k_Start == std::string::npos ? std::string() : e->m_Text.substr(0, k_Start + 1);
    e->m_Text = k_Prefix + *name + e->m_Text.substr(k_Dot);
    auto rewritten = std::make_shared<TypeArguments>();
    for (const auto& a : *args)
    {
        rewritten->push_back(TypeArgument{a, nullptr, e->m_Span, true});
    }
    if (k_HasOwnerArgs)
    {
        e->m_OwnerTypeArgs = std::move(rewritten);
    }
    else
    {
        e->m_TypeArgs = std::move(rewritten);
    }
}
// IS1 A6 slice 2 (D720): `Vec3.Mul<f32>.mul(v, x)` calls the qualified member declared as
// `Vec3.Mul<f32>.mul` (the parser leaves `Vec3.Mul.mul` with the args on the type; a
// non-generic qualifier `Sq.Score.score(s)` is already its key). The written spelling must
// match the declaration's (D719); anything else keeps the generic-call path.
// D726: `m::Vec3.Mul<f32>.mul`, `Vec3.Mul<F>.mul` (module path, import alias, type
// alias): the qualified member of this module or an import whose owner and qualifier
// read the same once canonical. Returns the callee text find_function reads (the key,
// behind the import's alias when foreign), or "" (the generic-call path).
// is1-a7b review: the caller's reading of the qualifier wins; the owner's module reads it
// only when the caller names no interface by it (a local `interface Mul` shadows). Members
// of one canonical owner + qualifier in two modules -> E0416.
auto Checker::ResolvedQualifiedCall(const std::string& ownerText, const Type& qualifier, const std::string& method,
                                    Span span) -> std::string
{
    const auto k_Owner = SpellingKey(m_Program, m_Unit, Type{ownerText});
    if (!k_Owner)
    {
        return {};
    }
    const auto k_Wanted = SpellingKey(m_Program, m_Unit, qualifier);
    const bool k_CallerInterface = [&]
    {
        const std::string k_Name = qualifier.m_Name.Str();
        const Module* home = &m_Unit.m_Module;
        std::string local = k_Name;
        if (auto member = FindModuleMember(m_Program, m_Unit, k_Name))
        {
            home = member->first;
            local = member->second;
        }
        return std::ranges::any_of(home->m_Interfaces,
                                   [&](const auto& i)
                                   {
                                       return i.m_Name == local;
                                   });
    }();
    // The qualifier may name an interface only the owner's module sees
    // (`m::Vec3.Mul<m::Vec3>`): its name read there, its args here.
    std::optional<std::string> wantedThere;
    if (auto member = k_CallerInterface ? std::nullopt : FindModuleMember(m_Program, m_Unit, ownerText))
    {
        Unit* there = FindDeclaringUnit(m_Program, *member->first);
        auto name = there ? SpellingKey(m_Program, *there, Type{qualifier.m_Name.Str()}) : std::nullopt;
        auto args = SpellingKey(m_Program, m_Unit, qualifier);
        const auto k_Open = args ? args->find('<') : std::string::npos;
        if (name && args)
        {
            wantedThere = *name + (k_Open == std::string::npos ? "" : args->substr(k_Open));
        }
    }
    const auto k_Search = [&](Unit& u, const std::string& prefix) -> std::string
    {
        for (const auto& f : u.m_Module.m_Functions)
        {
            if (!f.m_ConformanceQualifier || f.m_Poisoned)
            {
                continue;
            }
            const auto k_Dot = f.m_Name.rfind('.');
            if (k_Dot == std::string::npos || f.m_Name.substr(k_Dot + 1) != method ||
                SpellingKey(m_Program, u, Type{f.m_Name.substr(0, k_Dot)}) != k_Owner)
            {
                continue;
            }
            const auto k_Q = SpellingKey(m_Program, u, *f.m_ConformanceQualifier);
            if (k_Q && (k_Q == k_Wanted || (wantedThere && k_Q == wantedThere)))
            {
                return prefix + QualifiedMemberName(f);
            }
        }
        return {};
    };
    std::vector<std::pair<std::string, std::string>> hits; // (callee text, module)
    if (auto found = k_Search(m_Unit, ""); !found.empty())
    {
        hits.emplace_back(std::move(found), m_Unit.m_Module.m_Name);
    }
    for (const auto& [k_Alias, k_Index] : m_Unit.m_Imports)
    {
        Unit& there = *m_Program.m_Units[k_Index];
        if (auto found = k_Search(there, k_Alias + '.'); !found.empty())
        {
            if (std::ranges::none_of(hits,
                                     [&](const auto& h)
                                     {
                                         return h.second == there.m_Module.m_Name;
                                     }))
            {
                hits.emplace_back(std::move(found), there.m_Module.m_Name);
            }
        }
    }
    if (hits.size() > 1)
    {
        std::string modules;
        for (const auto& h : hits)
        {
            modules += (modules.empty() ? "" : " and ") + ("module " + h.second);
        }
        FailNonthrowing(m_S, "E0416",
                        "method '" + method + "' of " + ownerText + " is ambiguous between conformances; members in " +
                            modules,
                        span);
        return {};
    }
    return hits.empty() ? std::string() : hits[0].first;
}
void Checker::QualifiedMemberCall(const E& e)
{
    const bool k_HasOwnerArgs = e->m_OwnerTypeArgs != nullptr;
    if (e->m_Kind != Expr::Kind::Call || (!k_HasOwnerArgs && (!e->m_TypeArgs || !e->m_TypeArgsOnType)))
    {
        return;
    }
    const auto k_Last = e->m_Text.rfind('.');
    if (k_Last == std::string::npos || k_Last == 0)
    {
        return;
    }
    const auto k_Mid = e->m_Text.rfind('.', k_Last - 1);
    if (k_Mid == std::string::npos || k_Mid == 0)
    {
        return;
    }
    Type qualifier{e->m_Text.substr(k_Mid + 1, k_Last - k_Mid - 1)};
    qualifier.m_Args = k_HasOwnerArgs ? e->m_OwnerTypeArgs : e->m_TypeArgs;
    auto key = e->m_Text.substr(0, k_Mid + 1) + QualifierText(qualifier) + e->m_Text.substr(k_Last);
    if (!m_Functions.contains(key))
    {
        key = ResolvedQualifiedCall(e->m_Text.substr(0, k_Mid), qualifier, e->m_Text.substr(k_Last + 1), e->m_Span);
        if (Aborted() || key.empty())
        {
            return;
        }
    }
    e->m_Text = std::move(key);
    if (k_HasOwnerArgs)
    {
        e->m_OwnerTypeArgs = nullptr;
    }
    else
    {
        e->m_TypeArgs = nullptr;
        e->m_TypeArgsOnType = false;
    }
}
// H4.3: `m::S.rest` / `m::S.rest(..)` with `S` another module's static -> a member /
// method chain on the place `m::S` (a qualified constant's members stay a value path).
void Checker::StaticPath(Expr& e)
{
    if ((e.m_Kind != Expr::Kind::Name && e.m_Kind != Expr::Kind::Call) || e.m_ModuleSegments == 0)
    {
        return;
    }
    size_t boundary = e.m_Text.find('.');
    for (size_t i = 1; i < e.m_ModuleSegments && boundary != std::string::npos; ++i)
    {
        boundary = e.m_Text.find('.', boundary + 1);
    }
    const auto k_MemberEnd = boundary == std::string::npos ? boundary : e.m_Text.find('.', boundary + 1);
    if (k_MemberEnd == std::string::npos)
    {
        return;
    }
    const auto k_Path = e.m_Text.substr(0, k_MemberEnd);
    const auto k_Imported = FindModuleMember(m_Program, m_Unit, k_Path);
    if (!k_Imported || !k_Imported->first)
    {
        return;
    }
    const auto& [k_Target, k_Member] = *k_Imported;
    const bool k_IsStatic = std::ranges::any_of(k_Target->m_Globals,
                                                [&](const auto& g)
                                                {
                                                    return g.m_IsStatic && g.m_Name == k_Member;
                                                });
    if (!k_IsStatic)
    {
        return;
    }
    auto chain = MakeExpr();
    chain->m_Kind = Expr::Kind::Name;
    chain->m_Text = k_Path;
    chain->m_ModuleSegments = e.m_ModuleSegments;
    chain->m_TypeLevelPath = e.m_TypeLevelPath;
    chain->m_Span = e.m_Span;
    std::string rest = e.m_Text.substr(k_MemberEnd + 1);
    std::string method;
    if (e.m_Kind == Expr::Kind::Call)
    {
        const auto k_Last = rest.rfind('.');
        method = k_Last == std::string::npos ? rest : rest.substr(k_Last + 1);
        rest = k_Last == std::string::npos ? std::string() : rest.substr(0, k_Last);
    }
    size_t start = 0;
    while (!rest.empty() && start <= rest.size())
    {
        const auto k_End = std::min(rest.find('.', start), rest.size());
        auto field = MakeExpr();
        field->m_Kind = Expr::Kind::Member;
        field->m_Text = rest.substr(start, k_End - start);
        field->m_Span = e.m_Span;
        field->m_Args.push_back(std::move(chain));
        chain = std::move(field);
        start = k_End + 1;
    }
    if (e.m_Kind == Expr::Kind::Call)
    {
        e.m_Args.insert(e.m_Args.begin(), std::move(chain));
        e.m_Kind = Expr::Kind::MethodCall;
        e.m_Text = method;
        e.m_ModuleSegments = 0;
        e.m_TypeLevelPath = false;
    }
    else
    {
        e = std::move(*chain);
    }
}
void Checker::ValidateQualification(const E& e)
{
    const bool k_Beta = m_Module.m_LanguageMode == LanguageMode::Beta2026;
    const auto k_IsKnownType = [&](const std::string& p) -> bool
    {
        if (p.empty())
        {
            return false;
        }
        if (m_Program.m_Structures->contains(m_Module.m_Name + '.' + p) ||
            m_Program.m_Enumerations->contains(m_Module.m_Name + '.' + p) || IsImportedType(m_Unit, p) ||
            m_Unit.m_BuiltinTypes.contains(p) || FindVisibleAlias(m_Program, m_Unit, p).has_value())
        {
            return true;
        }
        Module* aliasOwner = nullptr;
        if (FindGenericAlias(m_Program, m_Unit, p, &aliasOwner, true) != nullptr)
        {
            return true;
        }
        if (p.find('.') == std::string::npos)
        {
            const Type k_T{p};
            if (k_T.Integer() || k_T.Floating() || k_T.Character() || p == "bool" || SimdAlias(p).has_value() ||
                p == "Atomic" || p == "Slice" || p == "SliceMut" || p == "Option" || p == "Result" || p == "StringView")
            {
                return true;
            }
            if (p == "Self" && m_CurrentFunction && m_CurrentFunction->m_MethodType)
            {
                return true;
            }
        }
        if (const auto k_Member = FindModuleMember(m_Program, m_Unit, p))
        {
            const auto& [k_Mod, k_Name] = *k_Member;
            const std::string k_Full = k_Mod->m_Name + '.' + k_Name;
            if (m_Program.m_Structures->contains(k_Full) || m_Program.m_Enumerations->contains(k_Full) ||
                FindAlias(*k_Mod, k_Name) != nullptr)
            {
                return true;
            }
            if (std::ranges::any_of(k_Mod->m_Aliases,
                                    [&](const auto& a)
                                    {
                                        return a.m_Name == k_Name;
                                    }))
            {
                return true;
            }
        }
        return false;
    };
    const auto k_SuggestTypePath = [](std::string text, size_t maxDots = std::string::npos)
    {
        size_t replaced = 0;
        for (size_t pos = text.find('.'); pos != std::string::npos && replaced < maxDots;
             pos = text.find('.', pos + 2), ++replaced)
        {
            text.replace(pos, 1, "::");
        }
        return text;
    };
    if (k_Beta && e->m_ContextualCall)
    {
        return;
    }
    StaticPath(*e);
    if (e->m_Kind == Expr::Kind::Call && (PayloadlessVariantReceiver(*e) || ImportedConstantReceiver(*e)))
    {
        // Call the method on the variant or constant value.
        const auto k_Dot = e->m_Text.find_last_of('.');
        auto object = MakeExpr();
        object->m_Kind = Expr::Kind::Name;
        object->m_Text = e->m_Text.substr(0, k_Dot);
        object->m_ModuleSegments = e->m_ModuleSegments;
        object->m_TypeLevelPath = e->m_TypeLevelPath;
        object->m_Span = e->m_Span;
        e->m_ModuleSegments = 0;
        e->m_TypeLevelPath = false;
        e->m_Text = e->m_Text.substr(k_Dot + 1);
        e->m_Kind = Expr::Kind::MethodCall;
        e->m_Args.insert(e->m_Args.begin(), std::move(object));
    }
    if (k_Beta &&
        (e->m_Kind == Expr::Kind::Name || e->m_Kind == Expr::Kind::Call || e->m_Kind == Expr::Kind::Initializer) &&
        !m_Scopes.HasLocalRoot(e->m_Text))
    {
        const auto k_FirstDot = e->m_Text.find('.');
        if (k_FirstDot != std::string::npos && k_FirstDot > 0)
        {
            const auto k_FirstRoot = e->m_Text.substr(0, k_FirstDot);
            if (!e->m_TypeLevelPath && e->m_ModuleSegments == 0)
            {
                if (k_FirstRoot != "self" &&
                    (CharFromU32(*e) || IntStatic(*e) || SimdStatic(*e) || RetypePrimitive(*e) || RawViewCall(*e) ||
                     k_IsKnownType(k_FirstRoot) || StaticBoundParam(e->m_Text) != nullptr))
                {
                    FailNonthrowing(m_S, "E0003",
                                    "use '::' for type-level access '" + k_SuggestTypePath(e->m_Text) + "', not '.'",
                                    e->m_Span);
                    return;
                }
            }
            else if (e->m_ModuleSegments > 0)
            {
                size_t boundary = k_FirstDot;
                for (size_t i = 1; i < e->m_ModuleSegments && boundary != std::string::npos; ++i)
                {
                    boundary = e->m_Text.find('.', boundary + 1);
                }
                const auto k_MemberEnd = boundary == std::string::npos ? boundary : e->m_Text.find('.', boundary + 1);
                if (k_MemberEnd != std::string::npos &&
                    !(e->m_TypeLevelPath && (e->m_TypeArgsOnType || e->m_OwnerTypeArgs)) &&
                    QualifiedValueEnd(e->m_Text) == std::string::npos)
                {
                    const auto k_Prefix = e->m_Text.substr(0, boundary);
                    const bool k_MixedTypeMember = StaticBoundParam(e->m_Text) != nullptr ||
                                                   k_IsKnownType(e->m_Text.substr(0, k_MemberEnd)) ||
                                                   (k_IsKnownType(k_Prefix) && m_Functions.contains(e->m_Text));
                    if (k_MixedTypeMember)
                    {
                        FailNonthrowing(m_S, "E0003",
                                        "use '::' for type-level access '" + k_SuggestTypePath(e->m_Text) +
                                            "', not '.'",
                                        e->m_Span);
                        return;
                    }
                }
            }
        }
    }
    QualifiedMemberCall(e);
    if (Aborted())
    {
        return;
    }
    AliasOwnerCall(e);
    if (Aborted())
    {
        return;
    }
    // Explicit arguments on a resolved callee are checked in generic_call.
    // A method of a call result (`p.f().cast<u8>()`) resolves its args like `v.m<T>()`.
    // D476: `Pair<u8>.make()` binds a generic struct's params on its method.
    const auto k_OwnerArgs = [&]
    {
        const auto k_Dot = e->m_Text.find_last_of('.');
        Module* owner = nullptr;
        if (k_Dot == std::string::npos)
        {
            return false;
        }
        // is1-a6b review: `Bx<i32>.Score.score(&b)` -> the args are the owner's (`Bx`),
        // the callee the qualified member's key `Bx.Score.score` (D719).
        auto ownerEnd = k_Dot;
        if (auto [generic, genericEnum] = FindTemplate(m_Program, m_Unit, e->m_Text.substr(0, k_Dot), &owner);
            !generic && !genericEnum)
        {
            const auto k_Mid = k_Dot > 1 ? e->m_Text.rfind('.', k_Dot - 1) : std::string::npos;
            if (k_Mid == std::string::npos || k_Mid == 0)
            {
                return false;
            }
            if (auto [g, ge] = FindTemplate(m_Program, m_Unit, e->m_Text.substr(0, k_Mid), &owner); !g && !ge)
            {
                return false;
            }
            ownerEnd = k_Mid;
        }
        // A local template with no matching method is not a module alias.
        if (owner == &m_Module && !m_Functions.contains(e->m_Text) && !ModuleImport(e->m_Text) &&
            !StaticBoundParam(e->m_Text))
        {
            return false;
        }
        const auto* f = FindFunction(e->m_Text, e->m_Span);
        if (Aborted())
        {
            return false;
        }
        return f && f->m_OwnerGenerics &&
               (ownerEnd == k_Dot || (f->m_ConformanceQualifier && QualifiedMemberName(*f) == e->m_Text));
    };
    // D-C369: `f<A>` / `Type<A>.m` as a value binds its args where the Name resolves
    // (generic_function_value).
    const auto k_FnValue = [&]
    {
        if (Aborted())
        {
            return false;
        }
        return e->m_Kind == Expr::Kind::Name && !m_Scopes.HasLocalRoot(e->m_Text) &&
               ((e->m_TypeArgsOnType || e->m_OwnerTypeArgs) ? k_OwnerArgs()
                                                            : FindFunction(e->m_Text, e->m_Span) != nullptr);
    };
    const auto k_Call = [&]
    {
        if (Aborted() || e->m_Kind != Expr::Kind::Call)
        {
            return false;
        }
        if ((e->m_TypeArgsOnType || e->m_OwnerTypeArgs) && !k_OwnerArgs())
        {
            return false;
        }
        if (m_Scopes.HasLocalRoot(e->m_Text))
        {
            // A binding shadows any function of the same name. Only a
            // method on the bound value can take its own type arguments.
            return e->m_Text.find('.') != std::string::npos;
        }
        return MemoryIntrinsicName(e->m_Text) || FindFunction(e->m_Text, e->m_Span);
    };
    if ((e->m_TypeArgs || e->m_OwnerTypeArgs) && !TemplatePath(*e) && e->m_Kind != Expr::Kind::MethodCall &&
        !k_FnValue() && !RawViewCall(*e) && !k_Call())
    {
        if (Aborted())
        {
            return;
        }
        const auto& shownArgs = e->m_OwnerTypeArgs ? e->m_OwnerTypeArgs : e->m_TypeArgs;
        const auto k_Path = e->m_OwnerTypeArgs && e->m_Text.find_last_of('.') != std::string::npos
                                ? e->m_Text.substr(0, e->m_Text.find_last_of('.'))
                                : GenericPath(*e);
        const auto k_At = GenericNameSpan(m_S, k_Path, *shownArgs, e->m_Span);
        if (m_Scopes.HasLocalRoot(k_Path))
        {
            FailNonthrowing(m_S, "E0102", "binding '" + k_Path + "' is not generic; drop the type arguments", k_At);
            return;
        }
        if (e->m_Kind == Expr::Kind::Initializer || e->m_TypeArgsOnType || e->m_OwnerTypeArgs)
        {
            // A qualifier like Vec.Mul<u8>.mul names a member, not a module
            // or a type called Vec.Mul. A failed qualifier lookup stays here.
            if (static_cast<size_t>(std::ranges::count(k_Path, '.')) == e->m_ModuleSegments ||
                (k_Beta && e->m_TypeLevelPath && k_Path.size() < e->m_Text.size()))
            {
                Type owner{k_Path};
                owner.m_Args = e->m_OwnerTypeArgs ? e->m_OwnerTypeArgs : e->m_TypeArgs;
                ResolveType(m_Program, m_Unit, owner, k_At);
                if (Aborted())
                {
                    return;
                }
                if (k_Path.size() < e->m_Text.size() && !shownArgs->empty())
                {
                    const auto k_Member = e->m_Text.substr(k_Path.size() + 1);
                    const auto k_Where =
                        IdentifierSpan(m_S.m_Text, {shownArgs->back().m_Span.m_End, e->m_Span.m_End}, k_Member);
                    FailNonthrowing(m_S, "E0100", "unknown member '" + k_Member + "' on type '" + k_Path + "'",
                                    k_Where.m_End ? k_Where : k_At);
                    return;
                }
            }
            FailNonthrowing(m_S, "E0100", "unknown member '" + e->m_Text + "' for these type arguments", k_At);
            return;
        }
        const bool k_Nullary = e->m_Kind == Expr::Kind::Call && e->m_Args.empty() && shownArgs->size() == 1;
        FailLookup(m_Program, m_Unit, k_Path, k_At,
                   k_Nullary ? MissingLookup::NullaryGenericCall : MissingLookup::Function);
        return;
    }
    if (Aborted())
    {
        return;
    }
    if (e->m_Kind != Expr::Kind::Name && e->m_Kind != Expr::Kind::Call && e->m_Kind != Expr::Kind::Initializer)
    {
        return;
    }
    const auto k_Dot = e->m_Text.find('.');
    if (k_Dot == std::string::npos || k_Dot == 0)
    {
        return;
    }
    const bool k_BuiltinStatic =
        CharFromU32(*e) || IntStatic(*e) || SimdStatic(*e) || RetypePrimitive(*e) || RawViewCall(*e);
    if (k_BuiltinStatic)
    {
        if (k_Beta && !e->m_TypeLevelPath)
        {
            FailNonthrowing(m_S, "E0003",
                            "use '::' for type-level access '" + k_SuggestTypePath(e->m_Text) + "', not '.'",
                            e->m_Span);
        }
        return;
    }
    const auto k_Root = e->m_Text.substr(0, k_Dot);
    const bool k_Local = m_Scopes.HasLocalRoot(e->m_Text);
    if (e->m_ModuleSegments)
    {
        size_t boundary = k_Dot;
        for (size_t i = 1; i < e->m_ModuleSegments; ++i)
        {
            boundary = e->m_Text.find('.', boundary + 1);
        }
        if (k_Local)
        {
            FailNonthrowing(m_S, "E0003",
                            k_Beta ? "use '.' for value members; '::' qualifies modules and types"
                                   : "use '.' for value members; '::' qualifies modules",
                            e->m_Span);
            return;
        }
        const auto k_Prefix = e->m_Text.substr(0, boundary);
        const auto k_MemberEnd = e->m_Text.find('.', boundary + 1);
        const bool k_ExplicitSymbol = m_Unit.m_SymbolPaths.contains(e->m_Text.substr(0, k_MemberEnd));
        if (k_Beta && e->m_TypeLevelPath)
        {
            const bool k_ValidPrefix = ExactModule(m_Program, m_Unit, k_Prefix) || k_ExplicitSymbol ||
                                       HiddenUnitIndex(k_Root).has_value() || StaticBoundParam(e->m_Text) != nullptr ||
                                       k_IsKnownType(k_Prefix);
            if (!k_ValidPrefix)
            {
                const auto k_PrevDot = k_Prefix.rfind('.');
                const bool k_QualifiedTypeMember =
                    k_PrevDot != std::string::npos && k_IsKnownType(k_Prefix.substr(0, k_PrevDot));
                if (!k_QualifiedTypeMember)
                {
                    RecordStop(m_S, DiagnosticRules::WithSubject(
                                        m_S, "E0110", "unknown or unimported module or type path '" + k_Prefix + "'",
                                        e->m_Span, MissingModule{k_Prefix}));
                    return;
                }
            }
            return;
        }
        if (!ExactModule(m_Program, m_Unit, k_Prefix) && !k_ExplicitSymbol)
        {
            if (k_Beta)
            {
                RecordStop(m_S, DiagnosticRules::WithSubject(
                                    m_S, "E0110", "unknown or unimported module or type path '" + k_Prefix + "'",
                                    e->m_Span, MissingModule{k_Prefix}));
                return;
            }
            if (ExactModule(m_Program, m_Unit, k_Root) || IsImportedType(m_Unit, k_Prefix) ||
                IsImportedType(m_Unit, k_Root) || m_Program.m_Structures->contains(m_Module.m_Name + '.' + k_Root) ||
                m_Program.m_Enumerations->contains(m_Module.m_Name + '.' + k_Root))
            {
                FailNonthrowing(m_S, "E0003", "use '.' for type members; '::' qualifies imported modules", e->m_Span);
                return;
            }
            RecordStop(m_S, DiagnosticRules::WithSubject(m_S, "E0110",
                                                         "unknown or unimported module path '" + k_Prefix + "'",
                                                         e->m_Span, MissingModule{k_Prefix}));
            return;
        }
    }
    else if (!k_Local && !e->m_TypeLevelPath && k_Root != "self" &&
             (k_Beta && (k_IsKnownType(k_Root) || StaticBoundParam(e->m_Text) != nullptr)))
    {
        FailNonthrowing(m_S, "E0003", "use '::' for type-level access '" + k_SuggestTypePath(e->m_Text) + "', not '.'",
                        e->m_Span);
        return;
    }
    else if (!k_Local && !m_Program.m_Structures->contains(m_Module.m_Name + '.' + k_Root) &&
             !m_Program.m_Enumerations->contains(m_Module.m_Name + '.' + k_Root) && !IsImportedType(m_Unit, k_Root) &&
             !m_Unit.m_BuiltinTypes.contains(k_Root) && ModuleImport(e->m_Text) &&
             QualifiedValueEnd(e->m_Text) == std::string::npos)
    {
        FailNonthrowing(m_S, "E0003", "module access uses '::', not '.'; migrate this qualified expression", e->m_Span);
        return;
    }
}
auto Checker::ModuleImport(const std::string& name) -> bool
{
    return FindModuleMember(m_Program, m_Unit, name).has_value();
}
void Checker::DereferenceOne(E& e)
{
    if (e->m_Type.OwnedClosure())
    {
        FailNonthrowing(m_S, "E0102",
                        "an owned closure " + Display(e->m_Type) +
                            " has no readable referent; call it or borrow the closure directly",
                        e->m_Span);
        return;
    }
    if (IsOwnedInterfaceType(e->m_Type))
    {
        FailNonthrowing(m_S, "E0102",
                        "an owned interface object " + Display(e->m_Type) +
                            " has no readable referent; call its methods",
                        e->m_Span);
        return;
    }
    if (e->m_Type.InterfaceReference())
    {
        FailNonthrowing(m_S, "E0102",
                        "an interface reference " + Display(e->m_Type) + " has no readable referent; call its methods",
                        e->m_Span);
        return;
    }
    if (e->m_Type.m_Form == Type::Form::Owner && !e->m_IsPlace)
    {
        auto temporary = MakeExpr();
        temporary->m_Kind = Expr::Kind::Temporary;
        temporary->m_Span = e->m_Span;
        temporary->m_Type = e->m_Type;
        temporary->m_Symbol = m_Symbols.FreshId(temporary->m_Span);
        if (Aborted() || temporary->m_Symbol < 0)
        {
            return;
        }
        temporary->m_IsPlace = temporary->m_MutablePlace = true;
        temporary->m_Args.push_back(std::move(e));
        e = std::move(temporary);
    }
    auto deref = MakeExpr();
    deref->m_Kind = Expr::Kind::Dereference;
    deref->m_Span = e->m_Span;
    deref->m_Type = *e->m_Type.m_Element;
    deref->m_IsPlace = true;
    deref->m_MutablePlace = e->m_Type.m_Form == Type::Form::Owner
                                ? e->m_MutablePlace
                                : e->m_Type.m_Form == Type::Form::MutableReference && !ThroughShared(*e);
    deref->m_Args.push_back(std::move(e));
    e = std::move(deref);
}
void Checker::Dereference(E& e)
{
    while (e->m_Type.Reference() || e->m_Type.m_Form == Type::Form::Owner)
    {
        DereferenceOne(e);
        if (Aborted())
        {
            return;
        }
    }
}
auto Checker::ResolveField(const Type& type, const std::string& name, Span span, bool failMissing)
    -> std::pair<const Field*, size_t>
{
    const auto k_Found = m_Program.m_Structures->find(type.m_Name);
    if (k_Found == m_Program.m_Structures->end())
    {
        if (!failMissing)
        {
            return {nullptr, 0};
        }
        ProbeMember(m_Program, m_Unit, type, name);
        FailNonthrowing(m_S, "E0102", "type '" + DisplayType(type) + "' has no fields", span);
        return {nullptr, 0};
    }
    const auto& structure = *k_Found->second;
    if (structure.m_Poisoned)
    {
        RecordPoisoned();
        return {nullptr, 0};
    }
    if (structure.m_COpaque)
    {
        if (!failMissing)
        {
            return {nullptr, 0};
        }
        FailNonthrowing(m_S, "E0607",
                        "c opaque type '" + structure.m_Name + "' has no fields; use its owner library's functions",
                        span);
        return {nullptr, 0};
    }
    if (structure.m_CEnum)
    {
        if (!failMissing)
        {
            return {nullptr, 0};
        }
        FailNonthrowing(m_S, "E0102",
                        "c enum '" + structure.m_Name + "' has no fields; use '" + structure.m_Name +
                            ".from_raw(value)', its constants and '.raw()'",
                        span);
        return {nullptr, 0};
    }
    if (structure.m_Distinct)
    {
        if (!failMissing)
        {
            return {nullptr, 0};
        }
        // H3.1c (D-C63): no fields, no initializer; the conversions are explicit.
        FailNonthrowing(m_S, "E0102",
                        "distinct type '" + structure.m_Name + "' has no fields; build it with '" + structure.m_Name +
                            ".from_repr(value)' and read it with '.repr()'",
                        span);
        return {nullptr, 0};
    }
    if (structure.m_ModuleName != m_Module.m_Name && !structure.m_PublicSymbol)
    {
        FailNonthrowing(m_S, "E0111", "containing type is private to module " + structure.m_ModuleName, span);
        return {nullptr, 0};
    }
    for (size_t i = 0; i < structure.m_Fields.size(); ++i)
    {
        const auto& f = structure.m_Fields[i];
        if (f.m_Name == name)
        {
            if ((!f.m_PublicSymbol || PackageHidden(m_Program, m_Unit, f, structure.m_ModuleName)) &&
                structure.m_ModuleName != m_Module.m_Name)
            {
                FailNonthrowing(m_S, "E0111", "field '" + name + "' is private to module " + structure.m_ModuleName,
                                span);
                return {nullptr, 0};
            }
            return {&f, i};
        }
    }
    if (!failMissing)
    {
        return {nullptr, 0};
    }
    ProbeMember(m_Program, m_Unit, type, name);
    if (structure.m_Tuple)
    {
        const bool k_Digits = !name.empty() && std::all_of(name.begin(), name.end(),
                                                           [](unsigned char c)
                                                           {
                                                               return std::isdigit(c) != 0;
                                                           });
        FailNonthrowing(m_S, "E0100",
                        k_Digits ? "tuple '" + DisplayType(type) + "' has no element '." + name + "' (length " +
                                       std::to_string(structure.m_Fields.size()) + ")"
                                 : "tuple '" + DisplayType(type) + "' has no field '" + name +
                                       "'; access tuple elements by index (e.g. '.0')",
                        span);
        return {nullptr, 0};
    }
    FailNonthrowing(m_S, "E0100", "unknown field '" + name + "' on " + DisplayType(type), span);
    return {nullptr, 0};
}
// `m.C.x.y` (as `m::C.x.y` folds): where `m.C` ends when `m` is a module and `C` one of its
// constants or statics while `C.x.y` is no member of it; else npos.
auto Checker::QualifiedValueEnd(const std::string& name) -> size_t
{
    if (name.find('.') == std::string::npos || m_Scopes.HasLocalRoot(name))
    {
        return std::string::npos;
    }
    const auto k_Imported = FindModuleMember(m_Program, m_Unit, name);
    if (!k_Imported)
    {
        return std::string::npos;
    }
    const auto& [k_Target, k_Member] = *k_Imported;
    const auto k_Dot = k_Member.find('.');
    if (k_Dot == std::string::npos)
    {
        return std::string::npos;
    }
    if (LookupConstantOrAbort(*k_Target, k_Member))
    {
        return std::string::npos;
    }
    const auto k_Base = k_Member.substr(0, k_Dot);
    const bool k_Value =
        LookupConstantOrAbort(*k_Target, k_Base) || std::ranges::any_of(k_Target->m_Globals,
                                                                        [&](const auto& g)
                                                                        {
                                                                            return g.m_IsStatic && g.m_Name == k_Base;
                                                                        });
    return k_Value ? name.size() - k_Member.size() + k_Dot : std::string::npos;
}
auto Checker::Qualified(const std::string& name, Span span) -> std::pair<Module*, std::string>
{
    const auto k_Dot = name.find('.');
    const auto k_Alias = name.substr(0, k_Dot);
    for (auto i = m_Scopes.ReverseBegin(); i != m_Scopes.ReverseEnd(); ++i)
    {
        if (i->contains(k_Alias))
        {
            FailNonthrowing(m_S, "E0102", "binding '" + k_Alias + "' is not a module", span);
            return {nullptr, {}};
        }
    }
    auto imported = FindModuleMember(m_Program, m_Unit, name);
    if (!imported)
    {
        ProbeName(m_Program, m_Unit, m_Scopes, m_Symbols, name);
        if (k_Alias == "memory" && k_Dot != std::string::npos &&
            MemoryLayoutQuery(std::string_view(name).substr(k_Dot + 1)))
        {
            const auto k_At = IdentifierSpan(m_S.m_Text, span, k_Alias);
            RecordStop(m_S, DiagnosticRules::WithSubject(m_S, "E0110",
                                                         "unknown module alias 'memory': add `import std::memory;`",
                                                         k_At.m_End ? k_At : span, MissingModule{k_Alias}));
            return {nullptr, {}};
        }
        const auto k_StdImportHint = [](std::string_view alias) -> std::string_view
        {
            if (alias == "f32" || alias == "f64")
            {
                return "std::math";
            }
            if (alias == "Option")
            {
                return "std::option";
            }
            if (alias == "Result")
            {
                return "std::result";
            }
            if (alias == "StringView")
            {
                return "std::string";
            }
            if (alias == "Slice")
            {
                return "std::slice";
            }
            return {};
        };
        const auto k_IsPrimitiveAlias = [](std::string_view alias) -> bool
        {
            return alias == "i8" || alias == "i16" || alias == "i32" || alias == "i64" || alias == "i128" ||
                   alias == "u8" || alias == "u16" || alias == "u32" || alias == "u64" || alias == "u128" ||
                   alias == "isize" || alias == "usize" || alias == "bool" || alias == "char" || alias == "f32" ||
                   alias == "f64";
        };
        if (const auto k_StdMod = k_StdImportHint(k_Alias); !k_StdMod.empty())
        {
            const auto k_At = IdentifierSpan(m_S.m_Text, span, k_Alias);
            const std::string k_Kind = k_IsPrimitiveAlias(k_Alias) ? "primitive" : "builtin";
            RecordStop(m_S, DiagnosticRules::WithSubject(m_S, "E0110",
                                                         "'" + k_Alias + "' is a " + k_Kind +
                                                             " type, not a module alias: add `import " +
                                                             std::string(k_StdMod) + ";`",
                                                         k_At.m_End ? k_At : span, MissingModule{k_Alias}));
            return {nullptr, {}};
        }
        if (k_IsPrimitiveAlias(k_Alias))
        {
            const auto k_At = IdentifierSpan(m_S.m_Text, span, k_Alias);
            RecordStop(m_S, DiagnosticRules::WithSubject(m_S, "E0110",
                                                         "'" + k_Alias + "' is a primitive type, not a module alias",
                                                         k_At.m_End ? k_At : span, MissingModule{k_Alias}));
            return {nullptr, {}};
        }
        RecordStop(m_S, DiagnosticRules::WithSubject(m_S, "E0110", "unknown module alias '" + k_Alias + "'", span,
                                                     MissingModule{k_Alias}));
        return {nullptr, {}};
    }
    return *imported;
}
// A failed signature makes every call silent (D201).
auto Checker::Usable(Function* function) -> Function*
{
    if (function->m_Poisoned)
    {
        RecordPoisoned();
        return nullptr;
    }
    return function;
}
// R4-1 (D946): `T.name(..)` / `T.I.name(..)` with T a type parameter of the current fn
// (owner params included): its bound param, else nullptr (a local `T` wins).
auto Checker::StaticBoundParam(const std::string& name) const -> const GenericParam*
{
    const auto k_Dot = name.find('.');
    if (k_Dot == std::string::npos || m_Scopes.HasLocalRoot(name))
    {
        return nullptr;
    }
    const auto k_MatchIn = [&](const GenericParam& p) -> const GenericParam*
    {
        if (!p.m_ConstType && name.compare(0, k_Dot, p.m_Name) == 0 && p.m_Name.size() == k_Dot)
        {
            // R4-2: `T.Dev.make(..)` on a bounded projection calls Dev's bound.
            for (const auto& q : p.m_Projections)
            {
                if (name.size() > q.m_Name.size() && name.starts_with(q.m_Name) && name[q.m_Name.size()] == '.')
                {
                    return &q;
                }
            }
            return &p;
        }
        return nullptr;
    };
    for (auto it = m_ConstForParams.rbegin(); it != m_ConstForParams.rend(); ++it)
    {
        if (const auto* hit = k_MatchIn(**it))
        {
            return hit;
        }
    }
    if (!m_CurrentFunction)
    {
        return nullptr;
    }
    for (const auto& p : m_CurrentFunction->m_Generics)
    {
        if (const auto* hit = k_MatchIn(p))
        {
            return hit;
        }
    }
    return nullptr;
}
// R4-11 (D1011): `T.NAME` on a type parameter bounded by an interface declaring `const
// NAME: X;` is an X whose value each instance takes from its conformance (instances.cpp
// clone: bound_interface on a Name); `X.NAME` on a local type reads the conformance's
// constant `X.NAME` like any constant. False when the name is neither. `index` = record
// the name for the editor (false from hint(), which expression() follows).
auto Checker::AssociatedConstant(Expr& e, bool index) -> bool
{
    const auto k_Dot = e.m_Text.find('.');
    if (k_Dot == std::string::npos || e.m_Text.find("::") != std::string::npos || m_Scopes.HasLocalRoot(e.m_Text))
    {
        return false;
    }
    if (const auto* param = StaticBoundParam(e.m_Text))
    {
        const auto k_Rest = e.m_Text.substr(param->m_Name.size() + 1);
        const auto k_QualDot = k_Rest.find('.');
        if (k_QualDot != std::string::npos && k_Rest.find('.', k_QualDot + 1) != std::string::npos)
        {
            return false;
        }
        const std::string k_Qualifier = k_QualDot == std::string::npos ? std::string() : k_Rest.substr(0, k_QualDot);
        const std::string k_Name = k_QualDot == std::string::npos ? k_Rest : k_Rest.substr(k_QualDot + 1);
        const Interface* owner = nullptr;
        const AssociatedConst* declared = nullptr;
        Unit* declaredUnit = nullptr;
        std::vector<Type> chosenArgs;
        const auto k_Expanded = ExpandParamBounds(m_Program, *param);
        for (const auto& entry : k_Expanded)
        {
            const Interface* iface = entry.m_Interface;
            if (!k_Qualifier.empty() && iface->m_Name != k_Qualifier)
            {
                continue;
            }
            for (const auto& c : iface->m_Constants)
            {
                if (c.m_Name != k_Name)
                {
                    continue;
                }
                if (declared)
                {
                    FailNonthrowing(m_S, "E0416",
                                    "bounds of '" + param->m_Name + "' declare constant '" + k_Name +
                                        "' more than once (in '" + owner->m_Name + "' and '" + iface->m_Name + "')",
                                    e.m_Span);
                    return true;
                }
                declared = &c;
                owner = iface;
                declaredUnit = entry.m_Owner;
                chosenArgs = entry.m_Args;
            }
        }
        if (!declared && std::ranges::any_of(k_Expanded,
                                             [&](const ExpandedAssocBound& entry)
                                             {
                                                 if (!k_Qualifier.empty() && entry.m_Interface->m_Name != k_Qualifier)
                                                 {
                                                     return false;
                                                 }
                                                 return std::ranges::any_of(entry.m_Interface->m_Requirements,
                                                                            [&](const Function& r)
                                                                            {
                                                                                return r.m_Name == k_Name;
                                                                            });
                                             }))
        {
            return false; // a requirement named as a value: the function path decides
        }
        if (!declared)
        {
            FailNonthrowing(m_S, "E0100",
                            "type parameter '" + param->m_Name + "' has no associated constant '" + k_Name +
                                "': no interface in its bounds declares `const " + k_Name + ": ..;`",
                            e.m_Span);
            return true;
        }
        if (!declaredUnit)
        {
            declaredUnit = &InterfaceUnit(*owner);
        }
        Type resolvedType;
        if (!declared->m_Resolved)
        {
            if (g_ActiveBodyCtx && g_ActiveBodyCtx->m_Speculative)
            {
                DeferNonInstanceTask();
                if (Aborted())
                {
                    return true;
                }
            }
            const auto* scope = ActiveTypeParameters(m_Program);
            SetActiveTypeParameters(m_Program, nullptr);
            const struct Restore
            {
                Program& m_Program;
                const std::vector<GenericParam>* m_Scope;
                ~Restore()
                {
                    SetActiveTypeParameters(m_Program, m_Scope);
                }
            } k_Restore{m_Program, scope};
            resolvedType = ResolveType(m_Program, *declaredUnit, declared->m_Type, declared->m_Span);
            if (Aborted())
            {
                return true;
            }
            for (auto& iface : declaredUnit->m_Module.m_Interfaces)
            {
                if (&iface == owner)
                {
                    for (auto& c : iface.m_Constants)
                    {
                        if (&c == declared)
                        {
                            c.m_Resolved = resolvedType;
                        }
                    }
                }
            }
        }
        else
        {
            resolvedType = *declared->m_Resolved;
        }
        if (!owner->m_Generics.empty() && !chosenArgs.empty())
        {
            resolvedType = SubstituteTypeParams(m_Program, owner->m_Generics, chosenArgs, resolvedType);
            if (Aborted())
            {
                return true;
            }
        }
        if (index)
        {
            m_Links.IndexName(e);
        }
        if (index && !k_Qualifier.empty())
        {
            e.m_Text = param->m_Name + '.' + k_Name;
        }
        e.m_Type = resolvedType;
        e.m_BoundInterface = owner;
        e.m_Symbol = -1;
        e.m_LinkName = "agni_assoc$" + owner->m_ModuleName + '$' + owner->m_Name + '$' + k_Name;
        e.m_IsPlace = true;
        e.m_MutablePlace = false;
        return true;
    }
    if (e.m_Text.find('.', k_Dot + 1) != std::string::npos)
    {
        return false;
    }
    const Constant* found = LookupConstantOrAbort(m_Module, e.m_Text);
    if (Aborted() || !found)
    {
        return false;
    }
    if (found->m_Poisoned)
    {
        RecordPoisoned();
        return true;
    }
    WarnConstantDeprecated(m_Program, m_Unit, m_S, &m_Unit, *found, e.m_Span);
    if (index)
    {
        m_Links.IndexName(e);
    }
    if (StaticViewLiteral(*found))
    {
        ViewConstantUse(e, *found);
        return true;
    }
    e.m_Type = found->m_Type;
    e.m_Symbol = found->m_Symbol;
    e.m_Constant = found->m_Expr->m_Constant;
    e.m_FloatingConstant = found->m_Expr->m_FloatingConstant;
    e.m_LinkName = found->m_LinkName;
    e.m_IsPlace = true;
    e.m_MutablePlace = false;
    return true;
}
// D1113: `f32.from_bits(b)` = a static fn a module declares on a scalar type (`pub fn
// f32.from_bits(..)` in std::math), found in this module or an imported one (as impl_method
// scans); none -> nullptr and the dotted name stays a module path. Two homes = E0101.
auto Checker::ScalarStatic(const std::string& name, Span span) -> Function*
{
    const auto k_Dot = name.find('.');
    if (k_Dot == std::string::npos || name.find('.', k_Dot + 1) != std::string::npos || m_Scopes.HasLocalRoot(name))
    {
        return nullptr;
    }
    const Type k_Root{name.substr(0, k_Dot)};
    if (!k_Root.Integer() && !k_Root.Floating() && k_Root != Type{"bool"} && !k_Root.Character())
    {
        return nullptr;
    }
    std::vector<Module*> homes{&m_Module};
    for (const auto& [k_Alias, k_Index] : m_Unit.m_Imports)
    {
        homes.push_back(&m_Program.m_Units[k_Index]->m_Module);
    }
    for (const auto& [k_SymName, k_Sym] : m_Unit.m_ImportedSymbols)
    {
        homes.push_back(&m_Program.m_Units[k_Sym.m_Unit]->m_Module);
    }
    Function* match = nullptr;
    const Module* matchHome = nullptr;
    const auto* ci = m_Program.m_CheckIndex ? m_Program.m_CheckIndex->BodyDeclarations() : nullptr;
    for (auto* home : homes)
    {
        const auto k_Visit = [&](Function& f)
        {
            if (f.m_Name != name || f.m_Receiver || &f == match || (home != &m_Module && !f.m_PublicSymbol))
            {
                return;
            }
            if (match)
            {
                FailNonthrowing(m_S, "E0101",
                                "function '" + name + "' is ambiguous: declared in modules " + matchHome->m_Name +
                                    " and " + home->m_Name,
                                span);
                return;
            }
            match = &f;
            matchHome = home;
        };
        if (ci)
        {
            for (Function* f : ci->FunctionsNamed(home, name))
            {
                if (DeclarationIndex::IsDeclaredFunction(*home, f))
                {
                    k_Visit(*f);
                    if (Aborted())
                    {
                        return nullptr;
                    }
                }
            }
        }
        else
        {
            for (auto& f : home->m_Functions)
            {
                k_Visit(f);
                if (Aborted())
                {
                    return nullptr;
                }
            }
        }
    }
    return match;
}
auto Checker::FindFunction(const std::string& name, Span span) -> Function*
{
    // A type param shadows a same-named global type (like a local `T`): checked first.
    const auto* param = StaticBoundParam(name);
    if (!param)
    {
        if (const auto k_Found = m_Functions.find(name); k_Found != m_Functions.end())
        {
            return Usable(k_Found->second);
        }
    }
    if (param)
    {
        // R4-1 (D946): a requirement called on the type parameter, static dispatch.
        const auto k_Member = name.substr(param->m_Name.size() + 1);
        const auto k_Dot = k_Member.find('.');
        return BoundMethod(param->m_Type, k_Dot == std::string::npos ? k_Member : k_Member.substr(k_Dot + 1), span,
                           k_Dot == std::string::npos ? nullptr : &k_Member);
    }
    if (name.find('.') == std::string::npos)
    {
        const auto* symbol = FindImportedSymbol(m_Unit, name);
        if (!symbol || symbol->m_Kind != Unit::ImportedSymbol::Kind::Function)
        {
            return nullptr;
        }
    }
    if (auto* scalar = ScalarStatic(name, span))
    {
        return Usable(scalar);
    }
    if (Aborted())
    {
        return nullptr;
    }
    // FR-508: resolve synthesized default associated functions & conformance associated
    // functions on concrete struct/enum types (local `Type::fn` and imported `mod::Type::fn`).
    const auto k_FindTypeAssoc = [&]() -> Function*
    {
        const auto k_LastDot = name.find_last_of('.');
        if (k_LastDot == std::string::npos || m_Scopes.HasLocalRoot(name))
        {
            return nullptr;
        }
        const std::string k_Prefix = name.substr(0, k_LastDot);
        const std::string k_Method = name.substr(k_LastDot + 1);
        struct TypeOwner
        {
            std::string m_Mod;
            std::string m_Name;
            bool m_Public = true;
            bool m_Found = false;
        };
        const auto k_FindTypeOwner = [&]() -> TypeOwner
        {
            const std::string k_LocalKey = m_Module.m_Name + "." + k_Prefix;
            if (m_Program.m_Structures)
            {
                if (const auto k_It = m_Program.m_Structures->find(k_LocalKey);
                    k_It != m_Program.m_Structures->end() && k_It->second)
                {
                    return {k_It->second->m_ModuleName, k_It->second->m_Name, k_It->second->m_PublicSymbol, true};
                }
            }
            if (m_Program.m_Enumerations)
            {
                if (const auto k_It = m_Program.m_Enumerations->find(k_LocalKey);
                    k_It != m_Program.m_Enumerations->end() && k_It->second)
                {
                    return {k_It->second->m_ModuleName, k_It->second->m_Name, k_It->second->m_PublicSymbol, true};
                }
            }
            if (const auto* sym = FindImportedSymbol(m_Unit, k_Prefix);
                sym && (sym->m_Kind == Unit::ImportedSymbol::Kind::Structure ||
                        sym->m_Kind == Unit::ImportedSymbol::Kind::Enumeration))
            {
                return {m_Program.m_Units[sym->m_Unit]->m_Module.m_Name, sym->m_Name, true, true};
            }
            if (k_Prefix.find('.') != std::string::npos)
            {
                if (auto modMem = FindModuleMember(m_Program, m_Unit, k_Prefix))
                {
                    const std::string k_Full = modMem->first->m_Name + "." + modMem->second;
                    if (m_Program.m_Structures)
                    {
                        if (const auto k_It = m_Program.m_Structures->find(k_Full);
                            k_It != m_Program.m_Structures->end() && k_It->second)
                        {
                            return {modMem->first->m_Name, modMem->second, k_It->second->m_PublicSymbol, true};
                        }
                    }
                    if (m_Program.m_Enumerations)
                    {
                        if (const auto k_It = m_Program.m_Enumerations->find(k_Full);
                            k_It != m_Program.m_Enumerations->end() && k_It->second)
                        {
                            return {modMem->first->m_Name, modMem->second, k_It->second->m_PublicSymbol, true};
                        }
                    }
                }
            }
            return {};
        };
        const TypeOwner k_Owner = k_FindTypeOwner();
        if (!k_Owner.m_Found)
        {
            return nullptr;
        }
        if (k_Owner.m_Mod != m_Module.m_Name && !k_Owner.m_Public)
        {
            FailNonthrowing(m_S, "E0111", "containing type is private to module " + k_Owner.m_Mod, span);
            return nullptr;
        }
        const Type k_OwnerType{k_Owner.m_Mod + "." + k_Owner.m_Name};
        const std::string k_QualName = k_Owner.m_Name + "." + k_Method;
        std::vector<std::pair<Function*, const Module*>> matches;
        const auto k_AddMatch = [&](Function* fn, const Module* mod)
        {
            if (std::ranges::none_of(matches,
                                     [&](const auto& m)
                                     {
                                         return m.first == fn;
                                     }))
            {
                matches.emplace_back(fn, mod);
            }
        };
        for (const auto& u : m_Program.m_Units)
        {
            if (u->m_Module.m_Name != k_Owner.m_Mod)
            {
                continue;
            }
            for (const auto& sm : u->m_Module.m_SynthesizedMethods)
            {
                if (sm && sm->m_Name == k_QualName && !sm->m_Receiver)
                {
                    k_AddMatch(sm.get(), &u->m_Module);
                }
            }
        }
        const auto k_ConfKey = ConformanceKey(m_Program, k_OwnerType);
        for (const auto& [k_CKey, k_CVal] : m_Program.m_ConformanceMethods)
        {
            if (std::get<1>(k_CKey) == k_ConfKey && std::get<3>(k_CKey) == k_Method && k_CVal.first &&
                !k_CVal.first->m_Receiver && !k_CVal.first->m_ConformanceQualifier)
            {
                k_AddMatch(k_CVal.first, k_CVal.second);
            }
        }
        if (matches.size() > 1)
        {
            FailNonthrowing(m_S, "E0416",
                            "associated function '" + name + "' is ambiguous across multiple conformance impls", span);
            return nullptr;
        }
        if (matches.size() == 1)
        {
            const auto [k_Fn, k_Home] = matches[0];
            if (k_Home && k_Home != &m_Module && !k_Fn->m_PublicSymbol)
            {
                RecordStop(m_S, DiagnosticRules::WithSubject(
                                    m_S, "E0111", "function '" + name + "' is private to module " + k_Home->m_Name,
                                    span, PrivateDeclaration{k_Home->m_Name, k_Fn->m_Name, k_Fn->m_Span}));
                return nullptr;
            }
            return Usable(k_Fn);
        }
        return nullptr;
    };
    if (!FindModuleMember(m_Program, m_Unit, name))
    {
        if (Function* assoc = k_FindTypeAssoc(); assoc || Aborted())
        {
            return assoc;
        }
    }
    auto [target, member] = Qualified(name, span);
    if (Aborted() || !target)
    {
        return nullptr;
    }
    // D726: a foreign qualified member by its key (`m::Vec3.Mul<f32>.mul`); the owner
    // type is the text before the qualifier.
    const Function* keyed = nullptr;
    if (std::ranges::count(member, '.') >= 2)
    { // `Owner.Qualifier.m`
        for (const auto& f : target->m_Functions)
        {
            if (f.m_ConformanceQualifier && QualifiedMemberName(f) == member)
            {
                keyed = &f;
            }
        }
    }
    if (member.find('.') != std::string::npos)
    {
        // A generic struct's method (`m::Pair<u8>.make()`, D476): the bare template is no
        // type, so only its visibility checks (the method's own E0111 below).
        Module* owner = nullptr;
        const auto k_Suffix = keyed ? member.substr(keyed->m_Name.rfind('.')) : std::string();
        const auto k_Prefix = keyed && name.ends_with(k_Suffix) ? name.substr(0, name.size() - k_Suffix.size())
                                                                : name.substr(0, name.find_last_of('.'));
        if (auto [generic, genericEnum] = FindTemplate(m_Program, m_Unit, k_Prefix, &owner); generic || genericEnum)
        {
            if ((generic ? generic->m_ModuleName : genericEnum->m_ModuleName) != m_Module.m_Name &&
                !(generic ? generic->m_PublicSymbol : genericEnum->m_PublicSymbol))
            {
                FailNonthrowing(m_S, "E0111", (generic ? "struct '" : "enum '") + k_Prefix + "' is private", span);
                return nullptr;
            }
        }
        else
        {
            ResolveType(m_Program, m_Unit, Type{k_Prefix}, span);
            if (Aborted())
            {
                return nullptr;
            }
        }
    }
    const auto* bodyIndex = m_Program.m_CheckIndex ? m_Program.m_CheckIndex->BodyDeclarations() : nullptr;
    if (!keyed && bodyIndex)
    {
        for (Function* fp : bodyIndex->FunctionsNamed(target, member))
        {
            // Only match functions from target->functions (not synthesized_methods),
            // preserving exact find_function semantics.
            if (DeclarationIndex::IsDeclaredFunction(*target, fp))
            {
                if (target != &m_Module && !fp->m_PublicSymbol)
                {
                    RecordStop(m_S, DiagnosticRules::WithSubject(
                                        m_S, "E0111", "function '" + name + "' is private to module " + target->m_Name,
                                        span, PrivateDeclaration{target->m_Name, fp->m_Name, fp->m_Span}));
                    return nullptr;
                }
                RequireVisibleMember(m_Program, m_Unit, *target, fp->m_Name, name, span);
                if (Aborted())
                {
                    return nullptr;
                }
                return Usable(fp);
            }
        }
        return member.find('.') != std::string::npos ? k_FindTypeAssoc() : nullptr;
    }
    for (auto& f : target->m_Functions)
    {
        if (keyed ? &f == keyed : f.m_Name == member)
        {
            if (target != &m_Module && !f.m_PublicSymbol)
            {
                RecordStop(m_S, DiagnosticRules::WithSubject(
                                    m_S, "E0111", "function '" + name + "' is private to module " + target->m_Name,
                                    span, PrivateDeclaration{target->m_Name, f.m_Name, f.m_Span}));
                return nullptr;
            }
            RequireVisibleMember(m_Program, m_Unit, *target, f.m_Name, name, span);
            if (Aborted())
            {
                return nullptr;
            }
            return Usable(&f);
        }
    }
    return !keyed && member.find('.') != std::string::npos ? k_FindTypeAssoc() : nullptr;
} // R4d d1: `&I` call callees
// R4c c3 slice 2 (D115, D459-D461): a call to a generic fn. Each type parameter binds from
// the explicit `f<..>` arguments, else the expected result type, else the arguments (left to
// right); each binding must satisfy its bounds. Returns the substituted result type.
// R4c c2 slice 4 (D570): every method of an enum or a primitive comes from an impl. Lookup
// searches this module, the enum's module and this module's imports (coherence keeps each
// impl in the interface's or the type's module), never other modules; two matches = E0101.
auto Checker::ImplMethod(const Type& type, const std::string& name, Span span, bool allowMiss) -> Function*
{
    const auto& baseHomes = ReexportHomes();
    std::vector<Module*> extraHomes;
    const std::vector<Module*>* homesPtr = &baseHomes;
    if (const auto k_E = m_Program.m_Enumerations->find(type.m_Name); k_E != m_Program.m_Enumerations->end())
    {
        if (k_E->second->m_ModuleName != m_Module.m_Name && !k_E->second->m_PublicSymbol)
        {
            FailNonthrowing(m_S, "E0111", "containing type is private to module " + k_E->second->m_ModuleName, span);
            return nullptr;
        }
        std::vector<Module*> enumHomes;
        const auto k_AddEnumHome = [&](Module* m)
        {
            if (m != &m_Module && std::ranges::find(enumHomes, m) == enumHomes.end())
            {
                enumHomes.push_back(m);
            }
        };
        if (m_Program.m_CheckIndex)
        {
            for (Unit* u : m_Program.m_CheckIndex->Declarations().UnitsNamed(k_E->second->m_ModuleName))
            {
                k_AddEnumHome(&u->m_Module);
            }
        }
        else
        {
            for (const auto& u : m_Program.m_Units)
            {
                if (u->m_Module.m_Name == k_E->second->m_ModuleName)
                {
                    k_AddEnumHome(&u->m_Module);
                }
            }
        }
        const bool k_AlreadyFirst =
            enumHomes.empty() || (enumHomes.size() == 1 && baseHomes.size() >= 2 && baseHomes[1] == enumHomes[0]);
        if (!k_AlreadyFirst)
        {
            extraHomes.reserve(baseHomes.size() + enumHomes.size());
            extraHomes.push_back(&m_Module);
            for (Module* m : enumHomes)
            {
                extraHomes.push_back(m);
            }
            for (Module* h : baseHomes)
            {
                if (std::ranges::find(extraHomes, h) == extraHomes.end())
                {
                    extraHomes.push_back(h);
                }
            }
            homesPtr = &extraHomes;
        }
    }
    const auto& homes = *homesPtr;
    Function* match = nullptr;
    const Module* matchHome = nullptr;
    // IS1 A6 slice 3: a statement's qualified members answer `v.m()` like find_method's
    // (D719): only with no plain match, one key -> it, several -> E0416.
    std::vector<Function*> qualified;
    const Module* qualifiedHome = nullptr;
    const auto* ci = m_Program.m_CheckIndex ? m_Program.m_CheckIndex->BodyDeclarations() : nullptr;
    for (auto* home : homes)
    {
        auto visitFn = [&](Function& g)
        {
            const bool k_TargetMatch =
                g.m_MethodType &&
                (*g.m_MethodType == type ||
                 (type.m_Form == Type::Form::Optional && g.m_MethodType->m_Form == Type::Form::Optional &&
                  g.m_OwnerGenerics == 1) ||
                 (type.m_Form == Type::Form::Result && g.m_MethodType->m_Form == Type::Form::Result &&
                  g.m_OwnerGenerics == 2) ||
                 (type.Slice() && type.m_Form == Type::Form::SharedReference && g.m_MethodType->Slice() &&
                  g.m_MethodType->m_Form == Type::Form::SharedReference && g.m_OwnerGenerics == 1));
            if (!g.m_ConformanceStatement || !k_TargetMatch || &g == match)
            {
                return;
            }
            if (g.m_ConformanceQualifier)
            {
                if (std::ranges::find(qualified, &g) == qualified.end())
                {
                    qualified.push_back(&g);
                    qualifiedHome = qualifiedHome ? qualifiedHome : home;
                }
                return;
            }
            if (match)
            {
                FailNonthrowing(m_S, "E0101",
                                "method '" + name + "' of " + DisplayType(type) + " is ambiguous: impls in modules " +
                                    matchHome->m_Name + " and " + home->m_Name,
                                span);
                return;
            }
            match = &g;
            matchHome = home;
        };
        if (ci)
        {
            for (Function* g : ci->ImplementationsNamed(home, name))
            {
                visitFn(*g);
                if (Aborted())
                {
                    return nullptr;
                }
            }
        }
        else
        {
            const auto k_ScanImpl = [&](auto& list)
            {
                for (auto& item : list)
                {
                    Function& g = [&]() -> Function&
                    {
                        if constexpr (std::is_same_v<std::decay_t<decltype(item)>, Function>)
                        {
                            return item;
                        }
                        else
                        {
                            return *item;
                        }
                    }();
                    if (g.m_ConformanceStatement && std::string_view(g.m_Name).substr(g.m_Name.rfind('.') + 1) == name)
                    {
                        visitFn(g);
                        if (Aborted())
                        {
                            return;
                        }
                    }
                }
            };
            k_ScanImpl(home->m_Functions);
            if (Aborted())
            {
                return nullptr;
            }
            k_ScanImpl(home->m_SynthesizedMethods);
            if (Aborted())
            {
                return nullptr;
            }
        }
    }
    if (!match && !qualified.empty() && qualifiedHome)
    {
        auto* f = QualifiedCandidate(qualified, *qualifiedHome, DisplayType(type), name, span);
        if (Aborted())
        {
            return nullptr;
        }
        if (f)
        {
            NoteImportUse(qualifiedHome);
            return Usable(f);
        }
    }
    if (!match)
    {
        if (allowMiss)
        {
            return nullptr;
        }
        FailNonthrowing(m_S, "E0102", "type '" + DisplayType(type) + "' has no method '" + name + "'", span);
        return nullptr;
    }
    if (matchHome != &m_Module && (!match->m_PublicSymbol || ForeignPackageOnly(*match, *matchHome)))
    {
        FailNonthrowing(m_S, "E0111", "method '" + DisplayType(type) + '.' + name + "' is private", span);
        return nullptr;
    }
    NoteImportUse(matchHome);
    return Usable(match);
}
// c5 slice 4: an inherent `fn Opt.m` of an enum (an instance's = its template's), in the
// enum's module; nullptr when there is none (impl methods are impl_method's).
auto Checker::EnumMethod(const Type& type, const std::string& name, Span span) -> Function*
{
    auto e = m_Program.m_Enumerations->find(type.m_Name);
    if (e == m_Program.m_Enumerations->end())
    {
        return nullptr;
    }
    const auto* named = e->second->m_InstanceOf ? e->second->m_InstanceOf : e->second;
    const auto k_QualifiedName = named->m_Name + '.' + name;
    const auto* ci = m_Program.m_CheckIndex ? &m_Program.m_CheckIndex->Declarations() : nullptr;
    const auto k_CheckTarget = [&](Unit* target) -> Function*
    {
        std::vector<Function*> qualified;
        Function* direct = nullptr;
        const auto k_VisitFn = [&](Function& f)
        {
            // An instance also takes its template's impl methods (local only, D479).
            if ((f.m_ConformanceStatement && !e->second->m_InstanceOf) || f.m_Name != k_QualifiedName)
            {
                return;
            }
            if (e->second->m_ModuleName != m_Module.m_Name && !e->second->m_PublicSymbol)
            {
                FailNonthrowing(m_S, "E0111", "containing type is private to module " + named->m_ModuleName, span);
                return;
            }
            // A qualified member (IS1 A6) answers `v.m()` like find_method's (D719).
            if (f.m_ConformanceQualifier)
            {
                qualified.push_back(&f);
                return;
            }
            if (&target->m_Module != &m_Module &&
                (!f.m_PublicSymbol || (f.m_PackageOnly && !SamePackage(*target, m_Unit))))
            {
                FailNonthrowing(m_S, "E0111", "method '" + k_QualifiedName + "' is private", span);
                return;
            }
            if (!direct)
            {
                direct = Usable(&f);
            }
        };
        if (ci && ci->BodiesReady())
        {
            for (Function* f : ci->FunctionsNamed(&target->m_Module, k_QualifiedName))
            {
                k_VisitFn(*f);
                if (Aborted())
                {
                    return nullptr;
                }
            }
        }
        else
        {
            for (auto& f : target->m_Module.m_Functions)
            {
                k_VisitFn(f);
                if (Aborted())
                {
                    return nullptr;
                }
            }
            for (const auto& fp : target->m_Module.m_SynthesizedMethods)
            {
                k_VisitFn(*fp);
                if (Aborted())
                {
                    return nullptr;
                }
            }
        }
        if (direct)
        {
            return direct;
        }
        if (auto* f = QualifiedCandidate(qualified, target->m_Module, named->m_Name, name, span))
        {
            return f;
        }
        return nullptr;
    };
    if (ci)
    {
        for (Unit* target : ci->UnitsNamed(named->m_ModuleName))
        {
            auto* f = k_CheckTarget(target);
            if (Aborted())
            {
                return nullptr;
            }
            if (f)
            {
                return f;
            }
        }
        return nullptr;
    }
    for (const auto& target : m_Program.m_Units)
    {
        if (target->m_Module.m_Name != named->m_ModuleName)
        {
            continue;
        }
        auto* f = k_CheckTarget(target.get());
        if (Aborted())
        {
            return nullptr;
        }
        if (f)
        {
            return f;
        }
    }
    return nullptr;
}
// IS1 A6 (D719): the qualified members `fn T.I<A>.m` named `T.m` answer `v.m()` when one
// distinct key is left (poisoned / duplicate-key members skipped); several -> E0416 naming
// each qualified call. nullptr when there is none.
auto Checker::QualifiedCandidate(const std::vector<Function*>& qualified, const Module& owner,
                                 const std::string& typeName, const std::string& name, Span span) -> Function*
{
    std::vector<Function*> distinct;
    std::set<std::string> keys;
    bool poisoned = false;
    for (auto* f : qualified)
    {
        if (f->m_Poisoned)
        {
            poisoned = true;
            continue;
        }
        if (keys.insert(QualifiedMemberName(*f)).second)
        {
            distinct.push_back(f);
        }
    }
    if (distinct.size() > 1)
    {
        std::string options;
        for (const auto* f : distinct)
        {
            options += (options.empty() ? "call " : " or ") + QualifiedMemberName(*f) + "(..)";
        }
        std::string message = "method '" + name + "' of " + typeName;
        message += " is ambiguous between conformances; ";
        message += options;
        FailNonthrowing(m_S, "E0416", message, span);
        return nullptr;
    }
    if (distinct.empty())
    {
        if (poisoned)
        {
            RecordPoisoned();
        }
        return nullptr;
    }
    if (&owner != &m_Module && (!distinct[0]->m_PublicSymbol || ForeignPackageOnly(*distinct[0], owner)))
    {
        FailNonthrowing(m_S, "E0111", "method '" + typeName + '.' + name + "' is private", span);
        return nullptr;
    }
    return distinct[0];
}
// R5c.1 (D-R5c.10): a sealed std method of a built-in receiver (`type` with references
// stripped): a view (`Slice` / `SliceMut` methods both answer, the receiver's mutability
// is checked as an argument), an int / float or StringView. Any loaded std unit counts
// (D-C292); lookup goes through the signature pass's name index (`program.sealed_methods`).
auto Checker::SealedMethod(const Type& type, const std::string& name) -> Function*
{
    // A sized array receiver (`xs.is_empty()` on `u32[2]`) answers too: it auto-views.
    const bool k_View = type.m_Form == Type::Form::Array;
    const bool k_Optional = type.m_Form == Type::Form::Optional; // RF1.l: `fn Option.m` on any `T?`
    const bool k_IsResult = type.m_Form == Type::Form::Result;   // L7.5: `fn Result.m` on any `T fails E`
    if (!k_View && !k_Optional && !k_IsResult &&
        (type.m_Form != Type::Form::Named ||
         (!type.Numeric() && type.m_Name != "bool" && !type.Character() && !type.StringView())))
    {
        return nullptr;
    }
    const auto k_Found = m_Program.m_SealedMethods.find(name);
    if (k_Found == m_Program.m_SealedMethods.end())
    {
        return nullptr;
    }
    for (auto* f : k_Found->second)
    {
        if (k_View       ? f->m_MethodType->m_Form == Type::Form::Array
            : k_Optional ? f->m_MethodType->m_Form == Type::Form::Optional
            : k_IsResult ? f->m_MethodType->m_Form == Type::Form::Result
                         : *f->m_MethodType == type)
        {
            return f;
        }
    }
    return nullptr;
}
// D779 / sv-std3: whether the shipped std `module` (one of sealed_method_modules) declares
// `fn <owner>.<name>` (a bounded owner `fn Slice<T: ops::Eq>.name` too), read from its source
// on this error path only (the module is not loaded): the editor's open text first (the
// loader's SourceProvider overlay), else the disk file.
auto Checker::StdModuleDefines(std::string_view stdModule, std::string_view owner, std::string_view name) const -> bool
{
    std::string text;
    if (const auto k_Open = m_Program.m_StdOverlays.find(stdModule); k_Open != m_Program.m_StdOverlays.end())
    {
        text = k_Open->second;
    }
    else
    {
        std::string relative(stdModule);
        std::replace(relative.begin(), relative.end(), '.', '/');
        text = ShippedStdText(relative + ".agni");
    }
    std::string head = "fn ";
    head += owner;
    for (auto at = text.find(head); at != std::string::npos; at = text.find(head, at + 1))
    {
        auto rest = std::string_view(text).substr(at + head.size());
        if (rest.starts_with('<'))
        {
            // Skip the owner's generics, nested bounds included (`<T: Foo<U>>`); the '>'
            // of a `->` inside a bound (`<F: Fn(T) -> U>`) closes nothing.
            size_t depth = 0;
            size_t atClose = 0;
            for (; atClose < rest.size(); ++atClose)
            {
                if (rest[atClose] == '<')
                {
                    ++depth;
                }
                else if (rest[atClose] == '>' && atClose > 0 && rest[atClose - 1] == '-')
                {
                    continue;
                }
                else if (rest[atClose] == '>' && --depth == 0)
                {
                    break;
                }
            }
            rest = atClose < rest.size() ? rest.substr(atClose + 1) : std::string_view{};
        }
        if (rest.starts_with('.') && rest.substr(1).starts_with(name) &&
            (rest.substr(1 + name.size()).starts_with('(') || rest.substr(1 + name.size()).starts_with('<')))
        {
            return true;
        }
    }
    return false;
}
// D779: an unknown method on a sealed owner (the StringView lang item, a Slice / SliceMut
// view). Its std methods are sealed (D778, R5c.1) and answer only once their module is
// loaded (D-C292): a name the module declares gets the import hint, any other the plain
// unknown method (a typo).
void Checker::SealedMissingMethod(const std::string& shown, std::string_view stdModule,
                                  std::initializer_list<std::string_view> owners, const std::string& name, Span span)
{
    std::string message = "type '";
    message += shown;
    message += "' has no method '";
    message += name;
    message += '\'';
    const bool k_Loaded = std::ranges::any_of(m_Program.m_Units,
                                              [&](const auto& unit)
                                              {
                                                  return unit->m_Module.m_Name == stdModule;
                                              });
    if (!k_Loaded && std::ranges::any_of(owners,
                                         [&](std::string_view owner)
                                         {
                                             return StdModuleDefines(stdModule, owner, name);
                                         }))
    {
        std::string spelled(stdModule);
        for (auto dot = spelled.find('.'); dot != std::string::npos; dot = spelled.find('.'))
        {
            spelled.replace(dot, 1, "::");
        }
        message += " here; its std methods live in ";
        message += spelled;
        message += ": add `import ";
        message += spelled;
        message += ";`";
    }
    FailNonthrowing(m_S, "E0102", message, span);
}
auto Checker::FindMethod(const Type& receiverType, const std::string& name, Span span, bool failMissing) -> Function*
{
    bool mutableView = false; // the innermost reference was `&mut` (a SliceMut receiver)
    const Type* tp = &receiverType;
    while (tp->Reference() || tp->m_Form == Type::Form::Owner)
    {
        mutableView = tp->m_Form == Type::Form::MutableReference;
        tp = tp->m_Element.get();
    }
    const Type& type = *tp;
    if (type.m_Form == Type::Form::Parameter)
    {
        return BoundMethod(type, name, span, nullptr, failMissing);
    }
    if (type.m_Form == Type::Form::Named && name == "poll")
    {
        // R9 step 4: an async fn's operation polls by hand too (an executor, a test).
        if (const auto k_Found = m_Program.m_Structures->find(type.m_Name.Str());
            k_Found != m_Program.m_Structures->end())
        {
            if (k_Found->second->m_AsyncFn && k_Found->second->m_AsyncFn->m_AsyncPoll)
            {
                return k_Found->second->m_AsyncFn->m_AsyncPoll;
            }
            if (k_Found->second->m_InstanceOf && k_Found->second->m_InstanceOf->m_AsyncFn &&
                k_Found->second->m_InstanceOf->m_AsyncFn->m_AsyncPoll)
            {
                return k_Found->second->m_InstanceOf->m_AsyncFn->m_AsyncPoll; // R9 s5 (owner generics)
            }
        }
    }
    const auto* ci = m_Program.m_CheckIndex ? &m_Program.m_CheckIndex->Declarations() : nullptr;
    if (auto* f = SealedMethod(type, name))
    {
        // Precedence (R5c.1): a sealed method answers before a conformance / enum method;
        // std keeps their names apart, so a scalar clash (`u32.eq` sealed + `ops::Eq`) is a
        // std bug reported here instead of a silent shadow.
        if (f->m_MethodType->m_Form == Type::Form::Named)
        {
            bool clash = false;
            if (ci && ci->BodiesReady())
            {
                clash = ci->HasConformanceMethod(type.m_Name.Str(), name);
            }
            else
            {
                for (const auto& [k_Key, k_Value] : m_Program.m_ConformanceMethods)
                {
                    if (std::get<1>(k_Key) == type.m_Name && std::get<3>(k_Key) == name)
                    {
                        clash = true;
                        break;
                    }
                }
            }
            if (clash)
            {
                std::string message = "method '";
                message += name;
                message += "' of ";
                message += type.m_Name;
                message += " is both a sealed std method and a conformance method";
                FailNonthrowing(m_S, "E0416", message, span);
                return nullptr;
            }
        }
        return Usable(f);
    }
    auto structure = m_Program.m_Structures->find(type.m_Name);
    if (structure == m_Program.m_Structures->end())
    {
        if (auto* f = EnumMethod(type, name, span))
        {
            if (IsStatementMethodTarget(m_Program, type))
            {
                const auto* imp = ImplMethod(type, name, span, true);
                if (Aborted())
                {
                    return nullptr;
                }
                if (imp && imp != f)
                {
                    FailNonthrowing(m_S, "E0416",
                                    "method '" + name + "' of " + DisplayType(type) +
                                        " is ambiguous between inherent method and conformance impl",
                                    span);
                    return nullptr;
                }
            }
            return f;
        }
        if (Aborted())
        {
            return nullptr;
        }
        if (type.m_Form == Type::Form::Optional)
        {
            if (auto* f = ImplMethod(type, name, span, true))
            {
                return f;
            }
            if (Aborted() || !failMissing)
            {
                return nullptr;
            }
            // FR-519: avoid misleading `import std::option;` hint for `void?` (from `Result<void, E>.ok()`).
            if (type.m_Element && type.m_Element->m_Name == "void")
            {
                FailNonthrowing(m_S, "E0102",
                                "type 'void?' (from `Result<void, E>.ok()`) does not support '." + name +
                                    "()'; handle the `Result<void, E>` directly with `match` or `try`",
                                span);
                return nullptr;
            }
            // RF1.l: `T?` methods (`ok_or`) live in std::option.
            SealedMissingMethod(DisplayType(type), "std.option", {"Option"}, name, span);
            return nullptr;
        }
        if (type.m_Form == Type::Form::Result)
        {
            if (auto* f = ImplMethod(type, name, span, true))
            {
                return f;
            }
            if (Aborted() || !failMissing)
            {
                return nullptr;
            }
            // L7.5: `T fails E` methods (`map_err`, `or_err`, ...) live in std::result.
            SealedMissingMethod(DisplayType(type), "std.result", {"Result"}, name, span);
            return nullptr;
        }
        if (IsStatementMethodTarget(m_Program, type))
        {
            return ImplMethod(type, name, span, !failMissing);
        }
        if (type.m_Form == Type::Form::Array && type.m_Element)
        {
            if (!failMissing)
            {
                return nullptr;
            }
            // sv-std3 (sv-std2b debt): a view / array receiver's std methods live in
            // std::slice (sealed, R5c.1): the same import hint as StringView's (D779).
            std::string shown = DisplayType(type);
            if (type.m_Length == Type::k_Unsized)
            {
                shown = mutableView ? "SliceMut<" : "Slice<";
                shown += DisplayType(*type.m_Element);
                shown += '>';
            }
            SealedMissingMethod(shown, "std.slice", {"Slice", "SliceMut"}, name, span);
            return nullptr;
        }
        if (!failMissing)
        {
            return nullptr;
        }
        FailNonthrowing(m_S, "E0102", "type '" + DisplayType(type) + "' has no methods", span);
        return nullptr;
    }
    if (structure->second->m_Poisoned)
    {
        RecordPoisoned();
        return nullptr;
    }
    if (structure->second->m_ModuleName != m_Module.m_Name && !structure->second->m_PublicSymbol)
    {
        FailNonthrowing(m_S, "E0111", "containing type is private to module " + structure->second->m_ModuleName, span);
        return nullptr;
    }
    const auto* named = structure->second->m_InstanceOf ? structure->second->m_InstanceOf : structure->second;
    const auto k_IsCallableField = [&](Type ft)
    {
        while (ft.Reference() || (ft.m_Form == Type::Form::Owner && !ft.OwnedClosure()))
        {
            if (ft.InterfaceReference() && ft.m_Element && ft.m_Element->FnInterface())
            {
                return true;
            }
            if (!ft.m_Element)
            {
                break;
            }
            ft = *ft.m_Element;
        }
        if (ft.FnPointer() || ft.OwnedClosure() || FnBounded(ft) != nullptr)
        {
            return true;
        }
        if (ft.m_Form == Type::Form::Named)
        {
            if (const auto k_St = m_Program.m_Structures->find(ft.m_Name.Str());
                k_St != m_Program.m_Structures->end() && k_St->second->m_Closure)
            {
                return true;
            }
        }
        return false;
    };
    if (structure->second->m_Tuple)
    {
        if (const auto k_Index = IsCanonicalTupleIndex(name))
        {
            if (*k_Index < structure->second->m_Fields.size())
            {
                const Field& f = structure->second->m_Fields[*k_Index];
                if (m_CallableFieldProbe && k_IsCallableField(f.m_Type))
                {
                    *m_CallableFieldProbe = &f;
                    return nullptr;
                }
                if (!failMissing)
                {
                    return nullptr;
                }
                std::string message = "tuple field '" + name + "' is not callable: its type is " +
                                      DisplayType(f.m_Type) + ", not a function pointer";
                if (f.m_Type.m_Form == Type::Form::Optional && f.m_Type.m_Element && f.m_Type.m_Element->FnPointer())
                {
                    message += "; an optional fn pointer may be null: unwrap it first (`if let "
                               "g = v." +
                               name + " { g(..) }`)";
                }
                FailNonthrowing(m_S, "E0102", message, span);
                return nullptr;
            }
            if (failMissing)
            {
                FailNonthrowing(m_S, "E0100", "tuple '" + DisplayType(type) + "' has no field '" + name + "'", span);
            }
            return nullptr;
        }
    }
    const auto k_QualifiedName = named->m_Name + '.' + name;
    const auto k_CheckTarget = [&](Unit* target) -> Function*
    {
        // IS1 A6 (D701): qualified members `fn T.I<A>.m` answer `v.m()` only when one
        // is the sole candidate; two -> E0416 naming the qualified call.
        std::vector<Function*> qualified;
        Function* direct = nullptr;
        const auto k_VisitFn = [&](Function& f)
        {
            if (f.m_Name != k_QualifiedName)
            {
                return;
            }
            if (f.m_ConformanceQualifier)
            {
                qualified.push_back(&f);
                return;
            }
            if (&target->m_Module != &m_Module &&
                (!f.m_PublicSymbol || (f.m_PackageOnly && !SamePackage(*target, m_Unit))))
            {
                FailNonthrowing(m_S, "E0111", "method '" + k_QualifiedName + "' is private", span);
                return;
            }
            if (!direct)
            {
                direct = Usable(&f);
            }
        };
        if (ci && ci->BodiesReady())
        {
            for (Function* f : ci->FunctionsNamed(&target->m_Module, k_QualifiedName))
            {
                k_VisitFn(*f);
                if (Aborted())
                {
                    return nullptr;
                }
            }
        }
        else
        {
            for (auto& f : target->m_Module.m_Functions)
            {
                k_VisitFn(f);
                if (Aborted())
                {
                    return nullptr;
                }
            }
            for (const auto& fp : target->m_Module.m_SynthesizedMethods)
            {
                k_VisitFn(*fp);
                if (Aborted())
                {
                    return nullptr;
                }
            }
        }
        if (direct)
        {
            return direct;
        }
        if (auto* f = QualifiedCandidate(qualified, target->m_Module, named->m_Name, name, span))
        {
            return f;
        }
        if (Aborted())
        {
            return nullptr;
        }
        for (const auto& f : structure->second->m_Fields)
        {
            if (f.m_Name != name)
            {
                continue;
            }
            if (m_CallableFieldProbe && k_IsCallableField(f.m_Type))
            {
                *m_CallableFieldProbe = &f; // D-CI3-2: the caller calls through it
                return nullptr;
            }
            std::string message = "field '" + name + "' is not callable: its type is " + DisplayType(f.m_Type) +
                                  ", not a function pointer";
            if (f.m_Type.m_Form == Type::Form::Optional && f.m_Type.m_Element && f.m_Type.m_Element->FnPointer())
            {
                message += "; an optional fn pointer may be null: unwrap it first (`if let "
                           "g = v." +
                           name + " { g(..) }`)";
            }
            FailNonthrowing(m_S, "E0102", message, span);
            return nullptr;
        }
        return nullptr;
    };
    if (ci)
    {
        for (Unit* target : ci->UnitsNamed(structure->second->m_ModuleName))
        {
            auto* f = k_CheckTarget(target);
            if (Aborted())
            {
                return nullptr;
            }
            if (f)
            {
                return f;
            }
        }
    }
    else
    {
        for (const auto& target : m_Program.m_Units)
        {
            if (target->m_Module.m_Name != structure->second->m_ModuleName)
            {
                continue;
            }
            auto* f = k_CheckTarget(target.get());
            if (Aborted())
            {
                return nullptr;
            }
            if (f)
            {
                return f;
            }
        }
    }
    // An impl of an interface for this type in the interface's or defining module (R4c c2,
    // L-DX.8). Search both the instance's table and (for generic instances) the template's.
    const std::array<const std::map<std::string, std::pair<Function*, const Module*>>*, 2> k_Tables{
        structure->second->m_InterfaceMethods.get(),
        named != structure->second ? named->m_InterfaceMethods.get() : nullptr};
    std::optional<std::pair<Function*, const Module*>> match;
    for (const auto* table : k_Tables)
    {
        if (!table)
        {
            continue;
        }
        if (const auto k_Found = table->find(name); k_Found != table->end())
        {
            match = k_Found->second;
            break;
        }
    }
    if (type.StringView() && !match)
    {
        if (!failMissing)
        {
            return nullptr;
        }
        SealedMissingMethod("StringView", "std.string", {"StringView"}, name, span);
        return nullptr;
    }
    if (type.CString() && !match)
    {
        if (!failMissing)
        {
            return nullptr;
        }
        // SA.5: CStr / WStr methods all live in their (always loaded) leaf: no hint.
        std::string message = "type '";
        message += DisplayType(type);
        message += "' has no method '";
        message += name;
        message += '\'';
        FailNonthrowing(m_S, "E0102", message, span);
        return nullptr;
    }
    if (!match)
    {
        // is1-a7 (debt :893): two qualified statement members (`Mul<f32>.mul`,
        // `Mul<u8>.mul`) drop the plain alias -> E0416 naming each qualified call.
        std::vector<Function*> qualified;
        std::pair<Function*, const Module*> lastQualified{nullptr, nullptr};
        for (const auto* table : k_Tables)
        {
            if (!table)
            {
                continue;
            }
            for (const auto& entry : *table)
            {
                if (entry.second.first && entry.second.first->m_ConformanceQualifier &&
                    entry.first.ends_with('.' + name))
                {
                    qualified.push_back(entry.second.first);
                    lastQualified = entry.second;
                }
            }
        }
        if (qualified.size() > 1)
        {
            // Fails E0416 for two distinct keys; else the one left. Entries may come from
            // different modules: the privacy + import checks below use the chosen entry's
            // own home (is1-a7 review), so the inner check is skipped (owner = module).
            auto* only = QualifiedCandidate(qualified, m_Module, structure->second->m_Name, name, span);
            if (Aborted())
            {
                return nullptr;
            }
            if (only)
            {
                for (const auto* table : k_Tables)
                {
                    if (!table)
                    {
                        continue;
                    }
                    const auto k_Hit = std::ranges::find_if(*table,
                                                            [&](const auto& m)
                                                            {
                                                                return m.second.first == only;
                                                            });
                    if (k_Hit != table->end())
                    {
                        match = k_Hit->second;
                        break;
                    }
                }
            }
        }
        else if (qualified.size() == 1)
        {
            match = lastQualified;
        }
        if (!match)
        {
            return nullptr;
        }
    }
    {
        auto [f, home] = *match;
        if (home != &m_Module && (!f->m_PublicSymbol || ForeignPackageOnly(*f, *home)))
        {
            FailNonthrowing(m_S, "E0111", "method '" + structure->second->m_Name + '.' + name + "' is private", span);
            return nullptr;
        }
        // The caller imports the impl's module, so its deep interface hash (cache key)
        // covers the impl (D569). L-DX.8: an impl in the receiver type's defining module is
        // reached via receiver-driven lookup without importing that module.
        bool imported =
            home == &m_Module || home->m_Name == named->m_ModuleName || home->m_Name == structure->second->m_ModuleName;
        for (const auto& [k_Alias, k_Index] : m_Unit.m_Imports)
        {
            imported = imported || &m_Program.m_Units[k_Index]->m_Module == home;
        }
        if (!imported)
        {
            FailNonthrowing(m_S, "E0102",
                            "method '" + structure->second->m_Name + '.' + name + "' comes from an impl in module " +
                                home->m_Name + "; import " + home->m_Name + " to call it",
                            span);
            return nullptr;
        }
        NoteImportUse(home);
        return Usable(f);
    }
}

} // namespace Agni
