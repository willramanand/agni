#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include "borrow/engine.h"
#include "borrow/loan_set.h"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/work.h"
#include "model/function.h"
#include "source/source_file.h"

namespace crux::borrow_internal {
void BorrowChecker::run(bool check_cancellation, uint64_t* run_counter) {
  // Include dense reruns, cancellation checks and default-on instance checks.
  if (run_counter) ++*run_counter;
  cancellation = check_cancellation;
  borrow_work() = spent;
  site_units() = {};
  site_units()[static_cast<size_t>(Site::other)] =
      spent;  // split sums to `units`
  revive_count() = 0;
  const uint64_t bytes = function.span.end - function.span.start;
  const uint64_t budget = work_budget(bytes, borrow_work_scale());
  struct Budget {
    explicit Budget(uint64_t units) { borrow_budget() = units; }
    Budget(const Budget&) = delete;
    Budget& operator=(const Budget&) = delete;
    ~Budget() { borrow_budget() = UINT64_MAX; }
  } scope_budget(budget);
  struct Pools {
    borrow_place::IdPool* ids;
    LoanPool* loans;
    Pools(borrow_place::IdPool& ids, LoanPool& loans)
        : ids(std::exchange(id_pool(), &ids)),
          loans(std::exchange(loan_pool(), &loans)) {}
    Pools(const Pools&) = delete;
    Pools& operator=(const Pools&) = delete;
    ~Pools() {
      id_pool() = ids;
      loan_pool() = loans;
    }
  } scope_pools(id_table, loan_table);
  struct Symbolic {  // sp6e2: RefSets are region handles while this run is
                     // sparse
    RegionContext saved;
    explicit Symbolic(RegionContext context)
        : saved(std::exchange(CurrentRegions(), context)) {}
    Symbolic(const Symbolic&) = delete;
    Symbolic& operator=(const Symbolic&) = delete;
    ~Symbolic() { CurrentRegions() = saved; }
  } scope_symbolic(
      {engine == Agni::Borrow::Engine::Sparse ? &region_table : nullptr,
       policy.m_Crosscheck, policy.m_SkippedSite});
  struct Mask {  // D186: stale references masked while this run is sparse
    bool saved;
    explicit Mask(bool on) : saved(std::exchange(stale_masked(), on)) {}
    Mask(const Mask&) = delete;
    Mask& operator=(const Mask&) = delete;
    ~Mask() { stale_masked() = saved; }
  } scope_mask(engine == Agni::Borrow::Engine::Sparse);
  borrow_abort() = BorrowAbort::none;
  analyse();
  if (borrow_abort() == BorrowAbort::addressed_miss) {
    return;
  }
  if (borrow_abort() == BorrowAbort::none) {
    generic_results.publish(source);
    if (borrow_aborted()) {
      return;
    }
  }
  if (borrow_abort() == BorrowAbort::work_budget) {
    borrow_abort() = BorrowAbort::none;
    fail_borrow(
        source, "E0002",
        "borrow analysis of '" + function.name + "' exceeds its work budget (" +
            std::to_string(borrow_work()) + " > " + std::to_string(budget) +
            " for " + std::to_string(bytes) +
            " source bytes); split the function or pass --borrow-work-scale 0",
        function.span);
    return;
  }
  if (borrow_aborted()) {
    return;
  }
  // Only reached when analyse() returned with no abort, so the fault hits
  // exactly the bodies analyse() raised nothing on; a rejected body keeps its
  // own error. Raising it before analyse() would leave replaces_parameters
  // unsized, and the E0210 destructor pass indexes [0]
  // (history.md#hardening-debt, sp6b).
  if (engine == Agni::Borrow::Engine::Sparse &&
      policy.m_Fault != Agni::Borrow::Fault::Off &&
      policy.m_Fault != Agni::Borrow::Fault::Addressed &&
      policy.m_Fault != Agni::Borrow::Fault::Close &&
      policy.m_Fault != Agni::Borrow::Fault::Oracle &&
      policy.m_Fault != Agni::Borrow::Fault::Lost) {
    fail_borrow(source, "E9000",
                "internal error: forced sparse borrow-engine fault in '" +
                    function.name + "' (AGNI_INTERNAL_BORROW_SPARSE_FAULT=" +
                    Agni::Borrow::FaultName(policy.m_Fault) + ")",
                function.span);
  }
}
}  // namespace crux::borrow_internal
