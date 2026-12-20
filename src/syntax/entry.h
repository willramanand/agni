#ifndef AGNI_SRC_SYNTAX_ENTRY_H_
#define AGNI_SRC_SYNTAX_ENTRY_H_

#include <vector>

#include "syntax/token.h"

namespace Agni {
struct Module;
namespace syntax_internal {
// Called inside the module's arena scope after declarations are complete.
// Keep synthetic entry wrappers out of the formatter's layout view.
void FinishModule(Module& module, const std::vector<Token>& tokens,
                  bool text_literals, bool c_text_literals, bool layout);
}  // namespace syntax_internal
}  // namespace Agni

#endif  // AGNI_SRC_SYNTAX_ENTRY_H_
