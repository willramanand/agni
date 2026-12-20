#ifndef AGNI_SRC_SEMA_PASSES_DECLARATION_RECOVERY_H_
#define AGNI_SRC_SEMA_PASSES_DECLARATION_RECOVERY_H_

#include <cstddef>
#include <set>
#include <string>

#include "diagnostics/recovery.h"

namespace crux {

struct Program;
struct Source;
struct Type;

bool IsPoisonedNominal(const Program& program, const Type& type);

// One per invocation. Failed declarations stay in their original tables, but
// dependent declarations must not attempt to resolve their types again.
class DeclarationRecovery {
 public:
  // One declaration under recovery (D201): skipped when poisoned, poisoned when
  // it fails.
  template <typename Declaration, typename Body>
  void Check(Source& source, Declaration& declaration, Body&& body) {
    if (!declaration.poisoned && !recover(source, body)) {
      declaration.poisoned = true;
      ++poisonings_;
    }
  }
  // The declare pass: a parser placeholder (D227) registers like any
  // declaration and stays poisoned, so uses abort silently. One that fails to
  // register (a duplicate) is an ordinary poisoned duplicate from then on.
  template <typename Declaration, typename Body>
  void Enter(Source& source, Declaration& declaration, Body&& body) {
    if (!declaration.placeholder) {
      Check(source, declaration, body);
    } else if (recover(source, body)) {
      ++poisonings_;
    } else {
      declaration.placeholder = false;
    }
  }

  // A declaration whose resolved signature names a poisoned nominal type is
  // poisoned too, so later phases and bodies never see a type that failed
  // (declaration order may have resolved it before it failed). Runs only after
  // new poisonings.

  void Propagate(Program& program);
  // Every nominal still being measured holds the failed one by value, so the
  // whole chain fails with it: a later declaration on the chain stays silent
  // instead of reporting the same cycle again (D224).

  void PoisonActive(Program& program, const std::set<std::string>& active);

 private:
  size_t poisonings_ = 0;
  size_t propagated_ = 0;
};

}  // namespace crux

#endif  // AGNI_SRC_SEMA_PASSES_DECLARATION_RECOVERY_H_
