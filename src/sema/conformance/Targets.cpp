#include "sema/conformance/Targets.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/InterfaceBounds.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/ImportedSymbols.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/types/Construction.hpp"
#include "sema/types/Resolve.hpp"
#include "sema/types/TemplateResolution.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

auto IsStatementMethodTarget(const Program& program, const Type& t) -> bool
{
    if (t.m_Form == Type::Form::Optional || t.m_Form == Type::Form::Result ||
        (t.Slice() && t.m_Form == Type::Form::SharedReference))
    {
        return true;
    }
    if (t.m_Form != Type::Form::Named)
    {
        return false;
    }
    return program.m_Enumerations->contains(t.m_Name) || t.Numeric() || t.m_Name == "bool" || t.Character();
}
// A foreign impl target written as `module::Type` itself, not a local or
// qualified alias (spec 11: conformance through an alias is unsupported).
auto NamesForeignType(const Program& program, const Unit& unit, const std::string& written, const std::string& name,
                      const std::string& moduleName) -> bool
{
    const auto k_Dot = written.rfind('.');
    if (k_Dot == std::string::npos || written.substr(k_Dot + 1) != name)
    {
        return false;
    }
    const Module* home = ExactModule(program, unit, written.substr(0, k_Dot));
    return home && home->m_Name == moduleName;
}
namespace
{
auto NamesForeignStructure(const Program& program, const Unit& unit, const std::string& written,
                           const Structure& structure) -> bool
{
    return NamesForeignType(program, unit, written, structure.m_Name, structure.m_ModuleName);
}
auto ResolveCheckedTargetType(Program& program, Unit& unit, const Type& written, Span writtenSpan)
    -> std::expected<Type, SemaBailKind>
{
    auto resolved = ResolveType(program, unit, written, writtenSpan);
    if (HasThreadBail())
    {
        return std::unexpected(CurrentThreadBail());
    }
    if (resolved.m_Name.Empty() && !resolved.m_Element && !resolved.m_Params)
    {
        return std::unexpected(SemaBailKind::Poisoned);
    }
    return resolved;
}
} // namespace
// c5 slice 4 (D479): `impl I for Holder` on a local generic struct / enum
// targets the template; its params are implicit (as for `fn Holder.m`, D476),
// so the resolved target is the parametric shape `Holder<T>`. Args on the
// target (one instance) are E0102; a generic type from another module is E0901
// for now.
auto ResolveConformanceTargetNonThrowing(Program& program, Unit& unit, const Type& written, Span writtenSpan)
    -> std::expected<Type, SemaBailKind>
{
    Module* owner = nullptr;
    auto [structure, enumeration] = written.m_Form == Type::Form::Named
                                        ? FindTemplate(program, unit, written.m_Name.Str(), &owner)
                                        : std::pair<Structure*, Enumeration*>{};
    if (!structure && !enumeration)
    {
        return ResolveCheckedTargetType(program, unit, written, writtenSpan);
    }
    if (owner != &unit.m_Module)
    {
        return std::unexpected(FailNonThrowing(
            *unit.m_Source, "E0901", "impls for a generic type of another module are not implemented", writtenSpan));
    }
    if (written.m_Args)
    {
        return std::unexpected(FailNonThrowing(*unit.m_Source, "E0102",
                                               "a conformance for a generic type names the template bare (" +
                                                   written.m_Name.Str() +
                                                   " impl I); its type parameters are implicit, one "
                                                   "conformance for every instance",
                                               writtenSpan));
    }
    const auto& generics = structure ? structure->m_Generics : enumeration->m_Generics;
    Type shape{written.m_Name};
    auto args = std::make_shared<std::vector<TypeArgument>>();
    for (const auto& p : generics)
    {
        args->push_back(TypeArgument{Type{p.m_Name}, nullptr, p.m_Span});
    }
    shape.m_Args = std::move(args);
    const TypeParameters k_Scope(program, generics);
    return ResolveCheckedTargetType(program, unit, shape, writtenSpan);
}
auto ResolveStatementTargetNonThrowing(Program& program, Unit& unit, const StatementRecord& impl)
    -> std::expected<Type, SemaBailKind>
{
    if (!impl.m_StatementGenerics.empty())
    {
        const bool k_IsOption = impl.m_Target.m_Form == Type::Form::Named && impl.m_Target.m_Name == "Option" &&
                                !impl.m_Target.m_Args && !HasScopeItem(unit, "Option");
        if (k_IsOption)
        {
            if (impl.m_StatementGenerics.size() != 1 || impl.m_StatementGenerics[0].m_ConstType)
            {
                return std::unexpected(FailNonThrowing(*unit.m_Source, "E0102",
                                                       "`Option` takes 1 type parameter; conditional conformance "
                                                       "must match",
                                                       impl.m_TargetSpan));
            }
            Type elem{impl.m_StatementGenerics[0].m_Name};
            elem.m_Form = Type::Form::Parameter;
            return Type::Compose(Type::Form::Optional, std::move(elem));
        }
        const bool k_IsResult = impl.m_Target.m_Form == Type::Form::Named && impl.m_Target.m_Name == "Result" &&
                                !impl.m_Target.m_Args && !HasScopeItem(unit, "Result");
        if (k_IsResult)
        {
            if (impl.m_StatementGenerics.size() != 2 || impl.m_StatementGenerics[0].m_ConstType ||
                impl.m_StatementGenerics[1].m_ConstType)
            {
                return std::unexpected(FailNonThrowing(*unit.m_Source, "E0102",
                                                       "`Result` takes 2 type parameters; conditional conformance "
                                                       "must match",
                                                       impl.m_TargetSpan));
            }
            Type okT{impl.m_StatementGenerics[0].m_Name};
            okT.m_Form = Type::Form::Parameter;
            Type errT{impl.m_StatementGenerics[1].m_Name};
            errT.m_Form = Type::Form::Parameter;
            return Type::Result(std::move(okT), std::move(errT));
        }
        const bool k_IsSlice = impl.m_Target.m_Form == Type::Form::Named && impl.m_Target.m_Name == "Slice" &&
                               !impl.m_Target.m_Args && !HasScopeItem(unit, "Slice");
        if (k_IsSlice)
        {
            if (impl.m_StatementGenerics.size() != 1 || impl.m_StatementGenerics[0].m_ConstType)
            {
                return std::unexpected(FailNonThrowing(*unit.m_Source, "E0102",
                                                       "`Slice` takes 1 type parameter; conditional conformance "
                                                       "must match",
                                                       impl.m_TargetSpan));
            }
            Type elem{impl.m_StatementGenerics[0].m_Name};
            elem.m_Form = Type::Form::Parameter;
            return Type::Compose(Type::Form::SharedReference, Type::Array(std::move(elem), Type::k_Unsized));
        }
        Module* owner = nullptr;
        auto [structure, enumeration] = impl.m_Target.m_Form == Type::Form::Named
                                            ? FindTemplate(program, unit, impl.m_Target.m_Name.Str(), &owner)
                                            : std::pair<Structure*, Enumeration*>{};
        if (structure || enumeration)
        {
            const auto& generics = structure ? structure->m_Generics : enumeration->m_Generics;
            if (generics.size() != impl.m_StatementGenerics.size())
            {
                return std::unexpected(FailNonThrowing(*unit.m_Source, "E0102",
                                                       "'" + impl.m_Target.m_Name.Str() + "' has " +
                                                           std::to_string(generics.size()) +
                                                           " type parameter(s); conditional conformance names " +
                                                           std::to_string(impl.m_StatementGenerics.size()),
                                                       impl.m_TargetSpan));
            }
            StatementRecord* mutRecord = nullptr;
            for (auto& rec : unit.m_Module.m_StatementRecords)
            {
                if (&rec == &impl)
                {
                    mutRecord = &rec;
                    break;
                }
            }
            for (size_t i = 0; i < generics.size(); ++i)
            {
                const auto& sg = impl.m_StatementGenerics[i];
                const bool k_Ok = generics[i].m_ConstType ? ConstHeadParamMatches(generics[i], sg)
                                                          : (generics[i].m_Name == sg.m_Name && !sg.m_ConstType);
                if (!k_Ok)
                {
                    return std::unexpected(FailNonThrowing(*unit.m_Source, "E0102",
                                                           "conditional conformance parameter '" + sg.m_Name +
                                                               "' must match declaration parameter '" +
                                                               generics[i].m_Name + "' in name and order",
                                                           sg.m_Span));
                }
                if (mutRecord && !generics[i].m_ConstType &&
                    (generics[i].m_Ref || generics[i].m_Type.BorrowParameter()))
                {
                    auto& mutSg = mutRecord->m_StatementGenerics[i];
                    mutSg.m_Ref = true;
                    mutSg.m_Type = generics[i].m_Type;
                    mutSg.m_Type.m_Form = Type::Form::Parameter;
                    mutSg.m_Type.m_Traits = generics[i].m_Type.m_Traits
                                                ? std::make_shared<TypeTraits>(*generics[i].m_Type.m_Traits)
                                                : std::make_shared<TypeTraits>();
                    mutSg.m_Type.m_Traits->m_Borrows = true;
                    mutSg.m_Type.m_Traits->m_MutableBorrows = !mutSg.m_Type.m_Traits->m_Copyable;
                }
            }
            Type shape{impl.m_Target.m_Name};
            auto args = std::make_shared<std::vector<TypeArgument>>();
            for (const auto& p : generics)
            {
                args->push_back(TypeArgument{Type{p.m_Name}, nullptr, p.m_Span});
            }
            shape.m_Args = std::move(args);
            const TypeParameters k_Scope(program, generics);
            return ResolveCheckedTargetType(program, unit, shape, impl.m_TargetSpan);
        }
    }
    return ResolveConformanceTargetNonThrowing(program, unit, impl.m_Target, impl.m_TargetSpan);
}
// A struct target uses its method table. An unsupported target remains
// poisoned until the statement pass reports the primary diagnostic.
auto ResolveStatementMethodTypeNonThrowing(const Program& program, Unit& unit, Function& f, const std::string& method)
    -> std::expected<std::optional<Type>, SemaBailKind>
{
    if (!f.m_ConformanceStatement)
    {
        return std::unexpected(SemaBailKind::Poisoned);
    }
    auto& impl = unit.m_Module.m_StatementRecords[*f.m_ConformanceStatement];
    if (impl.m_Poisoned || !impl.m_ResolvedTarget)
    {
        return std::unexpected(SemaBailKind::Poisoned);
    }
    const auto& target = *impl.m_ResolvedTarget;
    if (program.m_Structures->contains(target.m_Name))
    {
        return std::optional<Type>{std::nullopt};
    }
    if (!IsStatementMethodTarget(program, target))
    {
        return std::unexpected(SemaBailKind::Poisoned);
    }
    for (const auto& g : unit.m_Module.m_Functions)
    {
        // IS1 A6 slice 3: qualified members key apart (D719); same keys are E0101.
        if (&g != &f && g.m_ConformanceStatement && g.m_MethodType && *g.m_MethodType == target &&
            !g.m_ConformanceQualifier && !f.m_ConformanceQualifier &&
            g.m_Name.substr(g.m_Name.rfind('.') + 1) == method)
        {
            return std::unexpected(FailNonThrowing(*unit.m_Source, "E0416",
                                                   "method '" + method + "' is already defined for " +
                                                       DisplayType(target) +
                                                       " (another conformance); interfaces sharing a method name need "
                                                       "distinct methods or an adapter type",
                                                   f.m_Span));
        }
    }
    return std::optional<Type>{target};
}
// The struct a statement method belongs to. A failing case poisons the method
// quietly: check_statements names the statement (non-struct target, alias,
// self-qualified path). A foreign target (local interface, type elsewhere)
// registers the method on the struct, one name per type (D566).
auto RegisterStatementMethodNonThrowing(const Program& program, Unit& unit, Function& f, const std::string& owner,
                                        const std::string& method) -> std::expected<Structure*, SemaBailKind>
{
    if (!f.m_ConformanceStatement)
    {
        return std::unexpected(SemaBailKind::Poisoned);
    }
    auto& impl = unit.m_Module.m_StatementRecords[*f.m_ConformanceStatement];
    if (impl.m_Poisoned || !impl.m_ResolvedTarget)
    {
        return std::unexpected(SemaBailKind::Poisoned);
    }
    const auto k_Found = program.m_Structures->find(impl.m_ResolvedTarget->m_Name);
    if (k_Found == program.m_Structures->end())
    {
        return std::unexpected(SemaBailKind::Poisoned);
    }
    auto& structure = *k_Found->second;
    if (structure.m_ModuleName == unit.m_Module.m_Name)
    {
        if (unit.m_Module.m_Name + '.' + owner != ConformanceKey(program, structure.m_Type))
        {
            return std::unexpected(SemaBailKind::Poisoned);
        }
        return &structure;
    }
    if (!NamesForeignStructure(program, unit, owner, structure))
    {
        return std::unexpected(SemaBailKind::Poisoned); // check_statements reports the alias
    }
    if (!structure.m_InterfaceMethods)
    {
        structure.m_InterfaceMethods = std::make_unique<std::map<std::string, std::pair<Function*, const Module*>>>();
    }
    if (f.m_ConformanceQualifier)
    {
        // IS1 A6 slice 3 (D719): qualified members key apart (`Mul<f32>.mul`);
        // `v.m()` reaches a sole one by name, several stay call-by-key (E0102 on
        // `v.m()`).
        const auto k_Key = QualifiedMemberName(f).substr(owner.size() + 1);
        auto& methods = *structure.m_InterfaceMethods;
        if (const auto k_Plain = methods.find(method); k_Plain != methods.end())
        {
            if (k_Plain->second.first && k_Plain->second.first->m_ConformanceQualifier)
            {
                methods.erase(k_Plain);
            }
        }
        else if (!std::ranges::any_of(methods,
                                      [&](const auto& m)
                                      {
                                          return m.second.first && m.second.first != &f &&
                                                 m.second.first->m_ConformanceQualifier &&
                                                 m.first.ends_with('.' + method);
                                      }))
        {
            methods[method] = {&f, &unit.m_Module};
        }
        methods[k_Key] = {&f, &unit.m_Module};
        return &structure;
    }
    // is1-a6c review SHOULD: a sole qualified member's plain-name alias never
    // clashes; the plain method takes the name (same result whichever is declared
    // first).
    const auto k_Alias = structure.m_InterfaceMethods->find(method);
    bool clash = k_Alias != structure.m_InterfaceMethods->end() &&
                 !(k_Alias->second.first && k_Alias->second.first->m_ConformanceQualifier);
    for (const auto& other : program.m_Units)
    {
        if (other->m_Module.m_Name != structure.m_ModuleName)
        {
            continue;
        }
        for (const auto& g : other->m_Module.m_Functions)
        {
            clash = clash || g.m_Name == structure.m_Name + '.' + method;
        }
    }
    for (const auto& field : structure.m_Fields)
    {
        clash = clash || field.m_Name == method;
    }
    if (clash)
    {
        return std::unexpected(FailNonThrowing(*unit.m_Source, "E0416",
                                               "method '" + method + "' is already defined for " +
                                                   DisplayType(*impl.m_ResolvedTarget) +
                                                   " (inherent, field or another conformance); interfaces sharing a "
                                                   "method name need distinct methods or an adapter type",
                                               f.m_Span));
    }
    (*structure.m_InterfaceMethods)[method] = {&f, &unit.m_Module};
    return &structure;
}
auto ResolveConformanceTarget(Program& program, Unit& unit, const Type& written, Span writtenSpan) -> Type
{
    auto res = ResolveConformanceTargetNonThrowing(program, unit, written, writtenSpan);
    if (!res)
    {
        return Type{};
    }
    return std::move(*res);
}

} // namespace Agni
