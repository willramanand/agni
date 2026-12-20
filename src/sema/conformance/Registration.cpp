#include "sema/conformance/Registration.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "diagnostics/diagnostic.h"
#include "language/lang_items.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/program.h"
#include "model/qualified_member.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/body/AsyncOperations.hpp"
#include "sema/conformance/AssociatedChecks.hpp"
#include "sema/conformance/AssociatedConstants.hpp"
#include "sema/conformance/DefaultMethods.hpp"
#include "sema/conformance/InterfaceResolution.hpp"
#include "sema/conformance/Requirements.hpp"
#include "sema/conformance/Rules.hpp"
#include "sema/conformance/Targets.hpp"
#include "sema/generics/interface_bounds.h"
#include "sema/generics/parameters.h"
#include "sema/generics/type_parameters.h"
#include "sema/passes/declaration_recovery.h"
#include "sema/passes/deprecation.h"
#include "sema/passes/deprecation_scope.h"
#include "sema/passes/marker_declarations.h"
#include "sema/passes/signatures.h"
#include "sema/types/resolve.h"
#include "sema/types/template_resolution.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux
{

void ConformanceRegistration::Register(Unit& unit, Source* operationSource)
{
    CheckStatements(unit, operationSource);
    CheckListed(unit, operationSource);
    m_Constants.CheckUnclaimed(m_Recovery, unit);
}
void ConformanceRegistration::CheckStatements(Unit& unit, Source* operationSource)
{
    auto& program = m_Program;
    auto& module = unit.module;
    auto& source = *unit.source;
    m_Declared.clear();
    for (size_t index = 0; index < module.statement_records.size(); ++index)
    {
        auto& impl = module.statement_records[index];
        m_Recovery.Check(
            source, impl,
            [&]() -> SemaBailKind
            {
                const std::string path = impl.interface_type.name;
                auto resolved = ResolveInterface(program, unit, impl.interface_type, impl.interface_span,
                                                 [&]
                                                 {
                                                     return *impl.resolved_target;
                                                 });
                if (resolved.m_Bail != SemaBailKind::kNone)
                {
                    return resolved.m_Bail;
                }
                Interface* interface = resolved.m_Interface;
                CheckConformanceSafety(source, impl.unsafe_marker, *interface, impl.span);
                Module* home = resolved.m_Home;
                Unit* owner = resolved.m_Owner;
                const std::string& instance = resolved.m_Instance;
                auto& arguments = resolved.m_Arguments;
                auto& instance_arguments = resolved.m_InstanceArguments;
                const bool local_argument = resolved.m_LocalArgument;
                const auto& target = *impl.resolved_target;
                const bool is_option = target.form == Type::Optional;
                const bool is_result = target.form == Type::Result;
                const bool is_builtin_generic = is_option || is_result;
                // A statement reads in its own spelling (`u32 impl Hash`, D715).
                const std::string what = display_type(target) + " impl " + path;
                auto structure = program.structures->find(target.name);
                auto enumeration = program.enumerations->find(target.name);
                const bool primitive = is_builtin_generic || (structure == program.structures->end() &&
                                                              IsStatementMethodTarget(program, target) &&
                                                              enumeration == program.enumerations->end());
                if (!is_builtin_generic && structure == program.structures->end() &&
                    !IsStatementMethodTarget(program, target))
                {
                    return FailNonThrowing(source, "E0901", "impls for this kind of type are not implemented",
                                           impl.target_span);
                }
                // A primitive or built-in optional has no defining module: only the
                // interface's module may impl for it (D570; spec 11 coherence).
                std::string type_module, type_name = is_option   ? std::string("Option")
                                                     : is_result ? std::string("Result")
                                                                 : target.name.str();
                bool type_public = true;
                if (is_builtin_generic)
                {
                }
                else if (structure != program.structures->end())
                {
                    type_module = structure->second->module_name;
                    type_name = structure->second->name;
                    type_public = structure->second->public_symbol;
                }
                else if (!primitive)
                {
                    type_module = enumeration->second->module_name;
                    type_name = enumeration->second->name;
                    type_public = enumeration->second->public_symbol;
                }
                const bool foreign = type_module != module.name;
                // Spec 11 coherence, one rule (D700): the module defines T, I or a type
                // in I's arguments (`f32 impl Mul<Vec3>;` lives in Vec3's module).
                if (foreign && home != &module && !local_argument)
                {
                    return FailNonThrowing(source, "E0415",
                                           "conformance " + what +
                                               " must be in the module defining one of its parts: "
                                               "the interface (" +
                                               home->name + ")" +
                                               (primitive ? "" : ", the type (" + type_module + ")") +
                                               " or a type in the interface's arguments" +
                                               (primitive ? "; a primitive has no module" : ""),
                                           impl.span);
                }
                // The parser names each method after the written target; only the bare
                // local type name, or a module path to a foreign type, finds its type in
                // the signature pass (an alias or a path through the module's own name
                // poisons the methods quietly).
                if (primitive && !is_builtin_generic && impl.target.name != target.name)
                {
                    return FailNonThrowing(source, "E0111",
                                           "conformance through an alias is not supported; name the "
                                           "primitive '" +
                                               display_type(target) + "'",
                                           impl.target_span);
                }
                if (foreign && !primitive && !NamesForeignType(program, unit, impl.target.name, type_name, type_module))
                {
                    return FailNonThrowing(source, "E0111",
                                           "conformance through an alias is not supported; name the type "
                                           "by its module path",
                                           impl.target_span);
                }
                const auto key = ConformanceKey(program, target); // D479: template's name
                if (!foreign && module.name + '.' + impl.target.name != key)
                {
                    return FailNonThrowing(source, "E0111",
                                           std::string(impl.target.name.find('.') != std::string::npos
                                                           ? "conformance through a qualified path"
                                                           : "conformance through an alias") +
                                               " is not supported; name the struct '" +
                                               target.name.substr(module.name.size() + 1) + "'",
                                           impl.target_span);
                }
                const std::string target_key = is_option   ? std::string("Option")
                                               : is_result ? std::string("Result")
                                                           : target.name.str();
                auto& lists = m_Declared[{instance, target_key}];
                if (std::ranges::find(lists, instance_arguments) != lists.end())
                {
                    return FailNonThrowing(source, "E0418",
                                           "interface " + path + " is already implemented for " + display_type(target),
                                           impl.span);
                }
                if (const auto bail =
                        ClaimConformance(program, source, interface, key, instance_arguments, module, impl.span, path,
                                         target);
                    bail != SemaBailKind::kNone)
                {
                    return bail;
                }
                // IS1 A6 slice 3: the conformance_methods args text
                // (check_conformances').
                std::string arguments_text;
                for (const auto& a : instance_arguments)
                {
                    arguments_text += display_type(a) + ',';
                }
                lists.push_back(std::move(instance_arguments));
                // Bound satisfaction (c3 slice 2) trusts the declaration; its body errors
                // are reported here, not again at every generic call. Bounds never name a
                // generic interface, so this key is (interface, type) only; the
                // `declared` lists above compare the interface's arguments structurally
                // (E0418), so `Into<A>` and `Into<B>` for one type are two impls sharing
                // this one conformance entry.
                if (program.conformances.emplace(interface, key).second && &unit == program.units[0].get())
                {
                    program.root_conformances.emplace(interface, key);
                }
                if (const auto bail =
                        RegisterConditions(program, unit, impl.statement_generics, interface, key, arguments_text);
                    bail != SemaBailKind::kNone)
                {
                    return bail;
                }
                std::optional<TypeParameters> stmt_scope;
                if (!impl.statement_generics.empty())
                {
                    stmt_scope.emplace(program, impl.statement_generics);
                }
                RequirementBindings c{owner, &target, {}, interface, std::move(arguments)};
                for (auto& a : impl.types)
                {
                    bool required = false;
                    for (const auto& r : interface->types)
                    {
                        required = required || r.name == a.name;
                    }
                    if (!required)
                    {
                        return FailNonThrowing(source, "E0413", "'" + a.name + "' is not an associated type of " + path,
                                               a.span);
                    }
                    auto assoc_type = ResolveType(program, unit, *a.type, a.span);
                    a.resolved = assoc_type;
                    if (!c.m_Types.emplace(a.name, assoc_type).second)
                    {
                        return FailNonThrowing(source, "E0101", "duplicate associated type '" + a.name + "'", a.span);
                    }
                    if (const auto bail = CheckAssociatedOwnership(source, *interface, a.name, assoc_type, a.span);
                        bail != SemaBailKind::kNone)
                    {
                        return bail;
                    }
                    m_AssociatedChecks.Enqueue({&unit, owner, interface, a.name, assoc_type, a.span});
                }
                for (const auto& r : interface->types)
                {
                    if (!c.m_Types.contains(r.name))
                    {
                        return RecordStop(source, MissingRequirementDiagnostic(
                                                      source, *interface, impl.target.name.str(),
                                                      MissingRequirement::Kind::AssocType, r.name,
                                                      what + " is missing associated type '" + r.name + "'",
                                                      impl.span));
                    }
                }
                if (const auto bail = m_Constants.CheckNonThrowing(program, unit, owner, *interface,
                                                                   impl.target.name.str(), key, what, impl.span);
                    bail != SemaBailKind::kNone)
                {
                    return bail;
                }
                // D475: `T.Name` maps through this once a generic instance binds T.
                if (&unit == program.units[0].get() && !program.associated_types.contains({interface, target_key}))
                {
                    program.root_associated_types.emplace(interface, target_key);
                }
                program.associated_types[{interface, target_key}] = c.m_Types;
                if (!interface->generics.empty())
                { // D737: also keyed with the args
                    const std::string with_args = std::string(target_key).append(1, '|').append(arguments_text);
                    if (&unit == program.units[0].get() && !program.associated_types.contains({interface, with_args}))
                    {
                        program.root_associated_types.emplace(interface, with_args);
                    }
                    program.associated_types[{interface, with_args}] = c.m_Types;
                }
                const bool exposed = interface->public_symbol && type_public;
                std::set<std::string> implemented;
                for (auto& f : module.functions)
                {
                    if (f.conformance_statement != index &&
                        std::ranges::find(f.also_implements, index) == f.also_implements.end())
                    {
                        continue;
                    }
                    const auto method = f.name.substr(f.name.rfind('.') + 1);
                    implemented.insert(method);
                    if (f.poisoned)
                    {
                        continue; // its own error is reported
                    }
                    const Function* r = nullptr;
                    for (const auto& candidate : interface->requirements)
                    {
                        if (candidate.name == method)
                        {
                            r = &candidate;
                        }
                    }
                    if (!r)
                    {
                        std::string message = "'" + method;
                        message += "' is not a requirement of ";
                        message += path;
                        return FailNonThrowing(source, "E0413", std::move(message), f.span);
                    }
                    if (const auto bail = CheckOperatorResult(program, source, *interface, f);
                        bail != SemaBailKind::kNone)
                    {
                        return bail;
                    }
                    if (const auto bail = CheckRequirementBounds(source, path, f, impl.statement_generics);
                        bail != SemaBailKind::kNone)
                    {
                        return bail;
                    }
                    if (const auto bail = CheckLendingImplementation(source, *c.m_Interface, *r, f);
                        bail != SemaBailKind::kNone)
                    {
                        return bail;
                    }
                    SemaBailKind match_bail = SemaBailKind::kNone;
                    bool same = m_Requirements.MatchesNonThrowing(*r, f, c, match_bail);
                    if (match_bail != SemaBailKind::kNone)
                    {
                        return match_bail;
                    }
                    if (!same)
                    {
                        std::string message = "'" + method;
                        message += "' does not match the signature ";
                        message += path;
                        message += " requires (after Self = ";
                        message += display_type(target);
                        message += ')';
                        return FailNonThrowing(source, "E0413", std::move(message), f.span);
                    }
                    if (exposed && !f.public_symbol)
                    {
                        std::string message = "'" + method;
                        message += "' implements public interface ";
                        message += path;
                        message += " for a public type, so it must be 'pub'";
                        return FailNonThrowing(source, "E0417", std::move(message), f.span);
                    }
                    // IS1 A6 slice 3: bound dispatch reaches a statement's method by key
                    // (a qualified member has no `T.m` link name).
                    program.conformance_methods[{interface, key, arguments_text, method}] = {&f, &module};
                    if (r->async_function)
                    {
                        RecordAssociatedOperation(program, unit, operationSource, f, r->name, c.m_Types);
                    }
                }
                for (const auto& r : interface->requirements)
                {
                    if (!implemented.contains(r.name))
                    {
                        if (r.default_template)
                        {
                            const std::string link = "crux_fn_" + unit.module.name + "$stmt$" + std::to_string(index) +
                                                     '$' + key + '.' + r.name;
                            Function* fn = SynthesizeDefaultMethod(
                                program, m_Defaults, unit, *interface, r, target, impl.target.name.str(), link,
                                impl.span, exposed,
                                impl.statement_generics.empty() ? nullptr : &impl.statement_generics, lists.back(),
                                c.m_Types, index);
                            program.conformance_methods[{interface, key, arguments_text, r.name}] = {fn, &module};
                            if (r.async_function)
                            {
                                RecordAssociatedOperation(program, unit, operationSource, *fn, r.name, c.m_Types);
                            }
                            if (auto st_it = program.structures->find(key); st_it != program.structures->end())
                            {
                                if (!st_it->second->interface_methods)
                                {
                                    st_it->second->interface_methods =
                                        std::make_unique<std::map<std::string, std::pair<Function*, const Module*>>>();
                                }
                                (*st_it->second->interface_methods)[r.name] = {fn, &module};
                            }
                            continue;
                        }
                        return RecordStop(source, MissingRequirementDiagnostic(
                                                      source, *interface, impl.target.name.str(),
                                                      MissingRequirement::Kind::Method, r.name,
                                                      what + " is missing method '" + r.name + "'", impl.span));
                    }
                }
                program.associated_types[{interface, target_key}] = c.m_Types;
                if (!interface->generics.empty())
                {
                    const std::string with_args = std::string(target_key).append(1, '|').append(arguments_text);
                    program.associated_types[{interface, with_args}] = c.m_Types;
                }
                return SemaBailKind::kNone;
            });
    }
}
namespace
{
// IS1 A2 (spec 11): list conformances `struct T impl I, J` / `enum E impl I`
// (T's module by construction, so coherence holds) and module-scope `type
// T.Name = X;`. Requirement `m` of (I, T) is the inherent `fn T.m`; one method
// may meet several interfaces. Runs after the unit's signature pass, before
// instance bounds are checked (D478).
// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
// (Conformance)
struct ListConformance
{
    ConformanceDecl* m_Declaration;
    ResolvedInterface m_Interface;
    RequirementBindings m_Bindings;
    std::string m_Key;
    std::string m_Arguments;
};
} // namespace
void ConformanceRegistration::CheckListed(Unit& unit, Source* operationSource)
{
    auto& program = m_Program;
    auto& module = unit.module;
    auto& source = *unit.source;
    // Owner -> its module-scope methods, built once (no impls x fns scan).
    std::map<std::string, std::map<std::string, Function*>> methods;
    for (auto& f : module.functions)
    {
        const auto dot = f.name.find('.');
        if (!f.conformance_statement && !f.receiver_path && dot != std::string::npos)
        {
            methods[f.name.substr(0, dot)].emplace(f.name.substr(dot + 1), &f);
        }
    }
    // IS1 A6: (owner, interface, resolved args, method) -> the qualified member.
    std::map<std::tuple<std::string, const Interface*, std::string, std::string>, Function*> qualified;
    std::set<const Function*> qualified_used;
    for (auto& f : module.functions)
    {
        if (!f.conformance_qualifier || f.poisoned || f.conformance_statement ||
            f.receiver_path->name.str().find('.') != std::string::npos)
        {
            continue;
        }
        m_Recovery.Enter(
            source, f,
            [&]() -> SemaBailKind
            {
                SemaBailKind self_bail = SemaBailKind::kNone;
                auto resolved =
                    ResolveInterface(program, unit, *f.conformance_qualifier, f.span,
                                     [&]() -> Type
                                     {
                                         auto target =
                                             ResolveConformanceTargetNonThrowing(program, unit, *f.receiver_path,
                                                                                 f.span);
                                         if (!target)
                                         {
                                             self_bail = target.error();
                                             return {};
                                         }
                                         return std::move(*target);
                                     });
                if (self_bail != SemaBailKind::kNone)
                {
                    return self_bail;
                }
                if (resolved.m_Bail != SemaBailKind::kNone)
                {
                    return resolved.m_Bail;
                }
                std::string arguments;
                for (const auto& a : resolved.m_InstanceArguments)
                {
                    arguments += display_type(a) + ',';
                }
                const auto dot = f.name.rfind('.');
                qualified[{f.name.substr(0, dot), resolved.m_Interface, arguments, f.name.substr(dot + 1)}] = &f;
                return SemaBailKind::kNone;
            });
    }
    std::vector<ListConformance> list;
    list.reserve(module.conformances.size());
    // Targets with a conformance whose interface failed to resolve: their `type
    // T.Name` cannot be matched, so it stays silent (one diagnostic per mistake).
    std::set<std::string> failed_targets;
    for (auto& decl : module.conformances)
    {
        if (decl.statement)
        {
            continue; // IS1 A3
        }
        bool resolving = false;
        const auto note_failure = [&]
        {
            if (decl.poisoned && resolving)
            {
                failed_targets.insert(decl.target.name.str());
            }
        };
        m_Recovery.Check(
            source, decl,
            [&]() -> SemaBailKind
            {
                const std::string path = decl.interface_type.name;
                if (decl.negated || IsMarkerOverride(unit, decl))
                {
                    return SemaBailKind::kNone; // H4.1 / LC3 / LC6: capability override or opt-out
                }
                resolving = true;
                // is1-c3b: `struct Wrap<T> impl Tag<T>` / `enum E<T> impl I<T>` -> the
                // declaration's own generic parameters are in scope in the item's
                // arguments. The decl names its declaration (no name scan); the opaque
                // parameter types are keyed by the declaration's own GenericParam
                // addresses.
                const std::vector<GenericParam>* generics = nullptr;
                bool owner_deprecated = false;
                if (decl.owner)
                {
                    assert(decl.owner_enumeration ? module.enumerations[*decl.owner].name == decl.target.name
                                                  : module.structures[*decl.owner].name == decl.target.name);
                    generics = decl.owner_enumeration ? &module.enumerations[*decl.owner].generics
                                                      : &module.structures[*decl.owner].generics;
                    owner_deprecated = decl.owner_enumeration
                                           ? FindDeprecation(module.enumerations[*decl.owner].annotations).has_value()
                                           : FindDeprecation(module.structures[*decl.owner].annotations).has_value();
                }
                const DeprecatedSuppressGuard owner_dep(owner_deprecated);
                SemaBailKind self_bail = SemaBailKind::kNone;
                auto resolved = [&]
                {
                    std::optional<TypeParameters> scope;
                    if (generics && !generics->empty())
                    {
                        scope.emplace(program, *generics);
                    }
                    return ResolveInterface(program, unit, decl.interface_type, decl.interface_span,
                                            [&]() -> Type
                                            {
                                                auto res = ResolveConformanceTargetNonThrowing(
                                                    program, unit, decl.target, decl.target_span);
                                                if (!res)
                                                {
                                                    self_bail = res.error();
                                                    return {};
                                                }
                                                return std::move(*res);
                                            });
                }();
                if (self_bail != SemaBailKind::kNone)
                {
                    return self_bail;
                }
                if (resolved.m_Bail != SemaBailKind::kNone)
                {
                    return resolved.m_Bail;
                }
                resolving = false;
                CheckConformanceSafety(source, decl.unsafe_marker, *resolved.m_Interface, decl.span);
                auto resolved_target =
                    ResolveConformanceTargetNonThrowing(program, unit, decl.target, decl.target_span);
                if (!resolved_target)
                {
                    return resolved_target.error();
                }
                decl.resolved_target = std::move(*resolved_target);
                const auto& target = *decl.resolved_target;
                auto& lists = m_Declared[{resolved.m_Instance, target.name.str()}];
                if (std::ranges::find(lists, resolved.m_InstanceArguments) != lists.end())
                {
                    return FailNonThrowing(source, "E0418",
                                           "interface " + path + " is already declared for " + display_type(target),
                                           decl.span);
                }
                const auto key = ConformanceKey(program, target); // D479: template's name
                if (const auto bail =
                        ClaimConformance(program, source, resolved.m_Interface, key, resolved.m_InstanceArguments,
                                         module, decl.span, path, target);
                    bail != SemaBailKind::kNone)
                {
                    return bail;
                }
                lists.push_back(resolved.m_InstanceArguments);
                if (program.conformances.emplace(resolved.m_Interface, key).second && &unit == program.units[0].get())
                {
                    program.root_conformances.emplace(resolved.m_Interface, key);
                }
                std::string arguments;
                for (const auto& a : resolved.m_InstanceArguments)
                {
                    arguments += display_type(a) + ',';
                }
                if (const auto bail =
                        RegisterConditions(program, unit, decl.statement_generics, resolved.m_Interface, key,
                                           arguments);
                    bail != SemaBailKind::kNone)
                {
                    return bail;
                }
                RequirementBindings c{resolved.m_Owner, &target, {}, resolved.m_Interface, resolved.m_Arguments};
                list.push_back({&decl, std::move(resolved), std::move(c), key, arguments});
                return SemaBailKind::kNone;
            });
        note_failure();
    }
    // `type T.Name = X;` / `type T.I<A>.Name = X;`: the short form belongs to the
    // one conformance of T whose interface declares Name (E0416 when several do).
    // One diagnostic per mistake: an unresolved interface silences T's unmatched
    // `type T.Name`, a failed `type T.Name` the missing-type report (is1-a2
    // review).
    std::set<std::pair<std::string, std::string>> failed_definitions;
    for (auto& d : module.associated_definitions)
    {
        if (d.statement)
        {
            continue; // a statement's (check_statements)
        }
        m_Recovery.Check(
            source, d,
            [&]() -> SemaBailKind
            {
                std::optional<ResolvedInterface> qualifier;
                if (d.interface)
                {
                    SemaBailKind self_bail = SemaBailKind::kNone;
                    qualifier = ResolveInterface(program, unit, *d.interface, d.span,
                                                 [&]() -> Type
                                                 {
                                                     auto res = ResolveConformanceTargetNonThrowing(
                                                         program, unit, d.owner, d.span);
                                                     if (!res)
                                                     {
                                                         self_bail = res.error();
                                                         return {};
                                                     }
                                                     return std::move(*res);
                                                 });
                    if (self_bail != SemaBailKind::kNone)
                    {
                        return self_bail;
                    }
                    if (qualifier->m_Bail != SemaBailKind::kNone)
                    {
                        return qualifier->m_Bail;
                    }
                }
                std::vector<ListConformance*> found;
                for (auto& entry : list)
                {
                    if (entry.m_Declaration->poisoned || entry.m_Declaration->target.name != d.owner.name)
                    {
                        continue;
                    }
                    if (qualifier ? entry.m_Interface.m_Interface == qualifier->m_Interface &&
                                        entry.m_Interface.m_InstanceArguments == qualifier->m_InstanceArguments
                                  : std::ranges::any_of(entry.m_Interface.m_Interface->types,
                                                        [&](const auto& a)
                                                        {
                                                            return a.name == d.name;
                                                        }))
                    {
                        found.push_back(&entry);
                    }
                }
                if (found.empty() && failed_targets.contains(d.owner.name.str()))
                {
                    return SemaBailKind::kPoisoned;
                }
                if (found.empty())
                {
                    return FailNonThrowing(source, "E0413",
                                           "'" + d.name + "' is not an associated type of " +
                                               (qualifier ? "interface " + d.interface->name.str() +
                                                                " as declared for " + d.owner.name.str()
                                                          : "any interface " + d.owner.name.str() + " declares"),
                                           d.span);
                }
                // c7 slice 4 (D736): `std::ops` Index + IndexMut with the same `Idx`
                // share one `type T.Output = X;` (IndexMut's place is the Index one, so
                // the two agree).
                const auto index_pair = [&]
                {
                    if (qualifier || found.size() != 2)
                    {
                        return false;
                    }
                    const Interface* a = found[0]->m_Interface.m_Interface;
                    const Interface* b = found[1]->m_Interface.m_Interface;
                    if (found[0]->m_Interface.m_InstanceArguments != found[1]->m_Interface.m_InstanceArguments)
                    {
                        return false;
                    }
                    return (program.is_lang_item(LangItem::Index, a) && program.is_lang_item(LangItem::IndexMut, b)) ||
                           (program.is_lang_item(LangItem::IndexMut, a) && program.is_lang_item(LangItem::Index, b)) ||
                           (program.is_lang_item(LangItem::Deref, a) && program.is_lang_item(LangItem::DerefMut, b)) ||
                           (program.is_lang_item(LangItem::DerefMut, a) && program.is_lang_item(LangItem::Deref, b));
                };
                ListConformance* partner = index_pair() ? found[1] : nullptr;
                if (partner)
                {
                    found.resize(1); // the partner gets the same type below
                }
                if (found.size() > 1)
                {
                    return FailNonThrowing(source, "E0416",
                                           "associated type '" + d.name +
                                               "' is declared by several "
                                               "conformances of " +
                                               d.owner.name.str() + "; qualify: type " + d.owner.name.str() +
                                               ".I<A>." + d.name,
                                           d.span);
                }
                auto& entry = *found.front();
                if (!entry.m_Interface.m_Interface->types.empty() &&
                    !std::ranges::any_of(entry.m_Interface.m_Interface->types,
                                         [&](const auto& a)
                                         {
                                             return a.name == d.name;
                                         }))
                {
                    return FailNonThrowing(source, "E0413",
                                           "'" + d.name + "' is not an associated type of " +
                                               entry.m_Declaration->interface_type.name.str(),
                                           d.span);
                }
                Module* home = nullptr;
                auto [structure, enumeration] = FindTemplate(program, unit, d.owner.name.str(), &home);
                const std::vector<GenericParam> none;
                const auto& scope_generics =
                    structure ? structure->generics : (enumeration ? enumeration->generics : none);
                const TypeParameters scope(program, scope_generics);
                d.resolved = ResolveType(program, unit, d.type, d.span);
                // A bound's `T.Name` maps the template's parameters (bare `T` or compound
                // `Pair<T>`) to the instance's arguments (project_associated, is1-a7).
                if (!entry.m_Bindings.m_Types.emplace(d.name, *d.resolved).second ||
                    (partner && !partner->m_Bindings.m_Types.emplace(d.name, *d.resolved).second))
                {
                    return FailNonThrowing(source, "E0101", "duplicate associated type '" + d.name + "'", d.span);
                }
                // After the emplace: a refused type still answers `Self.Name` (no
                // cascade).
                if (const auto bail = CheckAssociatedOwnership(source, *entry.m_Interface.m_Interface, d.name,
                                                               *d.resolved, d.span);
                    bail != SemaBailKind::kNone)
                {
                    return bail;
                }
                m_AssociatedChecks.Enqueue(
                    {&unit, entry.m_Interface.m_Owner, entry.m_Interface.m_Interface, d.name, *d.resolved, d.span});
                return SemaBailKind::kNone;
            });
        if (d.poisoned)
        {
            failed_definitions.emplace(d.owner.name.str(), d.name);
        }
    }
    for (auto& entry : list)
    {
        auto& decl = *entry.m_Declaration;
        if (decl.poisoned)
        {
            continue;
        }
        m_Recovery.Check(
            source, decl,
            [&]() -> SemaBailKind
            {
                Interface& interface = *entry.m_Interface.m_Interface;
                const auto& target = *decl.resolved_target;
                const std::string path = decl.interface_type.name;
                auto requirement_site = [&](Diagnostic d, Span span, const char* what) -> SemaBailKind
                {
                    if (entry.m_Interface.m_Owner)
                    {
                        d.related.push_back({entry.m_Interface.m_Owner->source->locate(span), what});
                    }
                    return RecordStop(source, std::move(d));
                };
                // This conformance owns its qualified members even when a check below
                // fails first: no follow-on "not a requirement" E0413 for them (cascade).
                for (const auto& r : interface.requirements)
                {
                    if (auto q = qualified.find({decl.target.name.str(), &interface, entry.m_Arguments, r.name});
                        q != qualified.end())
                    {
                        qualified_used.insert(q->second);
                    }
                }
                for (const auto& r : interface.types)
                {
                    if (!entry.m_Bindings.m_Types.contains(r.name) &&
                        !failed_definitions.contains({decl.target.name.str(), r.name}))
                    {
                        return requirement_site(
                            MissingRequirementDiagnostic(
                                source, interface, decl.target.name.str(), MissingRequirement::Kind::AssocType, r.name,
                                display_type(target) + " impl " + path + " is missing associated type '" + r.name +
                                    "'; add `type " + decl.target.name.str() + '.' + r.name + " = ..;`",
                                decl.span),
                            r.span, "associated type declared here");
                    }
                }
                if (const auto bail =
                        m_Constants.CheckNonThrowing(program, unit, entry.m_Interface.m_Owner, interface,
                                                     decl.target.name.str(), entry.m_Key,
                                                     display_type(target) + " impl " + path, decl.span);
                    bail != SemaBailKind::kNone)
                {
                    return bail;
                }
                // Keyed by the template for a generic target (project_associated maps
                // it).
                if (&unit == program.units[0].get() && !program.associated_types.contains({&interface, entry.m_Key}))
                {
                    program.root_associated_types.emplace(&interface, entry.m_Key);
                }
                program.associated_types[{&interface, entry.m_Key}] = entry.m_Bindings.m_Types;
                // c7 slice 5 (D737): also keyed with the args, so a bound with args
                // (`T: ops::Mul<f32>`) projects its own conformance's `T.Output`.
                if (!interface.generics.empty())
                {
                    const std::string with_args = entry.m_Key + '|' + entry.m_Arguments;
                    if (&unit == program.units[0].get() && !program.associated_types.contains({&interface, with_args}))
                    {
                        program.root_associated_types.emplace(&interface, with_args);
                    }
                    program.associated_types[{&interface, with_args}] = entry.m_Bindings.m_Types;
                }
                bool type_public = true;
                if (auto s = program.structures->find(target.name); s != program.structures->end())
                {
                    type_public = s->second->public_symbol;
                }
                else if (auto e = program.enumerations->find(target.name); e != program.enumerations->end())
                {
                    type_public = e->second->public_symbol;
                }
                const std::vector<GenericParam>* owner_generics = nullptr;
                if (decl.owner)
                {
                    owner_generics = decl.owner_enumeration ? &module.enumerations[*decl.owner].generics
                                                            : &module.structures[*decl.owner].generics;
                }
                const bool exposed = interface.public_symbol && type_public;
                const auto owned = methods.find(decl.target.name.str());
                for (const auto& r : interface.requirements)
                {
                    Function* f = nullptr;
                    // IS1 A6 (D701): the qualified `fn T.I<A>.m` first, then `fn T.m`.
                    if (auto q = qualified.find({decl.target.name.str(), &interface, entry.m_Arguments, r.name});
                        q != qualified.end())
                    {
                        f = q->second;
                        qualified_used.insert(f);
                    }
                    else if (owned != methods.end())
                    {
                        if (auto m = owned->second.find(r.name); m != owned->second.end())
                        {
                            f = m->second;
                        }
                    }
                    if (!f && r.default_template)
                    {
                        for (const auto& other : list)
                        {
                            if (&other == &entry || other.m_Declaration->poisoned ||
                                other.m_Declaration->target.name != decl.target.name || !other.m_Interface.m_Interface)
                            {
                                continue;
                            }
                            if (qualified.contains(
                                    {decl.target.name.str(), other.m_Interface.m_Interface, other.m_Arguments, r.name}))
                            {
                                continue;
                            }
                            for (const auto& o : other.m_Interface.m_Interface->requirements)
                            {
                                if (o.name == r.name && o.default_template)
                                {
                                    return FailNonThrowing(
                                        source, "E0416",
                                        "'" + r.name + "' has colliding default implementations from " + path +
                                            " and " + other.m_Declaration->interface_type.name.str() + " for " +
                                            display_type(target) + "; implement `fn " + decl.target.name.str() + '.' +
                                            r.name + "` or qualified members explicitly",
                                        decl.span);
                                }
                            }
                        }
                        const std::string link =
                            "crux_fn_" + unit.module.name + '$' + decl.target.name.str() + '.' + r.name;
                        f = SynthesizeDefaultMethod(program, m_Defaults, unit, interface, r, target,
                                                    decl.target.name.str(), link, decl.span, exposed, owner_generics,
                                                    entry.m_Interface.m_InstanceArguments, entry.m_Bindings.m_Types);
                        if (auto st_it = program.structures->find(entry.m_Key); st_it != program.structures->end())
                        {
                            if (!st_it->second->interface_methods)
                            {
                                st_it->second->interface_methods =
                                    std::make_unique<std::map<std::string, std::pair<Function*, const Module*>>>();
                            }
                            (*st_it->second->interface_methods)[r.name] = {f, &module};
                            if (!TypeMentionsParameter(target) && st_it->second->linear && !f->parameters.empty() &&
                                f->parameters[0].name == "self" && !f->parameters[0].type.reference() &&
                                f->parameters[0].type.form != Type::Owner)
                            {
                                f->linear_consumer = true;
                                auto& consumers = st_it->second->linear_consumers;
                                if (std::ranges::find(consumers, f->name) == consumers.end())
                                {
                                    consumers.push_back(f->name);
                                }
                            }
                        }
                        program.conformance_methods[{&interface, entry.m_Key, entry.m_Arguments, r.name}] = {f,
                                                                                                             &module};
                        if (r.async_function)
                        {
                            RecordAssociatedOperation(program, unit, operationSource, *f, r.name,
                                                      entry.m_Bindings.m_Types);
                        }
                        continue;
                    }
                    if (!f)
                    {
                        return requirement_site(
                            MissingRequirementDiagnostic(
                                source, interface, decl.target.name.str(), MissingRequirement::Kind::Method, r.name,
                                display_type(target) + " impl " + path + " is missing method '" + r.name +
                                    "'; define `fn " + decl.target.name.str() + '.' + r.name + "`",
                                decl.span),
                            r.span, "requirement declared here");
                    }
                    if (f->poisoned)
                    {
                        return SemaBailKind::kPoisoned; // its own error is reported
                    }
                    if (const auto bail = CheckOperatorResult(program, source, interface, *f);
                        bail != SemaBailKind::kNone)
                    {
                        return bail;
                    }
                    if (const auto bail = CheckRequirementBounds(source, path, *f, decl.statement_generics);
                        bail != SemaBailKind::kNone)
                    {
                        return bail;
                    }
                    if (const auto bail =
                            CheckLendingImplementation(source, *entry.m_Bindings.m_Interface, r, *f);
                        bail != SemaBailKind::kNone)
                    {
                        return bail;
                    }
                    SemaBailKind match_bail = SemaBailKind::kNone;
                    const bool matched = m_Requirements.MatchesNonThrowing(r, *f, entry.m_Bindings, match_bail);
                    if (match_bail != SemaBailKind::kNone)
                    {
                        return match_bail;
                    }
                    if (!matched)
                    {
                        // Another conformance of T requiring the same name: one method can
                        // not meet both (spec 11, E0416).
                        for (const auto& other : list)
                        {
                            // A qualified member answers only its own conformance (E0413).
                            if (f->conformance_qualifier)
                            {
                                break;
                            }
                            if (&other == &entry || other.m_Declaration->target.name != decl.target.name ||
                                !other.m_Interface.m_Interface)
                            {
                                continue;
                            }
                            for (const auto& o : other.m_Interface.m_Interface->requirements)
                            {
                                if (o.name == r.name)
                                {
                                    return FailNonThrowing(
                                        source, "E0416",
                                        "'" + r.name + "' is required by " + path + " and " +
                                            other.m_Declaration->interface_type.name.str() +
                                            " with incompatible signatures for " + display_type(target) +
                                            "; one method cannot meet both",
                                        f->span);
                                }
                            }
                        }
                        return requirement_site({"E0413",
                                                 "'" + r.name + "' does not match the signature " + path +
                                                     " requires (after Self = " + display_type(target) + ')',
                                                 f->span, source.locate(f->span)},
                                                r.span, "requirement declared here");
                    }
                    if (exposed && !f->public_symbol)
                    {
                        return FailNonThrowing(source, "E0417",
                                               "'" + r.name + "' implements public interface " + path +
                                                   " for a public type, so it must be 'pub'",
                                               f->span);
                    }
                    program.conformance_methods[{&interface, entry.m_Key, entry.m_Arguments, r.name}] = {f, &module};
                    if (r.async_function)
                    {
                        RecordAssociatedOperation(program, unit, operationSource, *f, r.name, entry.m_Bindings.m_Types);
                    }
                }
                program.associated_types[{&interface, entry.m_Key}] = entry.m_Bindings.m_Types;
                if (!interface.generics.empty())
                {
                    const std::string with_args = entry.m_Key + '|' + entry.m_Arguments;
                    program.associated_types[{&interface, with_args}] = entry.m_Bindings.m_Types;
                }
                return SemaBailKind::kNone;
            });
    }
    for (const auto& [key, f] : qualified)
    {
        if (!qualified_used.contains(f) && !failed_targets.contains(std::get<0>(key)))
        {
            m_Recovery.Enter(source, *f,
                             [&]() -> SemaBailKind
                             {
                                 return FailNonThrowing(source, "E0413",
                                                        "'" + qualified_member_name(*f) +
                                                            "' is not a requirement of a conformance of " +
                                                            std::get<0>(key) +
                                                            " (qualifier names no listed conformance)",
                                                        f->span);
                             });
        }
    }
}

} // namespace crux
