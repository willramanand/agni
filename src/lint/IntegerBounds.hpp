#pragma once

#include <array>
#include <cstddef>
#include <optional>

#include "model/WideConstant.hpp"

namespace Agni
{

struct Expr;
struct Stmt;
struct Type;

auto IntegerFits(Wide value, int bits, bool isSigned) -> bool;
auto IsStdMathIntClamp(const Expr& expr) -> bool;
auto ExprIsNonneg(const Expr& expr, int depth = 0) -> bool;
auto UnsignedLimit(const Expr& e, Wide cap, int depth) -> std::optional<Wide>;
auto ExprFitsInteger(const Expr& expr, int dstBits, bool dstSigned, int depth = 0) -> bool;

// Carry only predicates on resolved scalar locals. These facts are lint
// evidence, never instructions to elide a runtime check. Bounds use Wide so
// +/-1 at a 128-bit endpoint cannot overflow. An unknown expression leaves the
// warning.
struct IntegerInterval
{
    Wide m_Low;
    Wide m_High;

    void Narrow(const Expr& test, bool truth, int symbol, int depth = 0);
};

// A guard can establish facts only when both operands are read without calls,
// user-defined operators or stores. Dropping evidence is always conservative.
auto PlainGuard(const Expr* e, int depth = 0) -> bool;

// A fact about an immutable scalar is valid throughout its lexical scope.
// Mutable names are retained only until a possible write or escape.
auto ImmutableGuard(const Expr& test) -> bool;

// A checked range binds an immutable copy of the counter on each iteration.
// Resolve the synthetic start and stop by symbol, since literal ranges can
// evaluate the upper bound first. Never infer these bounds for a mutable copy.
struct RangeBounds
{
    const RangeBounds* m_Outer = nullptr;
    int m_Symbol = -1;
    const Expr* m_Lower = nullptr;
    const Expr* m_Upper = nullptr;
    bool m_Inclusive = false;

    auto Read(const Stmt& range) -> bool;
};

struct IntegerGuards
{
    const RangeBounds* m_Ranges = nullptr;
    struct Predicate
    {
        const Expr* m_Condition;
        bool m_Truth;
        bool m_Immutable;
    };
    // Bound both storage and inference cost even for very long chains of guards.
    std::array<Predicate, 8> m_Predicates{};
    size_t m_Size = 0;

    void Add(const Expr& condition, bool truth);
    void InvalidateWritable();
    [[nodiscard]]
    auto Fits(const Expr& value, const Type& dst) const -> bool;
};

} // namespace Agni
