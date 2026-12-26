#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"

namespace Agni::Lowering
{

struct LoopInductionProof
{
    bool m_Valid = false;
    int m_IndexSymbol = -1;
    Type m_IndexType;
    bool m_IsUnsigned = false;
    bool m_StartsNonNegative = false;
    const Expr* m_BoundExpr = nullptr;
    int m_BoundSliceSymbol = -1;
    std::optional<uint64_t> m_BoundConstLength;
    bool m_IncrementNoOverflow = false;
    std::vector<int> m_PrimarySafeContainers;
    std::vector<int> m_GuardedSecondarySlices;
    std::string m_RejectReason;
};

[[nodiscard]]
auto AnalyzeForWhileLoop(const Stmt& loopStmt, const Function& fn) -> LoopInductionProof;

[[nodiscard]]
auto ExprReferencesSymbol(const Expr& expr, int symbol) -> bool;

[[nodiscard]]
auto IsSimpleNonEscapingLocal(const Function& fn, int symbol) -> bool;

[[nodiscard]]
auto IsImmutableLocalInFunction(const Function& fn, int symbol) -> bool;

} // namespace Agni::Lowering
