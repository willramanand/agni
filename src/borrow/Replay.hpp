#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "borrow/options/BorrowOptions.hpp"
#include "borrow/Results.hpp"
#include "diagnostics/Diagnostic.hpp"

namespace Agni
{
struct Function;
struct Program;
struct Source;
} // namespace Agni

namespace Agni::BorrowInternal
{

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
struct Replay
{
    std::optional<Diagnostic> m_SparseFirst;
    uint64_t m_SparseUnits = 0, m_Micros = 0;
    bool m_OutOfBudget = false;   // the dense replay ran out of the shared budget (E0002 dropped)
    bool m_AddressedMiss = false; // D188: a loan root outside A; the body was rerun dense
    uint64_t m_MissPartial = 0;   // the sparse run's units before the miss (log `partial`)
    bool m_Small = false;         // D452: a small body checked by the dense engine
};
// Non-throwing entry point: returns true on success, false if stopped with
// borrow_abort() set (callers check borrow_abort()).
auto TryCheckBody(Source& source, Function& function, Program& program, const Agni::Borrow::BorrowOptions& policy,
                  uint64_t* runCounter, Replay& replay, const ReceiverViewLookup* receiverViews = nullptr,
                  size_t currentUnit = SIZE_MAX, bool cancellation = false, BorrowResults::Edges* resultCalls = nullptr)
    -> bool;
// Wave R6e Stop bridge over try_check_body.
void CheckBody(Source& source, Function& function, Program& program, const Agni::Borrow::BorrowOptions& policy,
               uint64_t* runCounter, Replay& replay, const ReceiverViewLookup* receiverViews = nullptr,
               size_t currentUnit = SIZE_MAX, bool cancellation = false, BorrowResults::Edges* resultCalls = nullptr);

} // namespace Agni::BorrowInternal
