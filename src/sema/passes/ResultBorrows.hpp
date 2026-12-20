#pragma once

#include "language/LangItems.hpp"
#include "sema/passes/declaration_recovery.h"

namespace Agni
{

struct Program;
struct Function;
struct Source;
auto ResolveResultBorrows(const Program& program, Source& sourceFile, Function& f,
                          ContractRole contract) -> SemaBailKind;

} // namespace Agni
