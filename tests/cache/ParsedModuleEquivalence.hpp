#pragma once

#include <string>

#include "model/Module.hpp"

namespace Agni {

// Compares two parsed Modules field-by-field (including pointed-to `embeds` and
// `condition_blocks` nodes) and returns true iff they are structurally
// identical.
bool ParsedModulesEquivalent(const Module& a, const Module& b,
                             std::string* mismatch = nullptr);

}  // namespace Agni
