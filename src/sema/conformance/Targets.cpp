#include "sema/conformance/Targets.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/stop.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/program.h"
#include "model/qualified_member.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/generics/interface_bounds.h"
#include "sema/generics/parameters.h"
#include "sema/generics/type_parameters.h"
#include "sema/imported_symbols.h"
#include "sema/member_lookup.h"
#include "sema/types/construction.h"
#include "sema/types/resolve.h"
#include "sema/types/template_resolution.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux
{

auto IsStatementMethodTarget(const Program& program, const Type& t) -> bool
{
    if (t.form == Type::Optional || t.form == Type::Result)
    {
        return true;
    }
    if (t.form != Type::Named)
    {
        return false;
    }
    return program.enumerations->contains(t.name) || t.numeric() || t.name == "bool" || t.character();
}
// A foreign impl target written as `module::Type` itself, not a local or
// qualified alias (spec 11: conformance through an alias is unsupported).
auto NamesForeignType(Program& program, Unit& unit, const std::string& written, const std::string& name,
                      const std::string& moduleName) -> bool
{
    const auto dot = written.rfind('.');
    if (dot == std::string::npos || written.substr(dot + 1) != name)
    {
        return false;
    }
    const Module* home = ExactModule(program, unit, written.substr(0, dot));
    return home && home->name == moduleName;
}
namespace
{
auto NamesForeignStructure(Program& program, Unit& unit, const std::string& written, const Structure& structure) -> bool
{
    return NamesForeignType(program, unit, written, structure.name, structure.module_name);
}
} // namespace
// c5 slice 4 (D479): `impl I for Holder` on a local generic struct / enum
// targets the template; its params are implicit (as for `fn Holder.m`, D476),
// so the resolved target is the parametric shape `Holder<T>`. Args on the
// target (one instance) are E0102; a generic type from another module is E0901
// for now.
auto ResolveConformanceTargetNonThrowing(Program& program, Unit& unit, const Type& written,
                                         Span writtenSpan) -> std::expected<Type, SemaBailKind>
{
    Module* owner = nullptr;
    auto [structure, enumeration] = written.form == Type::Named
                                        ? FindTemplate(program, unit, written.name.str(), &owner)
                                        : std::pair<Structure*, Enumeration*>{};
    if (!structure && !enumeration)
    {
        return ResolveType(program, unit, written, writtenSpan);
    }
    if (owner != &unit.module)
    {
        return std::unexpected(
            FailNonThrowing(*unit.source, "E0901", "impls for a generic type of another module are not implemented",
                            writtenSpan));
    }
    if (written.args)
    {
        return std::unexpected(FailNonThrowing(
            *unit.source, "E0102",
            "a conformance for a generic type names the template bare (" + written.name.str() +
                " impl I); its type parameters are implicit, one "
                "conformance for every instance",
            writtenSpan));
    }
    const auto& generics = structure ? structure->generics : enumeration->generics;
    Type shape{written.name};
    auto args = std::make_shared<std::vector<TypeArgument>>();
    for (const auto& p : generics)
    {
        args->push_back(TypeArgument{Type{p.name}, nullptr, p.span});
    }
    shape.args = std::move(args);
    const TypeParameters scope(program, generics);
    return ResolveType(program, unit, shape, writtenSpan);
}
auto ResolveStatementTargetNonThrowing(Program& program, Unit& unit,
                                       const StatementRecord& impl) -> std::expected<Type, SemaBailKind>
{
    if (!impl.statement_generics.empty())
    {
        const bool is_option = impl.target.form == Type::Named && impl.target.name == "Option" && !impl.target.args &&
                               !HasScopeItem(unit, "Option");
        if (is_option)
        {
            if (impl.statement_generics.size() != 1 || impl.statement_generics[0].const_type)
            {
                return std::unexpected(FailNonThrowing(*unit.source, "E0102",
                                                       "`Option` takes 1 type parameter; conditional conformance "
                                                       "must match",
                                                       impl.target_span));
            }
            Type elem{impl.statement_generics[0].name};
            elem.form = Type::Parameter;
            return Type::compose(Type::Optional, std::move(elem));
        }
        const bool is_result = impl.target.form == Type::Named && impl.target.name == "Result" && !impl.target.args &&
                               !HasScopeItem(unit, "Result");
        if (is_result)
        {
            if (impl.statement_generics.size() != 2 || impl.statement_generics[0].const_type ||
                impl.statement_generics[1].const_type)
            {
                return std::unexpected(FailNonThrowing(*unit.source, "E0102",
                                                       "`Result` takes 2 type parameters; conditional conformance "
                                                       "must match",
                                                       impl.target_span));
            }
            Type ok_t{impl.statement_generics[0].name};
            ok_t.form = Type::Parameter;
            Type err_t{impl.statement_generics[1].name};
            err_t.form = Type::Parameter;
            return Type::result(std::move(ok_t), std::move(err_t));
        }
        Module* owner = nullptr;
        auto [structure, enumeration] = impl.target.form == Type::Named
                                            ? FindTemplate(program, unit, impl.target.name.str(), &owner)
                                            : std::pair<Structure*, Enumeration*>{};
        if (structure || enumeration)
        {
            const auto& generics = structure ? structure->generics : enumeration->generics;
            if (generics.size() != impl.statement_generics.size())
            {
                return std::unexpected(
                    FailNonThrowing(*unit.source, "E0102",
                                    "'" + impl.target.name.str() + "' has " + std::to_string(generics.size()) +
                                        " type parameter(s); conditional conformance names " +
                                        std::to_string(impl.statement_generics.size()),
                                    impl.target_span));
            }
            for (size_t i = 0; i < generics.size(); ++i)
            {
                const auto& sg = impl.statement_generics[i];
                const bool ok = generics[i].const_type ? ConstHeadParamMatches(generics[i], sg)
                                                       : (generics[i].name == sg.name && !sg.const_type);
                if (!ok)
                {
                    return std::unexpected(
                        FailNonThrowing(*unit.source, "E0102",
                                        "conditional conformance parameter '" + sg.name +
                                            "' must match declaration parameter '" + generics[i].name +
                                            "' in name and order",
                                        sg.span));
                }
            }
            Type shape{impl.target.name};
            auto args = std::make_shared<std::vector<TypeArgument>>();
            for (const auto& p : generics)
            {
                args->push_back(TypeArgument{Type{p.name}, nullptr, p.span});
            }
            shape.args = std::move(args);
            const TypeParameters scope(program, generics);
            return ResolveType(program, unit, shape, impl.target_span);
        }
    }
    return ResolveConformanceTargetNonThrowing(program, unit, impl.target, impl.target_span);
}
// A struct target uses its method table. An unsupported target remains
// poisoned until the statement pass reports the primary diagnostic.
auto ResolveStatementMethodTypeNonThrowing(Program& program, Unit& unit, Function& f, const std::string& method)
    -> std::expected<std::optional<Type>, SemaBailKind>
{
    auto& impl = unit.module.statement_records[*f.conformance_statement];
    if (impl.poisoned || !impl.resolved_target)
    {
        return std::unexpected(SemaBailKind::kPoisoned);
    }
    const auto& target = *impl.resolved_target;
    if (program.structures->contains(target.name))
    {
        return std::optional<Type>{std::nullopt};
    }
    if (!IsStatementMethodTarget(program, target))
    {
        return std::unexpected(SemaBailKind::kPoisoned);
    }
    for (const auto& g : unit.module.functions)
    {
        // IS1 A6 slice 3: qualified members key apart (D719); same keys are E0101.
        if (&g != &f && g.conformance_statement && g.method_type && *g.method_type == target &&
            !g.conformance_qualifier && !f.conformance_qualifier && g.name.substr(g.name.rfind('.') + 1) == method)
        {
            return std::unexpected(
                FailNonThrowing(*unit.source, "E0416",
                                "method '" + method + "' is already defined for " + display_type(target) +
                                    " (another conformance); interfaces sharing a method name need "
                                    "distinct methods or an adapter type",
                                f.span));
        }
    }
    return std::optional<Type>{target};
}
// The struct a statement method belongs to. A failing case poisons the method
// quietly: check_statements names the statement (non-struct target, alias,
// self-qualified path). A foreign target (local interface, type elsewhere)
// registers the method on the struct, one name per type (D566).
auto RegisterStatementMethodNonThrowing(Program& program, Unit& unit, Function& f, const std::string& owner,
                                        const std::string& method) -> std::expected<Structure*, SemaBailKind>
{
    auto& impl = unit.module.statement_records[*f.conformance_statement];
    if (impl.poisoned || !impl.resolved_target)
    {
        return std::unexpected(SemaBailKind::kPoisoned);
    }
    auto found = program.structures->find(impl.resolved_target->name);
    if (found == program.structures->end())
    {
        return std::unexpected(SemaBailKind::kPoisoned);
    }
    auto& structure = *found->second;
    if (structure.module_name == unit.module.name)
    {
        if (unit.module.name + '.' + owner != ConformanceKey(program, structure.type))
        {
            return std::unexpected(SemaBailKind::kPoisoned);
        }
        return &structure;
    }
    if (!NamesForeignStructure(program, unit, owner, structure))
    {
        return std::unexpected(SemaBailKind::kPoisoned); // check_statements reports the alias
    }
    if (!structure.interface_methods)
    {
        structure.interface_methods = std::make_unique<std::map<std::string, std::pair<Function*, const Module*>>>();
    }
    if (f.conformance_qualifier)
    {
        // IS1 A6 slice 3 (D719): qualified members key apart (`Mul<f32>.mul`);
        // `v.m()` reaches a sole one by name, several stay call-by-key (E0102 on
        // `v.m()`).
        const auto key = qualified_member_name(f).substr(owner.size() + 1);
        auto& methods = *structure.interface_methods;
        if (auto plain = methods.find(method); plain != methods.end())
        {
            if (plain->second.first && plain->second.first->conformance_qualifier)
            {
                methods.erase(plain);
            }
        }
        else if (!std::ranges::any_of(methods,
                                      [&](const auto& m)
                                      {
                                          return m.second.first && m.second.first != &f &&
                                                 m.second.first->conformance_qualifier &&
                                                 m.first.ends_with('.' + method);
                                      }))
        {
            methods[method] = {&f, &unit.module};
        }
        methods[key] = {&f, &unit.module};
        return &structure;
    }
    // is1-a6c review SHOULD: a sole qualified member's plain-name alias never
    // clashes; the plain method takes the name (same result whichever is declared
    // first).
    const auto alias = structure.interface_methods->find(method);
    bool clash = alias != structure.interface_methods->end() &&
                 !(alias->second.first && alias->second.first->conformance_qualifier);
    for (const auto& other : program.units)
    {
        if (other->module.name != structure.module_name)
        {
            continue;
        }
        for (const auto& g : other->module.functions)
        {
            clash = clash || g.name == structure.name + '.' + method;
        }
    }
    for (const auto& field : structure.fields)
    {
        clash = clash || field.name == method;
    }
    if (clash)
    {
        return std::unexpected(
            FailNonThrowing(*unit.source, "E0416",
                            "method '" + method + "' is already defined for " + display_type(*impl.resolved_target) +
                                " (inherent, field or another conformance); interfaces sharing a "
                                "method name need distinct methods or an adapter type",
                            f.span));
    }
    (*structure.interface_methods)[method] = {&f, &unit.module};
    return &structure;
}
namespace
{
// Commit 2 bridge for unmigrated passes callers (removed in Commit 3).
[[noreturn]] void ThrowBail(SemaBailKind bail)
{
    if (bail == SemaBailKind::kPoisoned)
    {
        throw Poisoned{};
    }
    throw Stop{};
}
} // namespace
auto ResolveConformanceTarget(Program& program, Unit& unit, const Type& written, Span writtenSpan) -> Type
{
    auto res = ResolveConformanceTargetNonThrowing(program, unit, written, writtenSpan);
    if (!res)
    {
        ThrowBail(res.error());
    }
    return std::move(*res);
}
auto ResolveStatementTarget(Program& program, Unit& unit, const StatementRecord& impl) -> Type
{
    auto res = ResolveStatementTargetNonThrowing(program, unit, impl);
    if (!res)
    {
        ThrowBail(res.error());
    }
    return std::move(*res);
}
auto ResolveStatementMethodType(Program& program, Unit& unit, Function& f, const std::string& method)
    -> std::optional<Type>
{
    auto res = ResolveStatementMethodTypeNonThrowing(program, unit, f, method);
    if (!res)
    {
        ThrowBail(res.error());
    }
    return std::move(*res);
}
auto RegisterStatementMethod(Program& program, Unit& unit, Function& f, const std::string& owner,
                             const std::string& method) -> Structure*
{
    auto res = RegisterStatementMethodNonThrowing(program, unit, f, owner, method);
    if (!res)
    {
        ThrowBail(res.error());
    }
    return *res;
}

} // namespace crux
