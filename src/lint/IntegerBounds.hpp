#pragma once

#include <array>
#include <cstddef>
#include <optional>

#include "model/WideConstant.hpp"

namespace Agni {

struct Expr;
struct Stmt;
struct Type;

bool integer_fits(Wide value, int bits, bool is_signed);
bool is_std_math_int_clamp(const Expr& expr);
bool expr_is_nonneg(const Expr& expr, int depth = 0);
std::optional<Wide> unsigned_limit(const Expr& e, Wide cap, int depth);
bool expr_fits_integer(const Expr& expr, int dst_bits, bool dst_signed,
                       int depth = 0);

// Carry only predicates on resolved scalar locals. These facts are lint
// evidence, never instructions to elide a runtime check. Bounds use Wide so
// +/-1 at a 128-bit endpoint cannot overflow. An unknown expression leaves the
// warning.
struct IntegerInterval {
  Wide low;
  Wide high;

  void narrow(const Expr& test, bool truth, int symbol, int depth = 0);
};

// A guard can establish facts only when both operands are read without calls,
// user-defined operators or stores. Dropping evidence is always conservative.
bool plain_guard(const Expr* e, int depth = 0);

// A fact about an immutable scalar is valid throughout its lexical scope.
// Mutable names are retained only until a possible write or escape.
bool immutable_guard(const Expr& test);

// A checked range binds an immutable copy of the counter on each iteration.
// Resolve the synthetic start and stop by symbol, since literal ranges can
// evaluate the upper bound first. Never infer these bounds for a mutable copy.
struct RangeBounds {
  const RangeBounds* outer = nullptr;
  int symbol = -1;
  const Expr* lower = nullptr;
  const Expr* upper = nullptr;
  bool inclusive = false;

  bool read(const Stmt& range);
};

struct IntegerGuards {
  const RangeBounds* ranges = nullptr;
  struct Predicate {
    const Expr* condition;
    bool truth;
    bool immutable;
  };
  // Bound both storage and inference cost even for very long chains of guards.
  std::array<Predicate, 8> predicates{};
  size_t size = 0;

  void add(const Expr& condition, bool truth);
  void invalidate_writable();
  bool fits(const Expr& value, const Type& dst) const;
};

}  // namespace Agni
