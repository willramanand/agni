#ifndef AGNI_SRC_DIAGNOSTICS_STOP_H_
#define AGNI_SRC_DIAGNOSTICS_STOP_H_

#include <exception>

namespace crux {

struct Stop final : std::exception {
  const char* what() const noexcept override { return "compilation stopped"; }
};
// A use of a declaration that failed to check (`poisoned`): the using
// declaration stops without a diagnostic of its own (D201). Never escapes
// check(); recover() absorbs it.
struct Poisoned final : std::exception {
  const char* what() const noexcept override {
    return "use of a declaration that failed to check";
  }
};

}  // namespace crux

#endif  // AGNI_SRC_DIAGNOSTICS_STOP_H_
