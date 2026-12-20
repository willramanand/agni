#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "model/Type.hpp"
#include "sema/conformance/AssociatedConstants.hpp"

namespace Agni
{

struct Program;
struct Source;
struct Unit;
struct DefaultConformanceUse;
class AssociatedChecks;
class DeclarationRecovery;
class RequirementMatcher;
// Registration shares the declaration recovery state, borrows the resolved
// requirement parts, and records deferred work for traits and body checks.
class ConformanceRegistration
{
public:
    ConformanceRegistration(Program& program, DeclarationRecovery& recovery, const RequirementMatcher& requirements,
                            AssociatedChecks& associatedChecks, std::vector<DefaultConformanceUse>& defaults) noexcept
        : m_Program(program), m_Recovery(recovery), m_Requirements(requirements), m_AssociatedChecks(associatedChecks),
          m_Defaults(defaults)
    {
    }
    void Register(Unit& unit, Source* operationSource);

private:
    void CheckStatements(Unit& unit, Source* operationSource);
    void CheckListed(Unit& unit, Source* operationSource);
    Program& m_Program;
    DeclarationRecovery& m_Recovery;
    const RequirementMatcher& m_Requirements;
    AssociatedChecks& m_AssociatedChecks;
    std::vector<DefaultConformanceUse>& m_Defaults;
    AssociatedConstants m_Constants;
    // One entry per interface and target within a unit. Both syntaxes share
    // this index so duplicate argument lists are diagnosed consistently.
    std::map<std::pair<std::string, std::string>, std::vector<std::vector<Type>>> m_Declared;
};

} // namespace Agni
