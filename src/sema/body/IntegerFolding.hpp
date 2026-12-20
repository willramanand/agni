#pragma once

#include <optional>
#include <string_view>

#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Expr;
struct Program;
struct Source;
struct Type;

// The folded value of `int.<op>` on constant bits `v` (rotate count `n`);
// nothing for a byte array result. E0501 when next_power_of_two overflows
// (P0001 at run time).

auto FoldIntegerMethod(const Program& program, Source& source, std::string_view op, Wide value, Wide count,
                       const Type& type, Span span) -> std::optional<Wide>;

// `T.from_le_bytes([1, 2, 3, 4])` with constant bytes: the folded T
// (little-endian targets only, so `ne` = `le`); nothing when a byte is not
// constant.

auto FoldIntegerBytes(std::string_view op, const Expr& bytes, const Type& type) -> std::optional<Wide>;

} // namespace Agni
