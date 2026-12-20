#ifndef AGNI_SRC_ANALYSIS_BORROW_POLICY_H_
#define AGNI_SRC_ANALYSIS_BORROW_POLICY_H_

#include "borrow/options/BorrowOptions.hpp"

namespace Agni {

// Resolve test overrides on the initiating thread, before worker dispatch.
Agni::Borrow::BorrowOptions ReadBorrowOptions();

}  // namespace Agni

#endif  // AGNI_SRC_ANALYSIS_BORROW_POLICY_H_
