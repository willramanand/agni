#ifndef AGNI_SRC_SEMA_BODY_INTEGER_FOLDING_H_
#define AGNI_SRC_SEMA_BODY_INTEGER_FOLDING_H_

#include <optional>
#include <string_view>

#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni {

struct Expr;
struct Program;
struct Source;
struct Type;

// The folded value of `int.<op>` on constant bits `v` (rotate count `n`);
// nothing for a byte array result. E0501 when next_power_of_two overflows
// (P0001 at run time).

std::optional<Wide> FoldIntegerMethod(const Program& program, Source& source,
                                      std::string_view op, Wide value,
                                      Wide count, const Type& type, Span span);

// `T.from_le_bytes([1, 2, 3, 4])` with constant bytes: the folded T
// (little-endian targets only, so `ne` = `le`); nothing when a byte is not
// constant.

std::optional<Wide> FoldIntegerBytes(std::string_view op, const Expr& bytes,
                                     const Type& type);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_INTEGER_FOLDING_H_
