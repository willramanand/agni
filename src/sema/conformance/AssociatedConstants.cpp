#include "sema/conformance/AssociatedConstants.hpp"

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/diagnostic.h"
#include "diagnostics/stop.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/conformance/Requirements.hpp"
#include "sema/conformance/Rules.hpp"
#include "sema/passes/declaration_recovery.h"
#include "sema/types/resolve.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux
{

namespace
{
// R4-11 (D1011): an interface const's type, resolved once in the interface's
// unit (no type parameter of the user in scope); `Self` there is E0901.
auto AssociatedConstType(Program& program, Unit& owner, const Interface& interface, AssociatedConst& r) -> const Type*
{
    if (!r.resolved)
    {
        const auto* scope = program.type_parameters;
        program.type_parameters = nullptr;
        struct Restore
        {
            Program& m_Program;
            const std::vector<GenericParam>* m_Scope;
            ~Restore()
            {
                m_Program.type_parameters = m_Scope;
            }
        } restore{program, scope};
        if (MentionsRequirementSelf(interface, r.type))
        {
            FailNonThrowing(*owner.source, "E0901",
                            "an interface constant typed by `Self` is not supported; "
                            "give `" +
                                r.name + "` a concrete scalar type",
                            r.span);
            return nullptr;
        }
        r.resolved = ResolveType(program, owner, r.type, r.span);
    }
    return &*r.resolved;
}
} // namespace
auto AssociatedConstants::CheckNonThrowing(Program& program, Unit& unit, Unit* interfaceUnit, Interface& interface,
                                           const std::string& written, const std::string& key, const std::string& what,
                                           Span span) -> SemaBailKind
{
    if (interface.constants.empty())
    {
        return SemaBailKind::kNone;
    }
    auto& source = *unit.source;
    std::map<std::string, const Constant*> found;
    for (auto& r : interface.constants)
    {
        const Constant* given = nullptr;
        for (const auto& c : unit.module.constants)
        {
            if (c.name == written + '.' + r.name)
            {
                given = &c;
            }
        }
        if (!given)
        {
            std::string message = what + " is missing associated constant '" + r.name;
            message.append("'; add `const ").append(written).append(".").append(r.name);
            message.append(": ").append(display_type(r.type)).append(" = ..;`");
            return RecordStop(source, MissingRequirementDiagnostic(source, interface, written,
                                                                   MissingRequirement::Kind::AssocConst, r.name,
                                                                   std::move(message), span));
        }
        // D1016: one `const X.N` cannot serve two interfaces that both declare N.
        if (const auto [at, fresh] = m_Claims.emplace(given, &interface); !fresh && at->second != &interface)
        {
            std::string message = "associated constant '" + r.name + "' is declared by both ";
            message.append(at->second->name).append(" and ").append(interface.name);
            message.append(", which ").append(written).append(" implements; one `const ");
            message.append(written).append(".").append(r.name);
            message.append("` cannot serve both (rename one of them)");
            return FailNonThrowing(source, "E0416", message, given->span);
        }
        if (given->poisoned)
        {
            continue;
        }
        const Type* want = AssociatedConstType(program, interfaceUnit ? *interfaceUnit : unit, interface, r);
        if (!want)
        {
            return SemaBailKind::kStop;
        }
        if (given->type != *want)
        {
            return FailNonThrowing(source, "E0413",
                                   "associated constant '" + given->name + "' has type " +
                                       display_type(given->type) + ", but " + what + " requires " +
                                       display_type(*want),
                                   given->span);
        }
        found.emplace(r.name, given);
    }
    if (&unit == program.units[0].get() && !program.associated_consts.contains({&interface, key}))
    {
        program.root_associated_consts.emplace(&interface, key);
    }
    program.associated_consts[{&interface, key}] = std::move(found);
    return SemaBailKind::kNone;
}
void AssociatedConstants::Check(Program& program, Unit& unit, Unit* interfaceUnit, Interface& interface,
                                const std::string& written, const std::string& key, const std::string& what, Span span)
{
    if (CheckNonThrowing(program, unit, interfaceUnit, interface, written, key, what, span) != SemaBailKind::kNone)
    {
        ClearThreadBail();
#if defined(__cpp_exceptions)
        // Wave R6g: remove once tests/sema/RegistrationTests.cpp checks SemaBailKind
        throw Stop{};
#endif
    }
}
// R4-11: a `const X.NAME` no conformance of the module claimed names no
// requirement.
void AssociatedConstants::CheckUnclaimed(DeclarationRecovery& recovery, Unit& unit) const
{
    for (auto& c : unit.module.constants)
    {
        const auto dot = c.name.find('.');
        if (dot == std::string::npos || m_Claims.contains(&c))
        {
            continue;
        }
        recovery.Check(*unit.source, c,
                       [&]() -> SemaBailKind
                       {
                           return FailNonThrowing(*unit.source, "E0413",
                                                  "'" + c.name.substr(dot + 1) +
                                                      "' is not an associated constant of an interface "
                                                      "this module's conformances of '" +
                                                      c.name.substr(0, dot) + "' declare",
                                                  c.span);
                       });
    }
}

} // namespace crux
