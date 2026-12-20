#pragma once

#include <cstddef>
#include "partition/Partition.hpp"

namespace Agni::Lowering
{
// One set of counters for one CGU. Eligibility belongs to CopiedFrom.
// Only a body actually queued for this CGU consumes a slot.
class CopyBudget
{
public:
    explicit CopyBudget(const Partition& partition) : m_Partition(partition)
    {
    }

    [[nodiscard]]
    auto Exceeded(const Function& function, std::size_t unit, bool loopHot, std::size_t depth) const -> bool;
    void Record(const CguFunction& imported, bool loopHot, std::size_t depth);

private:
    struct Pool
    {
        std::size_t m_Clones = 0;
        std::size_t m_Bytes = 0;
    };
    const Partition& m_Partition;
    Pool m_Plain;
    Pool m_Hot;
};
} // namespace Agni::Lowering
