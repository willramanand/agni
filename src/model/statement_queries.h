#ifndef AGNI_SRC_MODEL_STATEMENT_QUERIES_H_
#define AGNI_SRC_MODEL_STATEMENT_QUERIES_H_

#include "model/ast.h"

namespace Agni {

// Is there a const for loop requiring expansion in this statement tree?
bool ContainsConstFor(const Stmt& st);

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_STATEMENT_QUERIES_H_
