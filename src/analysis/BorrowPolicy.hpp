#pragma once

#include "borrow/options/BorrowOptions.hpp"

namespace Agni {

// Resolve test overrides on the initiating thread, before worker dispatch.
Agni::Borrow::BorrowOptions ReadBorrowOptions();

}  // namespace Agni
