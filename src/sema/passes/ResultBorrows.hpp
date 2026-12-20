#pragma once

#include "language/lang_items.h"
#include "sema/passes/declaration_recovery.h"

namespace crux
{

struct Program;
struct Function;
struct Source;
auto ResolveResultBorrows(const Program& program, Source& sourceFile, Function& f,
                          ContractRole contract) -> SemaBailKind;

} // namespace crux
