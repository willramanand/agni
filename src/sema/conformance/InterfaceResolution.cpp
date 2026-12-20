#include "sema/conformance/InterfaceResolution.hpp"

#include <cstddef>
#include <functional>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/ImportedSymbols.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/passes/Deprecation.hpp"
#include "sema/types/Resolve.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

// R5.7b (D840): a conformance's `impl unsafe I` must match I's safety.
// Implementing an `unsafe interface` is the unsafe act (its callers trust the
// contract), so a plain `impl I` is E0422; `unsafe` on a safe interface is
// E0102 (D703; Share / Transfer are E0901 before this, at the written name).
// Both report and continue: the conformance still registers, so its uses stay
// quiet (one diagnostic per mistake).
void CheckConformanceSafety(Source& source, bool unsafeMarker, const Interface& interface, Span span)
{
    if (interface.m_UnsafeInterface == unsafeMarker)
    {
        return;
    }
    std::string message;
    if (interface.m_UnsafeInterface)
    {
        message = "interface ";
        message += interface.m_Name;
        message += " is an unsafe interface; write `impl unsafe ";
        message += interface.m_Name;
        message += "` and keep its documented contract";
    }
    else
    {
        message = "'unsafe' marks only a conformance to an unsafe interface or ";
        message += "Share / Transfer; interface ";
        message += interface.m_Name;
        message += " is safe";
    }
    RecordFailure(source,
                  Diagnostic{interface.m_UnsafeInterface ? "E0422" : "E0102", message, span, source.Locate(span)});
}
auto ResolveInterface(Program& program, Unit& unit, const Type& written, Span span,
                      const std::function<std::expected<Type, SemaBailKind>()>& selfType) -> ResolvedInterface
{
    const auto k_BailOut = [](SemaBailKind bail)
    {
        ResolvedInterface out;
        out.m_Bail = bail;
        return out;
    };
    auto& module = unit.m_Module;
    auto& source = *unit.m_Source;
    const std::string k_Path = written.m_Name;
    if (written.m_Form != Type::Form::Named)
    {
        return k_BailOut(FailNonThrowing(source, "E0102", "an impl names an interface", span));
    }
    Module* home = &module;
    std::string name = k_Path;
    if (const auto k_Dot = k_Path.rfind('.'); k_Dot != std::string::npos)
    {
        std::tie(home, name) = ExactMember(program, unit, k_Path.substr(0, k_Dot), k_Path.substr(k_Dot + 1));
        if (!home)
        {
            return k_BailOut(FailNonThrowing(source, "E0102", "unknown interface '" + k_Path + "'", span));
        }
    }
    else if (Module* imported = FindImportedInterface(program, unit, name))
    {
        home = imported;
    }
    Interface* interface = nullptr;
    for (auto& candidate : home->m_Interfaces)
    {
        if (candidate.m_Name == name)
        {
            interface = &candidate;
        }
    }
    if (!interface && k_Path == "Plain")
    {
        // D575: Plain holds exactly when inferred (spec section 15 rule 7).
        return k_BailOut(FailNonThrowing(source, "E0832",
                                         "'Plain' is inferred from the type's layout and cannot be "
                                         "implemented",
                                         span));
    }
    if (!interface)
    {
        return k_BailOut(FailNonThrowing(source, "E0102", "unknown interface '" + k_Path + "'", span));
    }
    if (interface->m_Poisoned)
    {
        return k_BailOut(SemaBailKind::Poisoned);
    }
    if (const auto k_Info = FindDeprecation(interface->m_Annotations))
    {
        EmitDeprecationWarning(program, unit, source, span, interface->m_Name, *k_Info, interface);
    }
    if (program.IsLangItem(LangItem::Record, interface))
    {
        return k_BailOut(FailNonThrowing(source, "E0102",
                                         "'meta::Record' is inferred for struct and c struct types and "
                                         "cannot be "
                                         "implemented manually",
                                         span));
    }
    if (program.IsLangItem(LangItem::Enum, interface))
    {
        return k_BailOut(FailNonThrowing(source, "E0102",
                                         "'meta::Enum' is inferred for enum types and cannot be implemented "
                                         "manually",
                                         span));
    }
    // D571: `impl I<A, B> for T` binds each interface parameter to a resolved
    // type.
    std::map<std::string, Type> arguments;
    const std::string k_Instance = home->m_Name + '.' + interface->m_Name;
    // Resolved types compare structurally, so `I<i32?>` and `I<u8?>` stay apart.
    std::vector<Type> instanceArguments;
    bool localArgument = false;
    const size_t k_Given = written.m_Args ? written.m_Args->size() : 0;
    // R4c c7: trailing parameters with a default (`Rhs = Self`) may be left out.
    size_t required = interface->m_Generics.size();
    while (required > 0 && interface->m_Generics[required - 1].m_DefaultType)
    {
        --required;
    }
    if (k_Given < required || k_Given > interface->m_Generics.size())
    {
        return k_BailOut(FailNonThrowing(source, "E0102",
                                         "interface " + k_Path + " takes " +
                                             std::to_string(interface->m_Generics.size()) + " type argument(s), " +
                                             std::to_string(k_Given) + " given",
                                         span));
    }
    for (size_t i = 0; i < k_Given; ++i)
    {
        const auto& argument = (*written.m_Args)[i];
        if (argument.m_Value)
        {
            return k_BailOut(FailNonThrowing(source, "E0102", "interface type arguments are types", span));
        }
        auto resolved = ResolveType(program, unit, argument.m_Type, span);
        if (HasThreadBail())
        {
            return k_BailOut(CurrentThreadBail());
        }
        instanceArguments.push_back(resolved);
        if (const auto k_S = program.m_Structures->find(resolved.m_Name); k_S != program.m_Structures->end())
        {
            localArgument = localArgument || k_S->second->m_ModuleName == module.m_Name;
        }
        if (const auto k_E = program.m_Enumerations->find(resolved.m_Name); k_E != program.m_Enumerations->end())
        {
            localArgument = localArgument || k_E->second->m_ModuleName == module.m_Name;
        }
        arguments.emplace(interface->m_Generics[i].m_Name, std::move(resolved));
    }
    for (size_t i = k_Given; i < interface->m_Generics.size(); ++i)
    {
        const auto& fallback = *interface->m_Generics[i].m_DefaultType;
        Type resolved;
        if (fallback.m_Form == Type::Form::Named && fallback.m_Name == "Self" && !fallback.m_Args)
        {
            if (!selfType)
            {
                return k_BailOut(FailNonThrowing(
                    source, "E0102", "interface " + k_Path + " needs its type argument(s) written here", span));
            }
            auto selfRes = selfType();
            if (!selfRes)
            {
                return k_BailOut(selfRes.error());
            }
            resolved = std::move(*selfRes);
        }
        else
        {
            // A concrete default resolves where the interface is declared.
            Unit* declaring = &unit;
            for (const auto& u : program.m_Units)
            {
                if (&u->m_Module == home)
                {
                    declaring = u.get();
                }
            }
            resolved = ResolveType(program, *declaring, fallback, span);
            if (HasThreadBail())
            {
                return k_BailOut(CurrentThreadBail());
            }
        }
        instanceArguments.push_back(resolved);
        arguments.emplace(interface->m_Generics[i].m_Name, std::move(resolved));
    }
    if (home != &module && !interface->m_PublicSymbol)
    {
        return k_BailOut(
            FailNonThrowing(source, "E0111", "interface '" + k_Path + "' is private to module " + home->m_Name, span));
    }
    Unit* owner = nullptr;
    for (const auto& u : program.m_Units)
    {
        if (&u->m_Module == home)
        {
            owner = u.get();
        }
    }
    return {
        interface,         home, owner, k_Instance, std::move(arguments), std::move(instanceArguments), localArgument,
        SemaBailKind::None};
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
        text += DisplayType(a) + ',';
    }
    auto [found, fresh] = program.m_ConformanceHomes.emplace(
        std::tuple<const Interface*, std::string, std::string>{interface, key, text}, &module);
    if (!fresh && found->second != &module)
    {
        return FailNonThrowing(source, "E0418",
                               "interface " + path + " is already declared for " + DisplayType(target) + " in module " +
                                   found->second->m_Name,
                               span);
    }
    return SemaBailKind::None;
}

} // namespace Agni
