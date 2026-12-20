#pragma once

#include "language/lang_items.h"

namespace crux
{

struct Program;
struct Function;
struct Source;
void ResolveResultBorrows(const Program& program, Source& sourceFile, Function& f, ContractRole contract);

} // namespace crux
