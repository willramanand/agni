#include "lint/IntegerBounds.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

#include "model/Ast.hpp"
#include "model/Type.hpp"

namespace Agni {

bool integer_fits(Wide value, int bits, bool is_signed) {
  if (bits <= 0 || bits > 128) {
    return false;
  }
  if (!is_signed) {
    if (value < Wide{0}) {
      return false;
    }
    const Wide max_u = (Wide{1} << bits) - Wide{1};
    return value <= max_u;
  }
  const Wide half = Wide{1} << (bits - 1);
  return value >= -half && value <= half - Wide{1};
}

bool is_std_math_int_clamp(const Expr& expr) {
  if ((expr.kind != Expr::Call && expr.kind != Expr::MethodCall) ||
      !expr.type.integer() || expr.args.size() != 3 || !expr.args[0] ||
      !expr.args[1] || !expr.args[2]) {
    return false;
  }
  const std::string_view type_name = expr.type.name.str();
  const std::string expected_link =
      "crux_fn_std.math$" + std::string(type_name) + ".clamp";
  if (expr.link_name == expected_link) {
    return true;
  }
  if (!expr.link_name.Empty()) {
    return false;
  }
  return expr.text == "clamp" ||
         expr.text == (std::string(type_name) + ".clamp") ||
         expr.text.ends_with("." + std::string(type_name) + ".clamp");
}

bool expr_is_nonneg(const Expr& expr, int depth) {
  if (depth > 16) {
    return false;
  }
  if (expr.constant) {
    return *expr.constant >= Wide{0};
  }
  if (expr.type.integer() && !expr.type.signed_int()) {
    return true;
  }
  if (is_std_math_int_clamp(expr) && expr.args[1]->constant &&
      expr.args[2]->constant && *expr.args[1]->constant >= Wide{0} &&
      *expr.args[1]->constant <= *expr.args[2]->constant) {
    return true;
  }
  if (expr.kind == Expr::Cast && expr.args.size() == 1 && expr.args[0]) {
    const Type& inner = expr.args[0]->type;
    if (inner.integer() && !inner.signed_int() && expr.type.integer() &&
        expr.type.bits() > inner.bits()) {
      return true;
    }
  }
  if (expr.kind == Expr::Binary && expr.args.size() == 2 && expr.args[0] &&
      expr.args[1]) {
    if (expr.text == "&") {
      return (expr.args[0]->constant && *expr.args[0]->constant >= Wide{0}) ||
             (expr.args[1]->constant && *expr.args[1]->constant >= Wide{0});
    }
    if (expr.text == "|") {
      return expr_is_nonneg(*expr.args[0], depth + 1) &&
             expr_is_nonneg(*expr.args[1], depth + 1);
    }
  }
  return false;
}

// Bound nonnegative arithmetic against the target before doing it. This
// catches byte/digit assembly and bit offsets without assuming wrapping
// arithmetic or evaluating an unbounded product in Wide.
std::optional<Wide> unsigned_limit(const Expr& e, Wide cap, int depth) {
  if (depth > 16 || !e.type.integer() || e.type.signed_int()) {
    return std::nullopt;
  }
  if (e.constant) {
    return *e.constant >= 0 && *e.constant <= cap
               ? std::optional<Wide>{*e.constant}
               : std::nullopt;
  }
  if (e.kind != Expr::Binary || !e.link_name.Empty() || e.args.size() != 2) {
    return std::nullopt;
  }
  const auto& right = *e.args[1];
  if (right.constant && *right.constant >= 0 &&
      (e.text == "%" || e.text == "&")) {
    const Wide bound = *right.constant - (e.text == "%" ? 1 : 0);
    if (bound >= 0 && bound <= cap) {
      return bound;
    }
  }
  if (e.text == "+" || e.text == "*") {
    const auto lhs = unsigned_limit(*e.args[0], cap, depth + 1);
    const auto rhs = unsigned_limit(right, cap, depth + 1);
    if (lhs && rhs) {
      if (e.text == "+" && *lhs <= cap - *rhs) {
        return *lhs + *rhs;
      }
      if (e.text == "*" && (*rhs == 0 || *lhs <= cap / *rhs)) {
        return *lhs * *rhs;
      }
    }
  }
  return std::nullopt;
}

bool expr_fits_integer(const Expr& expr, int dst_bits, bool dst_signed,
                       int depth) {
  if (depth > 16 || dst_bits <= 0 || dst_bits > 128) {
    return false;
  }
  if (expr.constant) {
    return integer_fits(*expr.constant, dst_bits, dst_signed);
  }
  if (expr.kind == Expr::Binary && (expr.text == "+" || expr.text == "*") &&
      unsigned_limit(expr, (Wide{1} << (dst_bits - (dst_signed ? 1 : 0))) - 1,
                     depth)) {
    return true;
  }
  if (expr.kind == Expr::Cast && expr.args.size() == 1 && expr.args[0]) {
    const Type& inner = expr.args[0]->type;
    if (inner.integer() && expr.type.integer() &&
        expr.type.bits() >= inner.bits() &&
        (inner.signed_int() == expr.type.signed_int() ||
         (!inner.signed_int() && expr.type.bits() > inner.bits()))) {
      if (expr_fits_integer(*expr.args[0], dst_bits, dst_signed, depth + 1)) {
        return true;
      }
    }
  }
  if (is_std_math_int_clamp(expr) && expr.args[1]->constant &&
      expr.args[2]->constant &&
      *expr.args[1]->constant <= *expr.args[2]->constant &&
      integer_fits(*expr.args[1]->constant, dst_bits, dst_signed) &&
      integer_fits(*expr.args[2]->constant, dst_bits, dst_signed)) {
    return true;
  }
  if (expr.kind == Expr::Binary && expr.args.size() == 2 && expr.args[0] &&
      expr.args[1]) {
    if (expr.text == "&") {
      if ((expr.args[0]->constant && *expr.args[0]->constant >= Wide{0} &&
           integer_fits(*expr.args[0]->constant, dst_bits, dst_signed)) ||
          (expr.args[1]->constant && *expr.args[1]->constant >= Wide{0} &&
           integer_fits(*expr.args[1]->constant, dst_bits, dst_signed))) {
        return true;
      }
    } else if (expr.text == "|") {
      return expr_is_nonneg(*expr.args[0]) && expr_is_nonneg(*expr.args[1]) &&
             expr_fits_integer(*expr.args[0], dst_bits, dst_signed,
                               depth + 1) &&
             expr_fits_integer(*expr.args[1], dst_bits, dst_signed, depth + 1);
    } else if (expr.text == ">>") {
      const Type& lhs = expr.args[0]->type;
      if (lhs.integer() && !lhs.signed_int() && lhs.bits() > 0 &&
          expr.args[1]->constant && *expr.args[1]->constant >= Wide{0}) {
        const int src_bits = lhs.bits();
        const int sh = (*expr.args[1]->constant >= Wide{src_bits})
                           ? src_bits
                           : static_cast<int>(*expr.args[1]->constant);
        const int rem = src_bits - sh;
        return dst_signed ? (rem < dst_bits) : (rem <= dst_bits);
      }
    } else if (expr.text == "%") {
      const Type& lhs = expr.args[0]->type;
      if (lhs.integer() && !lhs.signed_int() && expr.args[1]->constant &&
          *expr.args[1]->constant > Wide{0}) {
        return integer_fits(*expr.args[1]->constant - Wide{1}, dst_bits,
                            dst_signed);
      }
    }
  }
  if (depth > 0 && expr.type.integer()) {
    const bool src_signed = expr.type.signed_int();
    const int src_bits = expr.type.bits();
    if (src_bits > 0 && ((src_signed == dst_signed && src_bits <= dst_bits) ||
                         (!src_signed && dst_signed && src_bits < dst_bits))) {
      return true;
    }
  }
  return false;
}

void IntegerInterval::narrow(const Expr& test, bool truth, int symbol,
                             int depth) {
  if (depth >= 16 || test.kind != Expr::Binary || test.args.size() != 2) {
    return;
  }
  const Expr* name = test.args[0].get();
  const Expr* limit = test.args[1].get();
  std::string_view op = test.text;
  if (op == (truth ? "&&" : "||")) {
    narrow(*name, truth, symbol, depth + 1);
    narrow(*limit, truth, symbol, depth + 1);
    return;
  }
  const bool reversed = static_cast<bool>(name->constant);
  if (reversed) {
    std::swap(name, limit);
  }
  if (name->kind != Expr::Name || name->symbol != symbol || !limit->constant ||
      !limit->type.integer() || !name->type.integer() ||
      !integer_fits(*limit->constant, name->type.bits(),
                    name->type.signed_int())) {
    return;
  }
  const Wide value = *limit->constant;
  if ((op == "==" && truth) || (op == "!=" && !truth)) {
    low = std::max(low, value);
    high = std::min(high, value);
  } else if (op == "<" || op == "<=" || op == ">" || op == ">=") {
    const bool less = (op.front() == '<') != reversed;
    const bool strict = (op.size() == 1) == truth;
    if (less == truth) {
      high = std::min(high, value - (strict ? 1 : 0));
    } else {
      low = std::max(low, value + (strict ? 1 : 0));
    }
  }
}

bool plain_guard(const Expr* e, int depth) {
  if (!e || depth >= 16) {
    return false;
  }
  // A resolved scalar constant can carry a link name. Its checked value
  // is as precise as a literal. Still exclude overloaded operators.
  if (e->kind == Expr::Name && e->constant) {
    return e->type.integer();
  }
  if (!e->link_name.Empty()) {
    return false;
  }
  if (e->kind == Expr::Name || e->constant) {
    return e->type.integer();
  }
  if (e->kind == Expr::Cast && e->type.integer() && e->args.size() == 1) {
    return plain_guard(e->args.front().get(), depth + 1);
  }
  if (e->kind != Expr::Binary || e->args.size() != 2) {
    return false;
  }
  const std::string_view op = e->text;
  // Built-in integer arithmetic can share a condition with a proven bound.
  // IntegerInterval only infers facts from direct name/literal comparisons.
  return (op == "||" || op == "&&" || op == "<" || op == "<=" || op == ">" ||
          op == ">=" || op == "==" || op == "!=" ||
          (e->type.integer() &&
           (op == "+" || op == "-" || op == "*" || op == "/" || op == "%"))) &&
         plain_guard(e->args[0].get(), depth + 1) &&
         plain_guard(e->args[1].get(), depth + 1);
}

bool immutable_guard(const Expr& test) {
  if (test.kind == Expr::Name && !test.constant) {
    return !test.mutable_place && test.symbol >= 0;
  }
  return test.constant ||
         std::all_of(test.args.begin(), test.args.end(),
                     [](const auto& arg) { return arg && immutable_guard(*arg); });
}

bool RangeBounds::read(const Stmt& range) {
  if (!range.range_for || range.statements.size() < 3) {
    return false;
  }
  const auto& loop = *range.statements.back();
  const auto* test = loop.condition.get();
  // Inclusive ranges stop via a synthetic flag before the last increment.
  if (test && test->kind == Expr::Binary && test->text == "&&" &&
      test->args.size() == 2) {
    test = test->args[1].get();
  }
  if (loop.kind != Stmt::For || !loop.body || loop.body->statements.empty() ||
      !test || test->kind != Expr::Binary ||
      (test->text != "<" && test->text != "<=") || test->args.size() != 2 ||
      test->args[0]->kind != Expr::Name || test->args[1]->kind != Expr::Name ||
      !test->link_name.Empty()) {
    return false;
  }
  const auto& binding = *loop.body->statements.front();
  if (binding.kind != Stmt::Binding || binding.mutable_binding ||
      binding.symbol < 0 || !binding.type.integer() || !binding.expr ||
      binding.expr->kind != Expr::Name ||
      binding.expr->symbol != test->args[0]->symbol) {
    return false;
  }
  symbol = binding.symbol;
  inclusive = test->text == "<=";
  for (size_t i = 0; i < 2; ++i) {
    const auto& bound = *range.statements[i];
    if (bound.kind != Stmt::Binding || !bound.expr || !bound.expr->constant ||
        bound.type != binding.type || !bound.expr->type.integer()) {
      continue;
    }
    if (bound.symbol == test->args[0]->symbol) {
      lower = bound.expr.get();
    } else if (bound.symbol == test->args[1]->symbol) {
      upper = bound.expr.get();
    }
  }
  return lower || upper;
}

void IntegerGuards::add(const Expr& condition, bool truth) {
  // IntegerInterval represents one contiguous range. Excluding one value
  // or taking a disjunction provides no interval refinement. In particular,
  // failed equality tests in a dispatch chain must not crowd out inner bounds.
  const std::string_view op = condition.text;
  if (condition.kind != Expr::Binary || op == (truth ? "!=" : "==") ||
      op == (truth ? "||" : "&&")) {
    return;
  }
  if (size < predicates.size()) {
    predicates[size++] = {&condition, truth, immutable_guard(condition)};
  }
}

void IntegerGuards::invalidate_writable() {
  size_t kept = 0;
  for (size_t i = 0; i < size; ++i) {
    if (predicates[i].immutable) {
      predicates[kept++] = predicates[i];
    }
  }
  size = kept;
}

bool IntegerGuards::fits(const Expr& value, const Type& dst) const {
  if ((!ranges && size == 0) || value.kind != Expr::Name || value.symbol < 0 ||
      !value.type.integer() || !dst.integer()) {
    return false;
  }
  const int width = value.type.bits();
  if (width < 1 || width > 128) {
    return false;
  }
  const bool sign = value.type.signed_int();
  const Wide boundary = Wide{1} << (width - (sign ? 1 : 0));
  IntegerInterval interval{sign ? -boundary : Wide{0}, boundary - 1};
  for (auto* range = ranges; range; range = range->outer) {
    if (range->symbol != value.symbol) {
      continue;
    }
    if (range->lower) {
      interval.low = *range->lower->constant;
    }
    if (range->upper) {
      interval.high = *range->upper->constant - (range->inclusive ? 0 : 1);
    }
    break;
  }
  for (size_t i = 0; i < size; ++i) {
    interval.narrow(*predicates[i].condition, predicates[i].truth,
                    value.symbol);
  }
  return interval.low <= interval.high &&
         integer_fits(interval.low, dst.bits(), dst.signed_int()) &&
         integer_fits(interval.high, dst.bits(), dst.signed_int());
}

}  // namespace Agni
