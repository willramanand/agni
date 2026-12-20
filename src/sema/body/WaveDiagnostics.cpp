#include "sema/body/WaveDiagnostics.hpp"

#include <cstddef>
#include <iterator>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerOutcome.hpp"

namespace Agni
{

namespace
{
void AssignRange(std::vector<Diagnostic>& source, size_t& cursor, size_t count, std::vector<Diagnostic>& slot)
{
    if (count == 0 || cursor > source.size() || count > source.size() - cursor)
    {
        return;
    }
    const auto k_Begin = source.begin() + static_cast<std::ptrdiff_t>(cursor);
    slot.assign(std::make_move_iterator(k_Begin),
                std::make_move_iterator(k_Begin + static_cast<std::ptrdiff_t>(count)));
    cursor += count;
}
} // namespace

WaveDiagnostics::WaveDiagnostics(Program& program) : m_Program(program), m_Marks(program.m_Units.size())
{
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        const auto& unit = program.m_Units[i];
        if (unit && unit->m_Source)
        {
            const auto k_Diagnostics = unit->m_Source->m_Diagnostics.size();
            const auto k_Warnings = unit->m_Source->m_Warnings.size();
            m_Marks[i] = {k_Diagnostics, k_Warnings, k_Diagnostics, k_Warnings};
        }
    }
}

void WaveDiagnostics::AssignSlot(size_t unit, const WorkerOutcome& outcome, std::vector<Diagnostic>& diagnostics,
                                 std::vector<Diagnostic>& warnings)
{
    if (auto* source = m_Program.m_Units[unit]->m_Source)
    {
        auto& mark = m_Marks[unit];
        AssignRange(source->m_Diagnostics, mark.m_NextDiagnostic, outcome.m_DiagCount, diagnostics);
        AssignRange(source->m_Warnings, mark.m_NextWarning, outcome.m_WarnCount, warnings);
    }
}

void WaveDiagnostics::RestoreSources()
{
    for (size_t i = 0; i < m_Program.m_Units.size(); ++i)
    {
        const auto& unit = m_Program.m_Units[i];
        if (unit && unit->m_Source)
        {
            auto& source = *unit->m_Source;
            const auto& mark = m_Marks[i];
            if (source.m_Diagnostics.size() > mark.m_DiagnosticStart)
            {
                source.m_Diagnostics.resize(mark.m_DiagnosticStart);
            }
            if (source.m_Warnings.size() > mark.m_WarningStart)
            {
                source.m_Warnings.resize(mark.m_WarningStart);
            }
        }
    }
}

} // namespace Agni
