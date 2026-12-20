#ifndef AGNI_SRC_BORROW_CHECK_H_
#define AGNI_SRC_BORROW_CHECK_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include "base/OriginWork.hpp"

namespace Agni {

struct PassReport;
struct Program;
struct Source;
struct Function;
// Returns the borrow-check work units spent, summed over function bodies
// (history.md#borrow-stopgap). Adds each checked body's work units to `work`
// (also a body refused over its budget, D100). `root_only` (editor root
// recheck): borrow-checks units[0] alone, the other units' results staying as
// computed; valid only after a full pass set program.borrows_checked. `facts`
// (borrow/facts.h, D260): when set, receives the move / loan facts of every
// body checked; a failing body's facts stop at its error.
struct BorrowFacts;
bool TryCheckBorrows(Program& program, uint64_t& work, bool root_only = false,
                     BorrowFacts* facts = nullptr,
                     const PassReport* report = nullptr);
// Wave R6e Stop bridge over TryCheckBorrows.
void check_borrows(Program& program, uint64_t& work, bool root_only = false,
                   BorrowFacts* facts = nullptr,
                   const PassReport* report = nullptr);
// Phase 7A: borrow-checks ONLY the specified `units` subset (in `program.order`
// order), leaving all other units' borrow state untouched; valid only while
// `program.borrows_checked` is true.
bool TryCheckBorrowsUnits(Program& program, const std::vector<size_t>& units,
                          uint64_t& work, const PassReport* report = nullptr);
// Wave R6e Stop bridge over TryCheckBorrowsUnits.
void check_borrows_units(Program& program, const std::vector<size_t>& units,
                         uint64_t& work, const PassReport* report = nullptr);
// Recheck pending linear obligations in actual frame order, after lifting
// suspensions.
bool TryCheckFrameCancellation(Program& program, Source& source,
                               Function& function, OriginCounters counters);
// Wave R6e Stop bridge over TryCheckFrameCancellation.
void check_frame_cancellation(Program& program, Source& source,
                              Function& function, OriginCounters counters);

// D115 recheck (AGNI_INTERNAL_RECHECK_INSTANCES=1,
// partition/instance_recheck.cc): share the program's receiver lookup across
// substituted bodies. An error absent in the generic becomes E9000.
std::function<bool(size_t, Function&)> TryInstanceBorrowChecker(
    Program& program, uint64_t* work, OriginCounters counters);
std::function<void(size_t, Function&)> instance_borrow_checker(
    Program& program, uint64_t* work, OriginCounters counters);

// Test only (history.md#borrow-sparse sp6j, D424; the fuzz differential): this
// thread's borrow checks run the dense oracle (true) or the sparse engine
// (false) whatever AGNI_INTERNAL_BORROW_DENSE says; nullopt = the environment's
// choice again.
void set_borrow_engine_for_testing(std::optional<bool> dense);

}  // namespace Agni

#endif  // AGNI_SRC_BORROW_CHECK_H_
