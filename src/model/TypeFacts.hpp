#pragma once

#include <cstddef>
#include <optional>

#include "language/Capabilities.hpp"
#include "model/StorageLayout.hpp"
#include "model/TypeName.hpp"

namespace Agni {

// Trait-dependent facts of one distinct type (LookupTypeFacts), memoized
// per name identity; `name` keeps that identity alive.
struct TypeFacts {
  TypeName name;
  std::optional<StorageLayout> layout;
  Caps caps;
  bool parameter_free = true;
  bool storage_valid = false;             // passed ValidateArrayStorage
  std::optional<size_t> nominal_results;  // nominal result count
};

}  // namespace Agni
