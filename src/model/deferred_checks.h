#ifndef AGNI_SRC_MODEL_DEFERRED_CHECKS_H_
#define AGNI_SRC_MODEL_DEFERRED_CHECKS_H_

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "model/generic_param.h"
#include "model/type.h"
#include "source/Span.hpp"

namespace Agni {

struct Unit;
// A storage check on a resolved type that waits for the layouts of the
// instances being made (Program::deferred_storage).
struct DeferredStorageCheck {
  Type type;
  Span span;
  Unit* unit;
  bool allow_uninit = false;
};
// One successful bound check can have several provisional Copy arguments.
// Preserve their order and the original use, including for a generic alias.
struct DeferredCopyCheck {
  Unit* unit;
  Span span;
  std::string owner;
  std::vector<std::pair<std::string, Type>> arguments;
};
struct DeferredBoundCheck {
  Unit* unit;
  Span span;
  std::string owner;
  const std::vector<GenericParam>* generics = nullptr;
  std::vector<Type> args;
  std::vector<size_t> param_indices;
};

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_DEFERRED_CHECKS_H_
