#include "lint/IntegerBounds.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

#include "model/Ast.hpp"
#include "model/Type.hpp"

namespace Agni
{

namespace
{
using UnsignedWide = unsigned _BitInt(256);

auto WidePow2(int shift) -> Wide
{
    return static_cast<Wide>(UnsignedWide{1} << static_cast<unsigned>(shift));
}
} // namespace

auto IntegerFits(Wide value, int bits, bool isSigned) -> bool
{
    if (bits <= 0 || bits > 128)
    {
        return false;
    }
    if (!isSigned)
    {
        if (value < Wide{0})
        {
            return false;
        }
        const Wide k_MaxU = WidePow2(bits) - Wide{1};
        return value <= k_MaxU;
    }
    const Wide k_Half = WidePow2(bits - 1);
    return value >= -k_Half && value <= k_Half - Wide{1};
}

auto IsStdMathIntClamp(const Expr& expr) -> bool
{
    if ((expr.m_Kind != Expr::Kind::Call && expr.m_Kind != Expr::Kind::MethodCall) || !expr.m_Type.Integer() ||
        expr.m_Args.size() != 3 || !expr.m_Args[0] || !expr.m_Args[1] || !expr.m_Args[2])
    {
        return false;
    }
    const std::string_view k_TypeName = expr.m_Type.m_Name.Str();
    const std::string k_ExpectedLink = "agni_fn_std.math$" + std::string(k_TypeName) + ".clamp";
    if (expr.m_LinkName == k_ExpectedLink)
    {
        return true;
    }
    if (!expr.m_LinkName.Empty())
    {
        return false;
    }
    return expr.m_Text == "clamp" || expr.m_Text == (std::string(k_TypeName) + ".clamp") ||
           expr.m_Text.ends_with("." + std::string(k_TypeName) + ".clamp");
}

auto ExprIsNonneg(const Expr& expr, int depth) -> bool
{
    if (depth > 16)
    {
        return false;
    }
    if (expr.m_Constant)
    {
        return *expr.m_Constant >= Wide{0};
    }
    if (expr.m_Type.Integer() && !expr.m_Type.SignedInt())
    {
        return true;
    }
    if (IsStdMathIntClamp(expr) && expr.m_Args[1]->m_Constant && expr.m_Args[2]->m_Constant &&
        *expr.m_Args[1]->m_Constant >= Wide{0} && *expr.m_Args[1]->m_Constant <= *expr.m_Args[2]->m_Constant)
    {
        return true;
    }
    if (expr.m_Kind == Expr::Kind::Cast && expr.m_Args.size() == 1 && expr.m_Args[0])
    {
        const Type& inner = expr.m_Args[0]->m_Type;
        if (inner.Integer() && !inner.SignedInt() && expr.m_Type.Integer() && expr.m_Type.Bits() > inner.Bits())
        {
            return true;
        }
    }
    if (expr.m_Kind == Expr::Kind::Binary && expr.m_Args.size() == 2 && expr.m_Args[0] && expr.m_Args[1])
    {
        if (expr.m_Text == "&")
        {
            return (expr.m_Args[0]->m_Constant && *expr.m_Args[0]->m_Constant >= Wide{0}) ||
                   (expr.m_Args[1]->m_Constant && *expr.m_Args[1]->m_Constant >= Wide{0});
        }
        if (expr.m_Text == "|")
        {
            return ExprIsNonneg(*expr.m_Args[0], depth + 1) && ExprIsNonneg(*expr.m_Args[1], depth + 1);
        }
    }
    return false;
}

// Bound nonnegative arithmetic against the target before doing it. This
// catches byte/digit assembly and bit offsets without assuming wrapping
// arithmetic or evaluating an unbounded product in Wide.
auto UnsignedLimit(const Expr& e, Wide cap, int depth) -> std::optional<Wide>
{
    if (depth > 16 || !e.m_Type.Integer() || e.m_Type.SignedInt())
    {
        return std::nullopt;
    }
    if (e.m_Constant)
    {
        return *e.m_Constant >= 0 && *e.m_Constant <= cap ? std::optional<Wide>{*e.m_Constant} : std::nullopt;
    }
    if (e.m_Kind != Expr::Kind::Binary || !e.m_LinkName.Empty() || e.m_Args.size() != 2)
    {
        return std::nullopt;
    }
    const auto& right = *e.m_Args[1];
    if (right.m_Constant && *right.m_Constant >= 0 && (e.m_Text == "%" || e.m_Text == "&"))
    {
        const Wide k_Bound = *right.m_Constant - (e.m_Text == "%" ? 1 : 0);
        if (k_Bound >= 0 && k_Bound <= cap)
        {
            return k_Bound;
        }
    }
    if (e.m_Text == "+" || e.m_Text == "*")
    {
        const auto k_Lhs = UnsignedLimit(*e.m_Args[0], cap, depth + 1);
        const auto k_Rhs = UnsignedLimit(right, cap, depth + 1);
        if (k_Lhs && k_Rhs)
        {
            if (e.m_Text == "+" && *k_Lhs <= cap - *k_Rhs)
            {
                return *k_Lhs + *k_Rhs;
            }
            if (e.m_Text == "*" && (*k_Rhs == 0 || *k_Lhs <= cap / *k_Rhs))
            {
                return *k_Lhs * *k_Rhs;
            }
        }
    }
    return std::nullopt;
}

auto ExprFitsInteger(const Expr& expr, int dstBits, bool dstSigned, int depth) -> bool
{
    if (depth > 16 || dstBits <= 0 || dstBits > 128)
    {
        return false;
    }
    if (expr.m_Constant)
    {
        return IntegerFits(*expr.m_Constant, dstBits, dstSigned);
    }
    if (expr.m_Kind == Expr::Kind::Binary && (expr.m_Text == "+" || expr.m_Text == "*") &&
        UnsignedLimit(expr, WidePow2(dstBits - (dstSigned ? 1 : 0)) - 1, depth))
    {
        return true;
    }
    if (expr.m_Kind == Expr::Kind::Cast && expr.m_Args.size() == 1 && expr.m_Args[0])
    {
        const Type& inner = expr.m_Args[0]->m_Type;
        if (inner.Integer() && expr.m_Type.Integer() && expr.m_Type.Bits() >= inner.Bits() &&
            (inner.SignedInt() == expr.m_Type.SignedInt() || (!inner.SignedInt() && expr.m_Type.Bits() > inner.Bits())))
        {
            if (ExprFitsInteger(*expr.m_Args[0], dstBits, dstSigned, depth + 1))
            {
                return true;
            }
        }
    }
    if (IsStdMathIntClamp(expr) && expr.m_Args[1]->m_Constant && expr.m_Args[2]->m_Constant &&
        *expr.m_Args[1]->m_Constant <= *expr.m_Args[2]->m_Constant &&
        IntegerFits(*expr.m_Args[1]->m_Constant, dstBits, dstSigned) &&
        IntegerFits(*expr.m_Args[2]->m_Constant, dstBits, dstSigned))
    {
        return true;
    }
    if (expr.m_Kind == Expr::Kind::Binary && expr.m_Args.size() == 2 && expr.m_Args[0] && expr.m_Args[1])
    {
        if (expr.m_Text == "&")
        {
            if ((expr.m_Args[0]->m_Constant && *expr.m_Args[0]->m_Constant >= Wide{0} &&
                 IntegerFits(*expr.m_Args[0]->m_Constant, dstBits, dstSigned)) ||
                (expr.m_Args[1]->m_Constant && *expr.m_Args[1]->m_Constant >= Wide{0} &&
                 IntegerFits(*expr.m_Args[1]->m_Constant, dstBits, dstSigned)))
            {
                return true;
            }
        }
        else if (expr.m_Text == "|")
        {
            return ExprIsNonneg(*expr.m_Args[0]) && ExprIsNonneg(*expr.m_Args[1]) &&
                   ExprFitsInteger(*expr.m_Args[0], dstBits, dstSigned, depth + 1) &&
                   ExprFitsInteger(*expr.m_Args[1], dstBits, dstSigned, depth + 1);
        }
        else if (expr.m_Text == ">>")
        {
            const Type& lhs = expr.m_Args[0]->m_Type;
            if (lhs.Integer() && !lhs.SignedInt() && lhs.Bits() > 0 && expr.m_Args[1]->m_Constant &&
                *expr.m_Args[1]->m_Constant >= Wide{0})
            {
                const int k_SrcBits = lhs.Bits();
                const int k_Sh = (*expr.m_Args[1]->m_Constant >= Wide{k_SrcBits})
                                     ? k_SrcBits
                                     : static_cast<int>(*expr.m_Args[1]->m_Constant);
                const int k_Rem = k_SrcBits - k_Sh;
                return dstSigned ? (k_Rem < dstBits) : (k_Rem <= dstBits);
            }
        }
        else if (expr.m_Text == "%")
        {
            const Type& lhs = expr.m_Args[0]->m_Type;
            if (lhs.Integer() && !lhs.SignedInt() && expr.m_Args[1]->m_Constant &&
                *expr.m_Args[1]->m_Constant > Wide{0})
            {
                return IntegerFits(*expr.m_Args[1]->m_Constant - Wide{1}, dstBits, dstSigned);
            }
        }
    }
    if (depth > 0 && expr.m_Type.Integer())
    {
        const bool k_SrcSigned = expr.m_Type.SignedInt();
        const int k_SrcBits = expr.m_Type.Bits();
        if (k_SrcBits > 0 &&
            ((k_SrcSigned == dstSigned && k_SrcBits <= dstBits) || (!k_SrcSigned && dstSigned && k_SrcBits < dstBits)))
        {
            return true;
        }
    }
    return false;
}

void IntegerInterval::Narrow(const Expr& test, bool truth, int symbol, int depth)
{
    if (depth >= 16 || test.m_Kind != Expr::Kind::Binary || test.m_Args.size() != 2)
    {
        return;
    }
    const Expr* name = test.m_Args[0].Get();
    const Expr* limit = test.m_Args[1].Get();
    const std::string_view k_Op = test.m_Text;
    if (k_Op == (truth ? "&&" : "||"))
    {
        Narrow(*name, truth, symbol, depth + 1);
        Narrow(*limit, truth, symbol, depth + 1);
        return;
    }
    const bool k_Reversed = static_cast<bool>(name->m_Constant);
    if (k_Reversed)
    {
        std::swap(name, limit);
    }
    if (name->m_Kind != Expr::Kind::Name || name->m_Symbol != symbol || !limit->m_Constant ||
        !limit->m_Type.Integer() || !name->m_Type.Integer() ||
        !IntegerFits(*limit->m_Constant, name->m_Type.Bits(), name->m_Type.SignedInt()))
    {
        return;
    }
    const Wide k_Value = *limit->m_Constant;
    if ((k_Op == "==" && truth) || (k_Op == "!=" && !truth))
    {
        m_Low = std::max(m_Low, k_Value);
        m_High = std::min(m_High, k_Value);
    }
    else if (k_Op == "<" || k_Op == "<=" || k_Op == ">" || k_Op == ">=")
    {
        const bool k_Less = (k_Op.front() == '<') != k_Reversed;
        const bool k_Strict = (k_Op.size() == 1) == truth;
        if (k_Less == truth)
        {
            m_High = std::min(m_High, k_Value - (k_Strict ? 1 : 0));
        }
        else
        {
            m_Low = std::max(m_Low, k_Value + (k_Strict ? 1 : 0));
        }
    }
}

auto PlainGuard(const Expr* e, int depth) -> bool
{
    if (!e || depth >= 16)
    {
        return false;
    }
    // A resolved scalar constant can carry a link name. Its checked value
    // is as precise as a literal. Still exclude overloaded operators.
    if (e->m_Kind == Expr::Kind::Name && e->m_Constant)
    {
        return e->m_Type.Integer();
    }
    if (!e->m_LinkName.Empty())
    {
        return false;
    }
    if (e->m_Kind == Expr::Kind::Name || e->m_Constant)
    {
        return e->m_Type.Integer();
    }
    if (e->m_Kind == Expr::Kind::Cast && e->m_Type.Integer() && e->m_Args.size() == 1)
    {
        return PlainGuard(e->m_Args.front().Get(), depth + 1);
    }
    if (e->m_Kind != Expr::Kind::Binary || e->m_Args.size() != 2)
    {
        return false;
    }
    const std::string_view k_Op = e->m_Text;
    // Built-in integer arithmetic can share a condition with a proven bound.
    // IntegerInterval only infers facts from direct name/literal comparisons.
    return (k_Op == "||" || k_Op == "&&" || k_Op == "<" || k_Op == "<=" || k_Op == ">" || k_Op == ">=" ||
            k_Op == "==" || k_Op == "!=" ||
            (e->m_Type.Integer() && (k_Op == "+" || k_Op == "-" || k_Op == "*" || k_Op == "/" || k_Op == "%"))) &&
           PlainGuard(e->m_Args[0].Get(), depth + 1) && PlainGuard(e->m_Args[1].Get(), depth + 1);
}

auto ImmutableGuard(const Expr& test) -> bool
{
    if (test.m_Kind == Expr::Kind::Name && !test.m_Constant)
    {
        return !test.m_MutablePlace && test.m_Symbol >= 0;
    }
    return test.m_Constant || std::all_of(test.m_Args.begin(), test.m_Args.end(),
                                          [](const auto& arg)
                                          {
                                              return arg && ImmutableGuard(*arg);
                                          });
}

auto RangeBounds::Read(const Stmt& range) -> bool
{
    if (!range.m_RangeFor || range.m_Statements.size() < 3)
    {
        return false;
    }
    const auto& loop = *range.m_Statements.back();
    const auto* test = loop.m_Condition.Get();
    // Inclusive ranges stop via a synthetic flag before the last increment.
    if (test && test->m_Kind == Expr::Kind::Binary && test->m_Text == "&&" && test->m_Args.size() == 2)
    {
        test = test->m_Args[1].Get();
    }
    if (loop.m_Kind != Stmt::Kind::For || !loop.m_Body || loop.m_Body->m_Statements.empty() || !test ||
        test->m_Kind != Expr::Kind::Binary || (test->m_Text != "<" && test->m_Text != "<=") ||
        test->m_Args.size() != 2 || test->m_Args[0]->m_Kind != Expr::Kind::Name ||
        test->m_Args[1]->m_Kind != Expr::Kind::Name || !test->m_LinkName.Empty())
    {
        return false;
    }
    const auto& binding = *loop.m_Body->m_Statements.front();
    if (binding.m_Kind != Stmt::Kind::Binding || binding.m_MutableBinding || binding.m_Symbol < 0 ||
        !binding.m_Type.Integer() || !binding.m_Expr || binding.m_Expr->m_Kind != Expr::Kind::Name ||
        binding.m_Expr->m_Symbol != test->m_Args[0]->m_Symbol)
    {
        return false;
    }
    m_Symbol = binding.m_Symbol;
    m_Inclusive = test->m_Text == "<=";
    for (size_t i = 0; i < 2; ++i)
    {
        const auto& bound = *range.m_Statements[i];
        if (bound.m_Kind != Stmt::Kind::Binding || !bound.m_Expr || !bound.m_Expr->m_Constant ||
            bound.m_Type != binding.m_Type || !bound.m_Expr->m_Type.Integer())
        {
            continue;
        }
        if (bound.m_Symbol == test->m_Args[0]->m_Symbol)
        {
            m_Lower = bound.m_Expr.Get();
        }
        else if (bound.m_Symbol == test->m_Args[1]->m_Symbol)
        {
            m_Upper = bound.m_Expr.Get();
        }
    }
    return m_Lower || m_Upper;
}

void IntegerGuards::Add(const Expr& condition, bool truth)
{
    // IntegerInterval represents one contiguous range. Excluding one value
    // or taking a disjunction provides no interval refinement. In particular,
    // failed equality tests in a dispatch chain must not crowd out inner bounds.
    const std::string_view k_Op = condition.m_Text;
    if (condition.m_Kind != Expr::Kind::Binary || k_Op == (truth ? "!=" : "==") || k_Op == (truth ? "||" : "&&"))
    {
        return;
    }
    if (m_Size < m_Predicates.size())
    {
        m_Predicates[m_Size++] = {&condition, truth, ImmutableGuard(condition)};
    }
}

void IntegerGuards::InvalidateWritable()
{
    size_t kept = 0;
    for (size_t i = 0; i < m_Size; ++i)
    {
        if (m_Predicates[i].m_Immutable)
        {
            m_Predicates[kept++] = m_Predicates[i];
        }
    }
    m_Size = kept;
}

auto IntegerGuards::Fits(const Expr& value, const Type& dst) const -> bool
{
    if ((!m_Ranges && m_Size == 0) || value.m_Kind != Expr::Kind::Name || value.m_Symbol < 0 ||
        !value.m_Type.Integer() || !dst.Integer())
    {
        return false;
    }
    const int k_Width = value.m_Type.Bits();
    if (k_Width < 1 || k_Width > 128)
    {
        return false;
    }
    const bool k_Sign = value.m_Type.SignedInt();
    const Wide k_Boundary = WidePow2(k_Width - (k_Sign ? 1 : 0));
    IntegerInterval interval{k_Sign ? -k_Boundary : Wide{0}, k_Boundary - 1};
    for (auto* range = m_Ranges; range; range = range->m_Outer)
    {
        if (range->m_Symbol != value.m_Symbol)
        {
            continue;
        }
        if (range->m_Lower)
        {
            interval.m_Low = *range->m_Lower->m_Constant;
        }
        if (range->m_Upper)
        {
            interval.m_High = *range->m_Upper->m_Constant - (range->m_Inclusive ? 0 : 1);
        }
        break;
    }
    for (size_t i = 0; i < m_Size; ++i)
    {
        interval.Narrow(*m_Predicates[i].m_Condition, m_Predicates[i].m_Truth, value.m_Symbol);
    }
    return interval.m_Low <= interval.m_High && IntegerFits(interval.m_Low, dst.Bits(), dst.SignedInt()) &&
           IntegerFits(interval.m_High, dst.Bits(), dst.SignedInt());
}

} // namespace Agni
