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
  if ((expr.m_Kind != Expr::Kind::Call && expr.m_Kind != Expr::Kind::MethodCall) ||
      !expr.m_Type.Integer() || expr.m_Args.size() != 3 || !expr.m_Args[0] ||
      !expr.m_Args[1] || !expr.m_Args[2]) {
    return false;
  }
  const std::string_view type_name = expr.m_Type.m_Name.Str();
  const std::string expected_link =
      "crux_fn_std.math$" + std::string(type_name) + ".clamp";
  if (expr.m_LinkName == expected_link) {
    return true;
  }
  if (!expr.m_LinkName.Empty()) {
    return false;
  }
  return expr.m_Text == "clamp" ||
         expr.m_Text == (std::string(type_name) + ".clamp") ||
         expr.m_Text.ends_with("." + std::string(type_name) + ".clamp");
}

bool expr_is_nonneg(const Expr& expr, int depth) {
  if (depth > 16) {
    return false;
  }
  if (expr.m_Constant) {
    return *expr.m_Constant >= Wide{0};
  }
  if (expr.m_Type.Integer() && !expr.m_Type.SignedInt()) {
    return true;
  }
  if (is_std_math_int_clamp(expr) && expr.m_Args[1]->m_Constant &&
      expr.m_Args[2]->m_Constant && *expr.m_Args[1]->m_Constant >= Wide{0} &&
      *expr.m_Args[1]->m_Constant <= *expr.m_Args[2]->m_Constant) {
    return true;
  }
  if (expr.m_Kind == Expr::Kind::Cast && expr.m_Args.size() == 1 && expr.m_Args[0]) {
    const Type& inner = expr.m_Args[0]->m_Type;
    if (inner.Integer() && !inner.SignedInt() && expr.m_Type.Integer() &&
        expr.m_Type.Bits() > inner.Bits()) {
      return true;
    }
  }
  if (expr.m_Kind == Expr::Kind::Binary && expr.m_Args.size() == 2 && expr.m_Args[0] &&
      expr.m_Args[1]) {
    if (expr.m_Text == "&") {
      return (expr.m_Args[0]->m_Constant && *expr.m_Args[0]->m_Constant >= Wide{0}) ||
             (expr.m_Args[1]->m_Constant && *expr.m_Args[1]->m_Constant >= Wide{0});
    }
    if (expr.m_Text == "|") {
      return expr_is_nonneg(*expr.m_Args[0], depth + 1) &&
             expr_is_nonneg(*expr.m_Args[1], depth + 1);
    }
  }
  return false;
}

// Bound nonnegative arithmetic against the target before doing it. This
// catches byte/digit assembly and bit offsets without assuming wrapping
// arithmetic or evaluating an unbounded product in Wide.
std::optional<Wide> unsigned_limit(const Expr& e, Wide cap, int depth) {
  if (depth > 16 || !e.m_Type.Integer() || e.m_Type.SignedInt()) {
    return std::nullopt;
  }
  if (e.m_Constant) {
    return *e.m_Constant >= 0 && *e.m_Constant <= cap
               ? std::optional<Wide>{*e.m_Constant}
               : std::nullopt;
  }
  if (e.m_Kind != Expr::Kind::Binary || !e.m_LinkName.Empty() || e.m_Args.size() != 2) {
    return std::nullopt;
  }
  const auto& right = *e.m_Args[1];
  if (right.m_Constant && *right.m_Constant >= 0 &&
      (e.m_Text == "%" || e.m_Text == "&")) {
    const Wide bound = *right.m_Constant - (e.m_Text == "%" ? 1 : 0);
    if (bound >= 0 && bound <= cap) {
      return bound;
    }
  }
  if (e.m_Text == "+" || e.m_Text == "*") {
    const auto lhs = unsigned_limit(*e.m_Args[0], cap, depth + 1);
    const auto rhs = unsigned_limit(right, cap, depth + 1);
    if (lhs && rhs) {
      if (e.m_Text == "+" && *lhs <= cap - *rhs) {
        return *lhs + *rhs;
      }
      if (e.m_Text == "*" && (*rhs == 0 || *lhs <= cap / *rhs)) {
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
  if (expr.m_Constant) {
    return integer_fits(*expr.m_Constant, dst_bits, dst_signed);
  }
  if (expr.m_Kind == Expr::Kind::Binary && (expr.m_Text == "+" || expr.m_Text == "*") &&
      unsigned_limit(expr, (Wide{1} << (dst_bits - (dst_signed ? 1 : 0))) - 1,
                     depth)) {
    return true;
  }
  if (expr.m_Kind == Expr::Kind::Cast && expr.m_Args.size() == 1 && expr.m_Args[0]) {
    const Type& inner = expr.m_Args[0]->m_Type;
    if (inner.Integer() && expr.m_Type.Integer() &&
        expr.m_Type.Bits() >= inner.Bits() &&
        (inner.SignedInt() == expr.m_Type.SignedInt() ||
         (!inner.SignedInt() && expr.m_Type.Bits() > inner.Bits()))) {
      if (expr_fits_integer(*expr.m_Args[0], dst_bits, dst_signed, depth + 1)) {
        return true;
      }
    }
  }
  if (is_std_math_int_clamp(expr) && expr.m_Args[1]->m_Constant &&
      expr.m_Args[2]->m_Constant &&
      *expr.m_Args[1]->m_Constant <= *expr.m_Args[2]->m_Constant &&
      integer_fits(*expr.m_Args[1]->m_Constant, dst_bits, dst_signed) &&
      integer_fits(*expr.m_Args[2]->m_Constant, dst_bits, dst_signed)) {
    return true;
  }
  if (expr.m_Kind == Expr::Kind::Binary && expr.m_Args.size() == 2 && expr.m_Args[0] &&
      expr.m_Args[1]) {
    if (expr.m_Text == "&") {
      if ((expr.m_Args[0]->m_Constant && *expr.m_Args[0]->m_Constant >= Wide{0} &&
           integer_fits(*expr.m_Args[0]->m_Constant, dst_bits, dst_signed)) ||
          (expr.m_Args[1]->m_Constant && *expr.m_Args[1]->m_Constant >= Wide{0} &&
           integer_fits(*expr.m_Args[1]->m_Constant, dst_bits, dst_signed))) {
        return true;
      }
    } else if (expr.m_Text == "|") {
      return expr_is_nonneg(*expr.m_Args[0]) && expr_is_nonneg(*expr.m_Args[1]) &&
             expr_fits_integer(*expr.m_Args[0], dst_bits, dst_signed,
                               depth + 1) &&
             expr_fits_integer(*expr.m_Args[1], dst_bits, dst_signed, depth + 1);
    } else if (expr.m_Text == ">>") {
      const Type& lhs = expr.m_Args[0]->m_Type;
      if (lhs.Integer() && !lhs.SignedInt() && lhs.Bits() > 0 &&
          expr.m_Args[1]->m_Constant && *expr.m_Args[1]->m_Constant >= Wide{0}) {
        const int src_bits = lhs.Bits();
        const int sh = (*expr.m_Args[1]->m_Constant >= Wide{src_bits})
                           ? src_bits
                           : static_cast<int>(*expr.m_Args[1]->m_Constant);
        const int rem = src_bits - sh;
        return dst_signed ? (rem < dst_bits) : (rem <= dst_bits);
      }
    } else if (expr.m_Text == "%") {
      const Type& lhs = expr.m_Args[0]->m_Type;
      if (lhs.Integer() && !lhs.SignedInt() && expr.m_Args[1]->m_Constant &&
          *expr.m_Args[1]->m_Constant > Wide{0}) {
        return integer_fits(*expr.m_Args[1]->m_Constant - Wide{1}, dst_bits,
                            dst_signed);
      }
    }
  }
  if (depth > 0 && expr.m_Type.Integer()) {
    const bool src_signed = expr.m_Type.SignedInt();
    const int src_bits = expr.m_Type.Bits();
    if (src_bits > 0 && ((src_signed == dst_signed && src_bits <= dst_bits) ||
                         (!src_signed && dst_signed && src_bits < dst_bits))) {
      return true;
    }
  }
  return false;
}

void IntegerInterval::narrow(const Expr& test, bool truth, int symbol,
                             int depth) {
  if (depth >= 16 || test.m_Kind != Expr::Kind::Binary || test.m_Args.size() != 2) {
    return;
  }
  const Expr* name = test.m_Args[0].Get();
  const Expr* limit = test.m_Args[1].Get();
  std::string_view op = test.m_Text;
  if (op == (truth ? "&&" : "||")) {
    narrow(*name, truth, symbol, depth + 1);
    narrow(*limit, truth, symbol, depth + 1);
    return;
  }
  const bool reversed = static_cast<bool>(name->m_Constant);
  if (reversed) {
    std::swap(name, limit);
  }
  if (name->m_Kind != Expr::Kind::Name || name->m_Symbol != symbol || !limit->m_Constant ||
      !limit->m_Type.Integer() || !name->m_Type.Integer() ||
      !integer_fits(*limit->m_Constant, name->m_Type.Bits(),
                    name->m_Type.SignedInt())) {
    return;
  }
  const Wide value = *limit->m_Constant;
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
  if (e->m_Kind == Expr::Kind::Name && e->m_Constant) {
    return e->m_Type.Integer();
  }
  if (!e->m_LinkName.Empty()) {
    return false;
  }
  if (e->m_Kind == Expr::Kind::Name || e->m_Constant) {
    return e->m_Type.Integer();
  }
  if (e->m_Kind == Expr::Kind::Cast && e->m_Type.Integer() && e->m_Args.size() == 1) {
    return plain_guard(e->m_Args.front().Get(), depth + 1);
  }
  if (e->m_Kind != Expr::Kind::Binary || e->m_Args.size() != 2) {
    return false;
  }
  const std::string_view op = e->m_Text;
  // Built-in integer arithmetic can share a condition with a proven bound.
  // IntegerInterval only infers facts from direct name/literal comparisons.
  return (op == "||" || op == "&&" || op == "<" || op == "<=" || op == ">" ||
          op == ">=" || op == "==" || op == "!=" ||
          (e->m_Type.Integer() &&
           (op == "+" || op == "-" || op == "*" || op == "/" || op == "%"))) &&
         plain_guard(e->m_Args[0].Get(), depth + 1) &&
         plain_guard(e->m_Args[1].Get(), depth + 1);
}

bool immutable_guard(const Expr& test) {
  if (test.m_Kind == Expr::Kind::Name && !test.m_Constant) {
    return !test.m_MutablePlace && test.m_Symbol >= 0;
  }
  return test.m_Constant ||
         std::all_of(test.m_Args.begin(), test.m_Args.end(),
                     [](const auto& arg) { return arg && immutable_guard(*arg); });
}

bool RangeBounds::read(const Stmt& range) {
  if (!range.m_RangeFor || range.m_Statements.size() < 3) {
    return false;
  }
  const auto& loop = *range.m_Statements.back();
  const auto* test = loop.m_Condition.Get();
  // Inclusive ranges stop via a synthetic flag before the last increment.
  if (test && test->m_Kind == Expr::Kind::Binary && test->m_Text == "&&" &&
      test->m_Args.size() == 2) {
    test = test->m_Args[1].Get();
  }
  if (loop.m_Kind != Stmt::Kind::For || !loop.m_Body || loop.m_Body->m_Statements.empty() ||
      !test || test->m_Kind != Expr::Kind::Binary ||
      (test->m_Text != "<" && test->m_Text != "<=") || test->m_Args.size() != 2 ||
      test->m_Args[0]->m_Kind != Expr::Kind::Name || test->m_Args[1]->m_Kind != Expr::Kind::Name ||
      !test->m_LinkName.Empty()) {
    return false;
  }
  const auto& binding = *loop.m_Body->m_Statements.front();
  if (binding.m_Kind != Stmt::Kind::Binding || binding.m_MutableBinding ||
      binding.m_Symbol < 0 || !binding.m_Type.Integer() || !binding.m_Expr ||
      binding.m_Expr->m_Kind != Expr::Kind::Name ||
      binding.m_Expr->m_Symbol != test->m_Args[0]->m_Symbol) {
    return false;
  }
  symbol = binding.m_Symbol;
  inclusive = test->m_Text == "<=";
  for (size_t i = 0; i < 2; ++i) {
    const auto& bound = *range.m_Statements[i];
    if (bound.m_Kind != Stmt::Kind::Binding || !bound.m_Expr || !bound.m_Expr->m_Constant ||
        bound.m_Type != binding.m_Type || !bound.m_Expr->m_Type.Integer()) {
      continue;
    }
    if (bound.m_Symbol == test->m_Args[0]->m_Symbol) {
      lower = bound.m_Expr.Get();
    } else if (bound.m_Symbol == test->m_Args[1]->m_Symbol) {
      upper = bound.m_Expr.Get();
    }
  }
  return lower || upper;
}

void IntegerGuards::add(const Expr& condition, bool truth) {
  // IntegerInterval represents one contiguous range. Excluding one value
  // or taking a disjunction provides no interval refinement. In particular,
  // failed equality tests in a dispatch chain must not crowd out inner bounds.
  const std::string_view op = condition.m_Text;
  if (condition.m_Kind != Expr::Kind::Binary || op == (truth ? "!=" : "==") ||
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
  if ((!ranges && size == 0) || value.m_Kind != Expr::Kind::Name || value.m_Symbol < 0 ||
      !value.m_Type.Integer() || !dst.Integer()) {
    return false;
  }
  const int width = value.m_Type.Bits();
  if (width < 1 || width > 128) {
    return false;
  }
  const bool sign = value.m_Type.SignedInt();
  const Wide boundary = Wide{1} << (width - (sign ? 1 : 0));
  IntegerInterval interval{sign ? -boundary : Wide{0}, boundary - 1};
  for (auto* range = ranges; range; range = range->outer) {
    if (range->symbol != value.m_Symbol) {
      continue;
    }
    if (range->lower) {
      interval.low = *range->lower->m_Constant;
    }
    if (range->upper) {
      interval.high = *range->upper->m_Constant - (range->inclusive ? 0 : 1);
    }
    break;
  }
  for (size_t i = 0; i < size; ++i) {
    interval.narrow(*predicates[i].condition, predicates[i].truth,
                    value.m_Symbol);
  }
  return interval.low <= interval.high &&
         integer_fits(interval.low, dst.Bits(), dst.SignedInt()) &&
         integer_fits(interval.high, dst.Bits(), dst.SignedInt());
}

}  // namespace Agni
