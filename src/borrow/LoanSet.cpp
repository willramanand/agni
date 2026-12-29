#include "borrow/LoanSet.hpp"

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace Agni::BorrowInternal
{

void RefSet::Join(const RefSet& other)
{
    if (RefRegions* table = CurrentRefRegions())
    {
        const JoinKey* key = CurrentJoinKey();
        if (key && key->m_Slot)
        { // a block entry join (sp6e3): the slot's keyed phi
            std::vector<RefRegions::Handle> operands;
            for (RefRegions::Handle side : {m_Region, other.m_Region})
            {
                if (side && std::find(operands.begin(), operands.end(), side) == operands.end())
                {
                    operands.push_back(side);
                }
            }
            const uint32_t k_Block = key->m_Head && *key->m_Slot >= 0 && key->m_Owner
                                         ? key->m_Owner(key->m_OwnerContext, *key, *key->m_Slot)
                                         : key->m_Block;
            m_Region = table->Phi({k_Block, *key->m_Slot}, std::move(operands), key->m_Head);
            return;
        }
        m_Region = table->Unite(m_Region, other.m_Region);
    }
    else
    {
        m_Loans.Merge(other.m_Loans);
    }
}

} // namespace Agni::BorrowInternal
