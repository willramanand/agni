#pragma once

#include <vector>

#include "syntax/Token.hpp"

namespace Agni
{
struct Module;
namespace SyntaxInternal
{
// Called inside the module's arena scope after declarations are complete.
// Keep synthetic entry wrappers out of the formatter's layout view.
void FinishModule(Module& module, const std::vector<Token>& tokens, bool textLiterals, bool cTextLiterals, bool layout);
} // namespace SyntaxInternal
} // namespace Agni
