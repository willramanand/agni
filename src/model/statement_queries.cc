#include "model/statement_queries.h"

#include <initializer_list>

#include "model/ast.h"

namespace crux {

bool ContainsConstFor(const Stmt& st) {
  if (st.kind == Stmt::ConstFor) {
    return true;
  }
  for (const auto& s : st.statements) {
    if (s && ContainsConstFor(*s)) {
      return true;
    }
  }
  for (const Stmt* s :
       {st.body.get(), st.otherwise.get(), st.init.get(), st.increment.get()}) {
    if (s && ContainsConstFor(*s)) {
      return true;
    }
  }
  if (st.expr) {
    for (const auto& arm : st.expr->arms) {
      if (arm->body && ContainsConstFor(*arm->body)) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace crux
