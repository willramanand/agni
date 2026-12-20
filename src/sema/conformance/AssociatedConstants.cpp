#include "sema/conformance/AssociatedConstants.hpp"

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/conformance/Requirements.hpp"
#include "sema/conformance/Rules.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/types/Resolve.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
// R4-11 (D1011): an interface const's type, resolved once in the interface's
// unit (no type parameter of the user in scope); `Self` there is E0901.
auto AssociatedConstType(Program& program, Unit& owner, const Interface& interface, AssociatedConst& r) -> const Type*
{
    if (!r.m_Resolved)
    {
        const auto* scope = program.m_TypeParameters;
        program.m_TypeParameters = nullptr;
        struct Restore
        {
            Program& m_Program;
            const std::vector<GenericParam>* m_Scope;
            ~Restore()
            {
                m_Program.m_TypeParameters = m_Scope;
            }
        } restore{program, scope};
        if (MentionsRequirementSelf(interface, r.m_Type))
        {
            FailNonThrowing(*owner.m_Source, "E0901",
                            "an interface constant typed by `Self` is not supported; "
                            "give `" +
                                r.m_Name + "` a concrete scalar type",
                            r.m_Span);
            return nullptr;
        }
        auto resolved = ResolveType(program, owner, r.m_Type, r.m_Span);
        if (HasThreadBail())
        {
            return nullptr;
        }
        r.m_Resolved = std::move(resolved);
    }
    return &*r.m_Resolved;
}
} // namespace
auto AssociatedConstants::CheckNonThrowing(Program& program, Unit& unit, Unit* interfaceUnit, Interface& interface,
                                           const std::string& written, const std::string& key, const std::string& what,
                                           Span span) -> SemaBailKind
{
    if (interface.m_Constants.empty())
    {
        return SemaBailKind::None;
    }
    auto& source = *unit.m_Source;
    std::map<std::string, const Constant*> found;
    for (auto& r : interface.m_Constants)
    {
        const Constant* given = nullptr;
        for (const auto& c : unit.m_Module.m_Constants)
        {
            if (c.m_Name == written + '.' + r.m_Name)
            {
                given = &c;
            }
        }
        if (!given)
        {
            std::string message = what + " is missing associated constant '" + r.m_Name;
            message.append("'; add `const ").append(written).append(".").append(r.m_Name);
            message.append(": ").append(DisplayType(r.m_Type)).append(" = ..;`");
            return RecordStop(source, MissingRequirementDiagnostic(source, interface, written,
                                                                   MissingRequirement::Kind::AssocConst, r.m_Name,
                                                                   std::move(message), span));
        }
        // D1016: one `const X.N` cannot serve two interfaces that both declare N.
        if (const auto [at, fresh] = m_Claims.emplace(given, &interface); !fresh && at->second != &interface)
        {
            std::string message = "associated constant '" + r.m_Name + "' is declared by both ";
            message.append(at->second->m_Name).append(" and ").append(interface.m_Name);
            message.append(", which ").append(written).append(" implements; one `const ");
            message.append(written).append(".").append(r.m_Name);
            message.append("` cannot serve both (rename one of them)");
            return FailNonThrowing(source, "E0416", message, given->m_Span);
        }
        if (given->m_Poisoned)
        {
            continue;
        }
        const Type* want = AssociatedConstType(program, interfaceUnit ? *interfaceUnit : unit, interface, r);
        if (!want)
        {
            return SemaBailKind::Stop;
        }
        if (given->m_Type != *want)
        {
            return FailNonThrowing(source, "E0413",
                                   "associated constant '" + given->m_Name + "' has type " +
                                       DisplayType(given->m_Type) + ", but " + what + " requires " +
                                       DisplayType(*want),
                                   given->m_Span);
        }
        found.emplace(r.m_Name, given);
    }
    if (&unit == program.m_Units[0].get() && !program.m_AssociatedConsts.contains({&interface, key}))
    {
        program.m_RootAssociatedConsts.emplace(&interface, key);
    }
    program.m_AssociatedConsts[{&interface, key}] = std::move(found);
    return SemaBailKind::None;
}
void AssociatedConstants::Check(Program& program, Unit& unit, Unit* interfaceUnit, Interface& interface,
                                const std::string& written, const std::string& key, const std::string& what, Span span)
{
    (void)CheckNonThrowing(program, unit, interfaceUnit, interface, written, key, what, span);
}
// R4-11: a `const X.NAME` no conformance of the module claimed names no
// requirement.
void AssociatedConstants::CheckUnclaimed(DeclarationRecovery& recovery, Unit& unit) const
{
    for (auto& c : unit.m_Module.m_Constants)
    {
        const auto dot = c.m_Name.find('.');
        if (dot == std::string::npos || m_Claims.contains(&c))
        {
            continue;
        }
        recovery.Check(*unit.m_Source, c,
                       [&]() -> SemaBailKind
                       {
                           return FailNonThrowing(*unit.m_Source, "E0413",
                                                  "'" + c.m_Name.substr(dot + 1) +
                                                      "' is not an associated constant of an interface "
                                                      "this module's conformances of '" +
                                                      c.m_Name.substr(0, dot) + "' declare",
                                                  c.m_Span);
                       });
    }
}

} // namespace Agni
