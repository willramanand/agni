#pragma once

#include "language/Capabilities.hpp"

#include <cstdint>
#include <unordered_map>

namespace Agni {

// Invert a capability formula root within the shared formula DAG, caching visited nodes in `memo`.
uint32_t invert_formula(CapFormulaGraph& graph, uint32_t root_id,
                        std::unordered_map<uint32_t, uint32_t>& memo);

} // namespace Agni
