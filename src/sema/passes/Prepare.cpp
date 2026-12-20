#include "sema/passes/Prepare.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "base/StringHash.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/passes/Units.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

void PrepareCheck(Program& program, const PhaseUnits& units)
{
    size_t sourceBytes = 0;
    for (const auto& unit : program.m_Units)
    {
        sourceBytes += unit->m_Source->m_Text.size();
    }
    constexpr size_t k_PerByte = Program::k_TypeNameBytesPerSourceByte;
    const size_t k_Budget = sourceBytes > SIZE_MAX / k_PerByte ? SIZE_MAX : sourceBytes * k_PerByte;
    program.m_ReclaimFailed = false;
    program.m_RootRechecking = units.RootOnly();
    if (units.RootOnly())
    {
        // D243: the budgets follow the new program's size; the spend restarts from
        // the last full check's (the other units' names plus the old root's,
        // forget_root_checking gave back the root's result positions). The
        // interning table is reset, as a full check does: the composites built on
        // the old root's nominal types are keyed by names the new root replaces, so
        // a table kept across rechecks grows with every edit. Equality falls back
        // to the type text, so a Type built before the reset still compares equal
        // to one built after.
        ResetTypeInterning();
        program.m_TypeNameBudget = std::max(Program::k_MinimumTypeNameBudget, k_Budget);
        program.m_AliasResultBudget = std::max(Program::k_MinimumAliasResultBudget, sourceBytes);
        program.m_TypeNameBytesPrior = program.m_TypeNameBytesFull;
        program.m_TypeNameBytesStart = InternedTypeNameBytes();
        return;
    }
    // Allocate semantic lookup state after loading. Moving a Program remains
    // allocation-free.
    if (!units.HasHydrated() || !program.m_Structures || !program.m_Enumerations)
    {
        program.m_Structures = std::make_unique<StringUnorderedMap<Structure*>>();
        program.m_Enumerations = std::make_unique<StringUnorderedMap<Enumeration*>>();
    }
    program.m_TypeNameBudget = std::max(program.m_TypeNameBudget, k_Budget);
    // One compilation's types per thread: a long-lived thread (fuzzer, editor
    // service) must not keep every earlier compilation's interned types.
    ResetTypeInterning();
    program.m_TypeNameBytesStart = InternedTypeNameBytes();
    program.m_TypeNameBytesPrior = units.HasHydrated() ? program.m_TypeNameBytesFull : 0;
    program.m_AliasResultBudget = std::max(program.m_AliasResultBudget, sourceBytes);
}

} // namespace Agni
