#ifndef AGNI_SRC_BORROW_REPLAY_H_
#define AGNI_SRC_BORROW_REPLAY_H_

#include <cstddef>
#include <cstdint>
#include <optional>

#include "borrow/options/BorrowOptions.hpp"
#include "borrow/results.h"
#include "diagnostics/Diagnostic.hpp"

namespace Agni {
struct Function;
struct Program;
struct Source;
}  // namespace Agni

namespace Agni::borrow_internal {

struct ReceiverViewLookup;
// D182 (sp6c): the sparse engine decides accept / reject; a body it rejects is
// replayed with the dense engine, whose first error becomes the body's
// diagnostic (on multi-error bodies phase 1 can meet a rest-fact error before
// dense's first, D161). Not replayed: E0002 (a budget refusal is the engine's
// own verdict, and replaying it doubles the cost of the largest bodies), E9000
// (the fault hook, unless FAULT=replay, D183), an error in another source. A
// replay the dense engine accepts (a verdict difference, the oracle's hard
// case) keeps the sparse diagnostics. `replay` tells the borrow log what
// happened, incl. the sparse engine's own first error.
struct Replay {
  std::optional<Diagnostic> sparse_first;
  uint64_t sparse_units = 0, micros = 0;
  bool out_of_budget =
      false;  // the dense replay ran out of the shared budget (E0002 dropped)
  bool addressed_miss =
      false;  // D188: a loan root outside A; the body was rerun dense
  uint64_t miss_partial =
      0;               // the sparse run's units before the miss (log `partial`)
  bool small = false;  // D452: a small body checked by the dense engine
};
// Non-throwing entry point: returns true on success, false if stopped with
// borrow_abort() set (callers check borrow_abort()).
bool try_check_body(Source& source, Function& function, Program& program,
                    const Agni::Borrow::BorrowOptions& policy,
                    uint64_t* run_counter, Replay& replay,
                    const ReceiverViewLookup* receiver_views = nullptr,
                    size_t current_unit = SIZE_MAX, bool cancellation = false,
                    borrow_results::Edges* result_calls = nullptr);
// Wave R6e Stop bridge over try_check_body.
void check_body(Source& source, Function& function, Program& program,
                const Agni::Borrow::BorrowOptions& policy, uint64_t* run_counter,
                Replay& replay,
                const ReceiverViewLookup* receiver_views = nullptr,
                size_t current_unit = SIZE_MAX, bool cancellation = false,
                borrow_results::Edges* result_calls = nullptr);

}  // namespace Agni::borrow_internal

#endif  // AGNI_SRC_BORROW_REPLAY_H_
