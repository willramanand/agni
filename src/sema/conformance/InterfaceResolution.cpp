#include "sema/conformance/InterfaceResolution.hpp"

#include <cstddef>
#include <functional>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "diagnostics/diagnostic.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "language/lang_items.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/imported_symbols.h"
#include "sema/member_lookup.h"
#include "sema/passes/deprecation.h"
#include "sema/types/resolve.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux
{

// R5.7b (D840): a conformance's `impl unsafe I` must match I's safety.
// Implementing an `unsafe interface` is the unsafe act (its callers trust the
// contract), so a plain `impl I` is E0422; `unsafe` on a safe interface is
// E0102 (D703; Share / Transfer are E0901 before this, at the written name).
// Both report and continue: the conformance still registers, so its uses stay
// quiet (one diagnostic per mistake).
void CheckConformanceSafety(Source& source, bool unsafeMarker, const Interface& interface, Span span)
{
    if (interface.unsafe_interface == unsafeMarker)
    {
        return;
    }
    std::string message;
    if (interface.unsafe_interface)
    {
        message = "interface ";
        message += interface.name;
        message += " is an unsafe interface; write `impl unsafe ";
        message += interface.name;
        message += "` and keep its documented contract";
    }
    else
    {
        message = "'unsafe' marks only a conformance to an unsafe interface or ";
        message += "Share / Transfer; interface ";
        message += interface.name;
        message += " is safe";
    }
    RecordFailure(source,
                  Diagnostic{interface.unsafe_interface ? "E0422" : "E0102", message, span, source.locate(span)});
}
auto ResolveInterface(Program& program, Unit& unit, const Type& written, Span span,
                      const std::function<std::expected<Type, SemaBailKind>()>& selfType) -> ResolvedInterface
{
    auto bail_out = [](SemaBailKind bail)
    {
        ResolvedInterface out;
        out.m_Bail = bail;
        return out;
    };
    auto& module = unit.module;
    auto& source = *unit.source;
    const std::string path = written.name;
    if (written.form != Type::Named)
    {
        return bail_out(FailNonThrowing(source, "E0102", "an impl names an interface", span));
    }
    Module* home = &module;
    std::string name = path;
    if (auto dot = path.rfind('.'); dot != std::string::npos)
    {
        std::tie(home, name) = ExactMember(program, unit, path.substr(0, dot), path.substr(dot + 1));
        if (!home)
        {
            return bail_out(FailNonThrowing(source, "E0102", "unknown interface '" + path + "'", span));
        }
    }
    else if (Module* imported = FindImportedInterface(program, unit, name))
    {
        home = imported;
    }
    Interface* interface = nullptr;
    for (auto& candidate : home->interfaces)
    {
        if (candidate.name == name)
        {
            interface = &candidate;
        }
    }
    if (!interface && path == "Plain")
    {
        // D575: Plain holds exactly when inferred (spec section 15 rule 7).
        return bail_out(FailNonThrowing(source, "E0832",
                                        "'Plain' is inferred from the type's layout and cannot be "
                                        "implemented",
                                        span));
    }
    if (!interface)
    {
        return bail_out(FailNonThrowing(source, "E0102", "unknown interface '" + path + "'", span));
    }
    if (interface->poisoned)
    {
        return bail_out(SemaBailKind::kPoisoned);
    }
    if (const auto info = FindDeprecation(interface->annotations))
    {
        EmitDeprecationWarning(program, unit, source, span, interface->name, *info, interface);
    }
    if (program.is_lang_item(LangItem::Record, interface))
    {
        return bail_out(FailNonThrowing(source, "E0102",
                                        "'meta::Record' is inferred for struct and c struct types and "
                                        "cannot be "
                                        "implemented manually",
                                        span));
    }
    if (program.is_lang_item(LangItem::Enum, interface))
    {
        return bail_out(FailNonThrowing(source, "E0102",
                                        "'meta::Enum' is inferred for enum types and cannot be implemented "
                                        "manually",
                                        span));
    }
    // D571: `impl I<A, B> for T` binds each interface parameter to a resolved
    // type.
    std::map<std::string, Type> arguments;
    const std::string instance = home->name + '.' + interface->name;
    // Resolved types compare structurally, so `I<i32?>` and `I<u8?>` stay apart.
    std::vector<Type> instanceArguments;
    bool localArgument = false;
    const size_t given = written.args ? written.args->size() : 0;
    // R4c c7: trailing parameters with a default (`Rhs = Self`) may be left out.
    size_t required = interface->generics.size();
    while (required > 0 && interface->generics[required - 1].default_type)
    {
        --required;
    }
    if (given < required || given > interface->generics.size())
    {
        return bail_out(FailNonThrowing(source, "E0102",
                                        "interface " + path + " takes " +
                                            std::to_string(interface->generics.size()) + " type argument(s), " +
                                            std::to_string(given) + " given",
                                        span));
    }
    for (size_t i = 0; i < given; ++i)
    {
        const auto& argument = (*written.args)[i];
        if (argument.value)
        {
            return bail_out(FailNonThrowing(source, "E0102", "interface type arguments are types", span));
        }
        auto resolved = ResolveType(program, unit, argument.type, span);
        if (HasThreadBail())
        {
            return bail_out(CurrentThreadBail());
        }
        instanceArguments.push_back(resolved);
        if (auto s = program.structures->find(resolved.name); s != program.structures->end())
        {
            localArgument = localArgument || s->second->module_name == module.name;
        }
        if (auto e = program.enumerations->find(resolved.name); e != program.enumerations->end())
        {
            localArgument = localArgument || e->second->module_name == module.name;
        }
        arguments.emplace(interface->generics[i].name, std::move(resolved));
    }
    for (size_t i = given; i < interface->generics.size(); ++i)
    {
        const auto& fallback = *interface->generics[i].default_type;
        Type resolved;
        if (fallback.form == Type::Named && fallback.name == "Self" && !fallback.args)
        {
            if (!selfType)
            {
                return bail_out(FailNonThrowing(source, "E0102",
                                                "interface " + path + " needs its type argument(s) written here",
                                                span));
            }
            auto self_res = selfType();
            if (!self_res)
            {
                return bail_out(self_res.error());
            }
            resolved = std::move(*self_res);
        }
        else
        {
            // A concrete default resolves where the interface is declared.
            Unit* declaring = &unit;
            for (auto& u : program.units)
            {
                if (&u->module == home)
                {
                    declaring = u.get();
                }
            }
            resolved = ResolveType(program, *declaring, fallback, span);
            if (HasThreadBail())
            {
                return bail_out(CurrentThreadBail());
            }
        }
        instanceArguments.push_back(resolved);
        arguments.emplace(interface->generics[i].name, std::move(resolved));
    }
    if (home != &module && !interface->public_symbol)
    {
        return bail_out(FailNonThrowing(source, "E0111",
                                        "interface '" + path + "' is private to module " + home->name, span));
    }
    Unit* owner = nullptr;
    for (auto& u : program.units)
    {
        if (&u->module == home)
        {
            owner = u.get();
        }
    }
    return {interface, home, owner, instance, std::move(arguments), std::move(instanceArguments), localArgument,
            SemaBailKind::kNone};
}
// E0418 across modules: at most one (I, args, T) conformance in the whole
// program.
auto ClaimConformance(Program& program, Source& source, const Interface* interface, const std::string& key,
                      const std::vector<Type>& arguments, const Module& module, Span span, const std::string& path,
                      const Type& target) -> SemaBailKind
{
    std::string text;
    for (const auto& a : arguments)
    {
        text += display_type(a) + ',';
    }
    auto [found, fresh] = program.conformance_homes.emplace(
        std::tuple<const Interface*, std::string, std::string>{interface, key, text}, &module);
    if (!fresh && found->second != &module)
    {
        return FailNonThrowing(source, "E0418",
                               "interface " + path + " is already declared for " + display_type(target) +
                                   " in module " + found->second->name,
                               span);
    }
    return SemaBailKind::kNone;
}

} // namespace crux
