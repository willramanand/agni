#include "sema/body/TaskPlan.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <vector>

#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni
{

// Assigns non-overlapping local symbol intervals `[base_symbol, base_symbol +
// stride)` in fixed
// `(unit_index, is_synthesized, decl_index)` order for all eligible functions
// in `unit_order`.
auto PlanBodyTasks(const Program& program, const std::vector<size_t>& unitOrder, int32_t initialBaseSymbol,
                   int32_t symbolStride, bool includeSynthesized)
    -> std::expected<std::vector<BodyTaskKey>, std::string>
{
    if (initialBaseSymbol < 0 || symbolStride <= 0)
    {
        return std::unexpected("plan_body_tasks: initial_base_symbol must be >= 0 and symbol_stride > "
                               "0");
    }
    // A stopped serial prefix can leave the batch empty. Workers may only read
    // checker state for units whose prefix actually completed.
    if (unitOrder.empty())
    {
        return std::vector<BodyTaskKey>{};
    }
    std::vector<size_t> orderedUnits = unitOrder;
    std::sort(orderedUnits.begin(), orderedUnits.end());
    orderedUnits.erase(std::unique(orderedUnits.begin(), orderedUnits.end()), orderedUnits.end());

    struct Pending
    {
        size_t m_Ui;
        uint32_t m_Di;
        bool m_Synth;
    };
    std::vector<Pending> pending;
    for (const size_t k_Ui : orderedUnits)
    {
        if (k_Ui >= program.m_Units.size() || !program.m_Units[k_Ui])
        {
            continue;
        }
        const auto& u = *program.m_Units[k_Ui];
        if (u.m_SnapshotHydrated)
        {
            continue;
        }
        for (uint32_t fi = 0; fi < u.m_Module.m_Functions.size(); ++fi)
        {
            const auto& f = u.m_Module.m_Functions[fi];
            if (!f.m_Poisoned && !f.m_Placeholder && !f.m_SummarySkipped)
            {
                pending.push_back({k_Ui, fi, false});
            }
        }
        if (includeSynthesized)
        {
            for (uint32_t si = 0; si < u.m_Module.m_SynthesizedMethods.size(); ++si)
            {
                const auto& sm = u.m_Module.m_SynthesizedMethods[si];
                if (sm && !sm->m_Poisoned && !sm->m_Placeholder && !sm->m_SummarySkipped)
                {
                    pending.push_back({k_Ui, si, true});
                }
            }
        }
    }
    if (pending.empty())
    {
        return std::vector<BodyTaskKey>{};
    }

    const int64_t k_Available = static_cast<int64_t>(INT32_MAX) - static_cast<int64_t>(initialBaseSymbol);
    if (k_Available < static_cast<int64_t>(pending.size()))
    {
        return std::unexpected("plan_body_tasks: symbol address space exhausted");
    }
    const int32_t k_EffectiveStride =
        static_cast<int32_t>(std::min<int64_t>(symbolStride, k_Available / static_cast<int64_t>(pending.size())));

    std::vector<BodyTaskKey> keys;
    keys.reserve(pending.size());
    int64_t nextBase = initialBaseSymbol;
    for (const auto& p : pending)
    {
        keys.push_back(BodyTaskKey{p.m_Ui, p.m_Di, p.m_Synth, static_cast<int32_t>(nextBase), k_EffectiveStride});
        nextBase += k_EffectiveStride;
    }
    return keys;
}

} // namespace Agni
