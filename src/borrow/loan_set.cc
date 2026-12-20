#include "borrow/loan_set.h"

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>


namespace crux::borrow_internal {

void RefSet::join(const RefSet& other) {
        if (RefRegions* table = ref_regions()) {
            const JoinKey* key = join_key();
            if (key && key->slot) { // a block entry join (sp6e3): the slot's keyed phi
                std::vector<RefRegions::Handle> operands;
                for (RefRegions::Handle side : {region_, other.region_}) {
                    if (side &&
                        std::find(operands.begin(), operands.end(), side) == operands.end()) {
                        operands.push_back(side);
                    }
                }
                const uint32_t block = key->head && *key->slot >= 0 && key->owner
                                           ? key->owner(key->owner_context, *key, *key->slot)
                                           : key->block;
                region_ = table->phi({block, *key->slot}, std::move(operands), key->head);
                return;
            }
            region_ = table->unite(region_, other.region_);
        } else {
            loans_.merge(other.loans_);
        }
    }

} // namespace crux::borrow_internal
