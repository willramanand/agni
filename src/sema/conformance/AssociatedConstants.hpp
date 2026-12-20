#pragma once

#include <map>
#include <string>

#include "sema/passes/DeclarationRecovery.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Constant;
struct Interface;
struct Program;
struct Unit;

// Claims live through the signature pass. A single module constant cannot
// implement two interfaces that both declare the same associated name.
class AssociatedConstants
{
public:
    void Check(Program& program, Unit& unit, Unit* interfaceUnit, Interface& interface, const std::string& written,
               const std::string& key, const std::string& what, Span span);
    [[nodiscard]]
    auto CheckNonThrowing(Program& program, Unit& unit, Unit* interfaceUnit, Interface& interface,
                          const std::string& written, const std::string& key, const std::string& what,
                          Span span) -> SemaBailKind;
    void CheckUnclaimed(DeclarationRecovery& recovery, Unit& unit) const;

private:
    std::map<const Constant*, const Interface*> m_Claims;
};

} // namespace Agni
