#ifndef AGNI_SRC_SEMA_BODY_NUMERIC_LITERALS_H_
#define AGNI_SRC_SEMA_BODY_NUMERIC_LITERALS_H_

#include <optional>
#include <string>

#include "model/arena.h"
#include "model/ast.h"
#include "model/wide_constant.h"

namespace crux {

struct Program;
struct Source;
struct Type;
std::string WideDecimal(Wide value);

// A null report checks candidate payloads without emitting a diagnostic.
// Both paths use the destination's exact conversion and rounding rules.
std::optional<Wide> IntegerLiteralValue(const Expr& e, const Type& target,
                                        bool negative, Source* report);
std::optional<double> FloatingLiteralValue(const Program& program,
                                           const Expr& e, const Type& target,
                                           Source* report);

// An untyped number literal anywhere under `e` (a cast is not looked into: it
// types its operand; a match is treated as holding one).

bool HasUntypedNumber(const E& e);

inline bool IsFloatingLiteral(const E& e) {
  return e->kind == Expr::Float ||
         (e->kind == Expr::Unary && IsFloatingLiteral(e->args[0]));
}

}  // namespace crux

#endif  // AGNI_SRC_SEMA_BODY_NUMERIC_LITERALS_H_
