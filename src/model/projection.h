#ifndef AGNI_SRC_MODEL_PROJECTION_H_
#define AGNI_SRC_MODEL_PROJECTION_H_

#include <string>

namespace Agni {

struct Expr;
struct Function;
// D787: the body expression lowering may inline at a call of `f` (a projection:
// one `return E;` whose E only reads parameters, fields, view lengths / data
// pointers and pointer casts; no call, check, cleanup or generics), else
// nullptr. Valid after check(). interface_text prints a public one
// (projection_text), so a body edit rekeys importers.
const Expr* inline_projection(const Function& f);
std::string projection_text(const Function& f, const Expr& body);

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_PROJECTION_H_
