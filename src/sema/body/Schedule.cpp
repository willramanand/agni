#include "sema/body/Schedule.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <utility>
#include <vector>

#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

auto PlanBodyBatches(const Program& program, const std::vector<size_t>& order) -> std::vector<std::vector<size_t>>
{
    std::vector<std::vector<size_t>> batches;
    if (program.m_BodySummaries)
    {
        std::vector<uint8_t> inOrder(program.m_Units.size(), 0);
        for (const size_t k_Idx : order)
        {
            inOrder[k_Idx] = 1;
        }
        std::vector<size_t> level(program.m_Units.size(), 0);
        size_t maxLevel = 0;
        for (const size_t k_Idx : order)
        {
            size_t lvl = 0;
            const auto& u = *program.m_Units[k_Idx];
            for (const auto& [k_Unused, k_Dep] : u.m_Imports)
            {
                if (k_Dep != k_Idx && k_Dep < inOrder.size() && inOrder[k_Dep])
                {
                    lvl = std::max(lvl, level[k_Dep] + 1);
                }
            }
            for (const auto& [k_Unused, k_Sym] : u.m_ImportedSymbols)
            {
                if (k_Sym.m_Unit != k_Idx && k_Sym.m_Unit < inOrder.size() && inOrder[k_Sym.m_Unit])
                {
                    lvl = std::max(lvl, level[k_Sym.m_Unit] + 1);
                }
            }
            level[k_Idx] = lvl;
            maxLevel = std::max(maxLevel, lvl);
        }
        batches.resize(maxLevel + 1);
        for (const size_t k_Idx : order)
        {
            batches[level[k_Idx]].push_back(k_Idx);
        }
    }
    else
    {
        batches.push_back(order);
    }

    return batches;
}
void UnitPrefixCapture::Detach(Source& source, size_t diagStart, size_t warnStart)
{
    if (source.m_Diagnostics.size() > diagStart)
    {
        m_Diagnostics.assign(
            std::make_move_iterator(source.m_Diagnostics.begin() + static_cast<std::ptrdiff_t>(diagStart)),
            std::make_move_iterator(source.m_Diagnostics.end()));
        source.m_Diagnostics.resize(diagStart);
    }
    if (source.m_Warnings.size() > warnStart)
    {
        m_Warnings.assign(std::make_move_iterator(source.m_Warnings.begin() + static_cast<std::ptrdiff_t>(warnStart)),
                          std::make_move_iterator(source.m_Warnings.end()));
        source.m_Warnings.resize(warnStart);
    }
}
void UnitPrefixCapture::Restore(Source& source)
{
    for (auto& d : m_Diagnostics)
    {
        source.m_Diagnostics.push_back(std::move(d));
    }
    for (auto& w : m_Warnings)
    {
        source.m_Warnings.push_back(std::move(w));
    }
}

} // namespace Agni
