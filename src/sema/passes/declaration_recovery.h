#ifndef AGNI_SRC_SEMA_PASSES_DECLARATION_RECOVERY_H_
#define AGNI_SRC_SEMA_PASSES_DECLARATION_RECOVERY_H_

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <type_traits>
#include <utility>

#include "diagnostics/diagnostic.h"
#include "diagnostics/recovery.h"
#include "source/span.h"

namespace crux {

struct Program;
struct Source;
struct Type;

using SemaBailKind = ThreadBailKind;

inline SemaBailKind RecordStop(Source& source, Diagnostic&& diagnostic) {
  RecordThreadStop(source, std::move(diagnostic));
  return SemaBailKind::kStop;
}

inline SemaBailKind FailNonThrowing(Source& source, std::string code,
                                    std::string message, Span span) {
  RecordThreadStop(source, std::move(code), std::move(message), span);
  return SemaBailKind::kStop;
}

struct RecoverOutcome {
  bool ok = false;
  SemaBailKind bail = SemaBailKind::kNone;
};

template <typename Body>
RecoverOutcome RecoverNonThrowing(Source& source, Body&& body) {
  PollCancellation();
  const auto before = last_failure().count;
  const ThreadBailKind saved = CurrentThreadBail();
  ClearThreadBail();
  SemaBailKind bail = SemaBailKind::kNone;
#if defined(__cpp_exceptions)
  // Wave R6g: remove catch once inner sema stops throwing
  try {
    if constexpr (std::is_same_v<std::invoke_result_t<Body&>, SemaBailKind>) {
      bail = body();
    } else {
      body();
    }
  } catch (const Poisoned&) {
    bail = SemaBailKind::kPoisoned;
  } catch (const Stop&) {
    bail = SemaBailKind::kStop;
  }
#else
  if constexpr (std::is_same_v<std::invoke_result_t<Body&>, SemaBailKind>) {
    bail = body();
  } else {
    body();
  }
#endif
  if (bail == SemaBailKind::kNone) {
    bail = CurrentThreadBail();
  }
  if (bail == SemaBailKind::kNone) {
    SetThreadBail(saved);
    return {true, SemaBailKind::kNone};
  }
  if (bail == SemaBailKind::kPoisoned) {
    ClearThreadBail();
    return {false, SemaBailKind::kNone};
  }
  if (bail == SemaBailKind::kStop) {
    const auto mark = last_failure();
    if (mark.count == before || mark.source != &source ||
        source.diagnostics.empty() ||
        source.diagnostics.back().code == "E0002") {
      SetThreadBail(SemaBailKind::kStop);
      return {false, SemaBailKind::kStop};
    }
    if (const size_t limit = error_limit();
        limit != 0 && source.diagnostics.size() >= limit) {
      FailNonThrowing(source, "E0002", error_limit_note(limit),
                      source.diagnostics.back().span);
      return {false, SemaBailKind::kStop};
    }
    ClearThreadBail();
    return {false, SemaBailKind::kNone};
  }
  SetThreadBail(bail);
  return {false, bail};
}

bool IsPoisonedNominal(const Program& program, const Type& type);

// One per invocation. Failed declarations stay in their original tables, but
// dependent declarations must not attempt to resolve their types again.
class DeclarationRecovery {
 public:
  bool stopped() const noexcept { return stopped_ != SemaBailKind::kNone; }
  SemaBailKind stopped_bail() const noexcept { return stopped_; }
  void Stop(SemaBailKind bail) noexcept {
    if (stopped_ == SemaBailKind::kNone) {
      stopped_ = bail;
    }
  }
  void clear_stopped() noexcept { stopped_ = SemaBailKind::kNone; }

  // One declaration under recovery (D201): skipped when poisoned, poisoned when
  // it fails.
  template <typename Declaration, typename Body>
  void Check(Source& source, Declaration& declaration, Body&& body) {
    if (stopped() || declaration.poisoned) {
      return;
    }
    const auto outcome = RecoverNonThrowing(source, body);
    if (outcome.bail != SemaBailKind::kNone) {
      stopped_ = outcome.bail;
      return;
    }
    if (!outcome.ok) {
      declaration.poisoned = true;
      ++poisonings_;
    }
  }
  // The declare pass: a parser placeholder (D227) registers like any
  // declaration and stays poisoned, so uses abort silently. One that fails to
  // register (a duplicate) is an ordinary poisoned duplicate from then on.
  template <typename Declaration, typename Body>
  void Enter(Source& source, Declaration& declaration, Body&& body) {
    if (stopped()) {
      return;
    }
    if (!declaration.placeholder) {
      Check(source, declaration, body);
      return;
    }
    const auto outcome = RecoverNonThrowing(source, body);
    if (outcome.bail != SemaBailKind::kNone) {
      stopped_ = outcome.bail;
      return;
    }
    if (outcome.ok) {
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
  SemaBailKind stopped_ = SemaBailKind::kNone;
};

}  // namespace crux

#endif  // AGNI_SRC_SEMA_PASSES_DECLARATION_RECOVERY_H_
