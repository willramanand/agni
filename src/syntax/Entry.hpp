#pragma once

#include <vector>

#include "syntax/Token.hpp"

namespace Agni {
struct Module;
namespace syntax_internal {
// Called inside the module's arena scope after declarations are complete.
// Keep synthetic entry wrappers out of the formatter's layout view.
void FinishModule(Module& module, const std::vector<Token>& tokens,
                  bool text_literals, bool c_text_literals, bool layout);
}  // namespace syntax_internal
}  // namespace Agni
