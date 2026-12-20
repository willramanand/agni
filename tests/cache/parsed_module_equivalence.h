#ifndef AGNI_TESTS_CACHE_PARSED_MODULE_EQUIVALENCE_H_
#define AGNI_TESTS_CACHE_PARSED_MODULE_EQUIVALENCE_H_

#include <string>

#include "model/module.h"

namespace crux {

// Compares two parsed Modules field-by-field (including pointed-to `embeds` and
// `condition_blocks` nodes) and returns true iff they are structurally
// identical.
bool parsed_modules_equivalent(const Module& a, const Module& b,
                               std::string* mismatch = nullptr);

}  // namespace crux

#endif  // AGNI_TESTS_CACHE_PARSED_MODULE_EQUIVALENCE_H_
