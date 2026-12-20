#pragma once

#include <string>
#include <utility>
#include <vector>

#include "model/Type.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct GenericParam;
struct Interface;
struct Program;
struct Unit;
// R4-2 (D1013): a conformance's `type X.Name = Y;` whose interface bounds Name;
// checked once every conformance is known (check_associated_bounds), since Y's
// may come later.
struct PendingAssociatedBound
{
    Unit* m_Unit;
    Unit* m_Owner; // the interface's unit
    const Interface* m_Interface;
    std::string m_Name;
    Type m_Type;
    Span m_Span;
};

// Bounds wait for all conformance registrations. Concrete marker checks
// wait for final traits and borrow the resolved bounds until then.
class AssociatedChecks
{
public:
    void Enqueue(PendingAssociatedBound obligation)
    {
        m_Bounds.push_back(std::move(obligation));
    }
    [[nodiscard]]
    auto CheckBounds(Program& program) -> SemaBailKind;
    void CheckMarkers(const Program& program);

private:
    std::vector<PendingAssociatedBound> m_Bounds;
    std::vector<std::pair<PendingAssociatedBound, const GenericParam*>> m_Markers;
};

} // namespace Agni
