#ifndef AGNI_SRC_ANALYSIS_BORROW_POLICY_H_
#define AGNI_SRC_ANALYSIS_BORROW_POLICY_H_

#include "borrow/options/BorrowOptions.hpp"

namespace crux {

// Resolve test overrides on the initiating thread, before worker dispatch.
borrow_internal::BorrowOptions ReadBorrowOptions();

}  // namespace crux

#endif  // AGNI_SRC_ANALYSIS_BORROW_POLICY_H_
