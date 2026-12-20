#pragma once

#include "model/wide_constant.h"

#include <string>

namespace crux::lowering {
// Textual LLVM IR helpers shared by every lowering file.
std::string number(Wide n);
std::string slot(int id);

} // namespace crux::lowering
