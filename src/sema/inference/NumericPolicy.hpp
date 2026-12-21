#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "model/Type.hpp"
#include "sema/body/NumericLiterals.hpp"

namespace Agni
{

struct Expr;
struct Program;
struct Source;

enum class NumericCategory : uint8_t
{
    Integer,
    Float
};

[[nodiscard]]
auto DefaultIntType() -> Type;

[[nodiscard]]
auto DefaultFloatType() -> Type;

[[nodiscard]]
auto DefaultNumericType(NumericCategory category) -> Type;

[[nodiscard]]
auto LiteralCategory(const Expr& e) -> std::optional<NumericCategory>;

// Unified wrapper over NumericLiterals.hpp validation. Null `report` probes without diagnostics.
[[nodiscard]]
auto CheckLiteralFits(const Program& program, const Expr& e, const Type& target, bool negative = false,
                      Source* report = nullptr) -> bool;

// Formats numeric range diagnostics (§8.4).
[[nodiscard]]
auto FormatNumericRangeDiagnostic(const Program& program, NumericCategory category, const Type& target,
                                  std::string_view literalText = {}) -> std::string;

} // namespace Agni
