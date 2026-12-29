#pragma once

#include "borrow/options/BorrowOptions.hpp"

namespace Agni
{

// Resolve test overrides on the initiating thread, before worker dispatch.
auto ReadBorrowOptions() -> Agni::Borrow::BorrowOptions;

} // namespace Agni
