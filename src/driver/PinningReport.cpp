#include "driver/PinningReport.hpp"

#include <cstddef>
#include <unordered_set>
#include <vector>

#include "borrow/Pinning.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
auto ReportPinning(const Program& program, Source& source, PinningFailure failure) -> bool
{
    struct SourceStart
    {
        Source* m_UnitSource = nullptr;
        std::size_t m_Start = 0;
    };
    std::vector<SourceStart> starts;
    starts.reserve(program.m_Units.size());
    std::unordered_set<const Source*> seen;
    seen.reserve(program.m_Units.size());
    for (const auto& unit : program.m_Units)
    {
        if (!unit || !unit->m_Source || !seen.insert(unit->m_Source).second)
        {
            continue;
        }
        starts.push_back({unit->m_Source, unit->m_Source->m_Diagnostics.size()});
    }
    const std::size_t k_Emitted = Pinning::CheckPinning(program, source);
    bool anyNew = k_Emitted > 0;
    for (const auto& entry : starts)
    {
        if (!entry.m_UnitSource || entry.m_UnitSource == &source)
        {
            continue;
        }
        auto& diags = entry.m_UnitSource->m_Diagnostics;
        if (diags.size() > entry.m_Start)
        {
            anyNew = true;
            source.m_Diagnostics.insert(source.m_Diagnostics.end(),
                                        diags.begin() + static_cast<std::ptrdiff_t>(entry.m_Start), diags.end());
        }
    }
    return !anyNew || failure != PinningFailure::Stop;
}

} // namespace Agni
