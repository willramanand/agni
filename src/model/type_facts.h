#ifndef AGNI_SRC_MODEL_TYPE_FACTS_H_
#define AGNI_SRC_MODEL_TYPE_FACTS_H_

#include <cstddef>
#include <optional>

#include "language/capabilities.h"
#include "model/storage_layout.h"
#include "model/type_name.h"

namespace crux {

// Trait-dependent facts of one distinct type (checker.cpp type_facts), memoized
// per name identity; `name` keeps that identity alive.
struct TypeFacts {
  TypeName name;
  std::optional<StorageLayout> layout;
  Caps caps;
  bool parameter_free = true;
  bool storage_valid = false;             // passed validate_array_storage
  std::optional<size_t> nominal_results;  // nominal_result_positions
};

}  // namespace crux

#endif  // AGNI_SRC_MODEL_TYPE_FACTS_H_
