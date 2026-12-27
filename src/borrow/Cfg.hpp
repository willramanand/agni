#pragma once

// Per-function control-flow graph over the checked AST
// (history.md#r4-foundations R4a a3, D104): blocks of pointers into the
// existing statements and expressions, no new IR. borrow/ssa.h computes
// liveness over it; the borrow checker prunes at its record points (sp3, D155).

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "model/Ast.hpp"
#include "model/Type.hpp"

namespace Agni::BorrowCfg
{

// A generic body is checked once for every instance: true when a value of `t`
// may run a destructor in some instance (moved from borrowing.cpp; DF.3b K20
// dropck shares it).
auto MayNeedCleanup(const Type& t) -> bool;

// One step of a block, in evaluation order.
struct Instruction
{
    enum class Kind : uint8_t
    {
        Evaluate, // `expr` finished: record point of `expr`, then uses `symbol`
                  // (if >= 0)
        Kill,     // `symbol` is (re)defined here
        Before,   // record point before `stmt`
        After,    // record point after `stmt`
        Arm       // record point of `arm` (after its bindings), which it defines
    } m_Kind = Kind::Evaluate;
    int m_Symbol = -1;
    Expr* m_Expr = nullptr;
    Stmt* m_Stmt = nullptr;
    MatchArm* m_Arm = nullptr;
};

struct Block
{
    uint32_t m_InstrBegin = 0, m_InstrCount = 0;
    uint32_t m_SuccBegin = 0, m_SuccCount = 0;
    uint32_t m_PredBegin = 0, m_PredCount = 0;
    bool m_LoopHead = false;
};

// Block 0 = entry, block 1 = the function exit (every `return` and `try`
// failure edge). Code after a jump lands in a block with no predecessors, which
// still flows into the code that follows it, so its sets equal the syntactic
// ones (the forward pass never reaches it).
struct Graph
{
    std::vector<Block> m_Blocks;
    std::vector<Instruction> m_Instructions;
    std::vector<uint32_t> m_Successors;
    std::vector<uint32_t> m_Predecessors;
    // A (D186), sorted, unique: every local a loan path can start at (place
    // roots under `&` through Member / Index / Dereference, every
    // Expr::Kind::Temporary, borrowed `if let` / `match` scrutinee roots). Loan-path
    // reads only reach these.
    std::vector<int> m_Addressed;
    // DF.3b slice 7 (D769): per borrow-carrying local, the borrow-carrying locals
    // it may refer to (`let rr = &r`); a use of the local is also a use of each
    // (indexed by symbol).
    std::vector<uint32_t> m_ReferentOffsets;
    std::vector<uint32_t> m_ReferentCounts;
    std::vector<int> m_ReferentData;

    [[nodiscard]]
    auto BlockInstructions(uint32_t b) const noexcept -> std::span<const Instruction>
    {
        const auto& blk = m_Blocks[b];
        return {m_Instructions.data() + blk.m_InstrBegin, blk.m_InstrCount};
    }
    [[nodiscard]]
    auto BlockSuccessors(uint32_t b) const noexcept -> std::span<const uint32_t>
    {
        const auto& blk = m_Blocks[b];
        return {m_Successors.data() + blk.m_SuccBegin, blk.m_SuccCount};
    }
    [[nodiscard]]
    auto BlockPredecessors(uint32_t b) const noexcept -> std::span<const uint32_t>
    {
        const auto& blk = m_Blocks[b];
        return {m_Predecessors.data() + blk.m_PredBegin, blk.m_PredCount};
    }
    [[nodiscard]]
    auto SymbolReferents(size_t sym) const noexcept -> std::span<const int>
    {
        if (sym >= m_ReferentCounts.size())
        {
            return {};
        }
        return {m_ReferentData.data() + m_ReferentOffsets[sym], m_ReferentCounts[sym]};
    }
    void Clear() noexcept
    {
        m_Blocks.clear();
        m_Instructions.clear();
        m_Successors.clear();
        m_Predecessors.clear();
        m_Addressed.clear();
        m_ReferentOffsets.clear();
        m_ReferentCounts.clear();
        m_ReferentData.clear();
    }
};

void BuildInto(Stmt& body, Graph& out);
auto Build(Stmt& body) -> Graph;

// D769: the local a place chain (Name through Member / Dereference / Index)
// starts at, or -1. A chain rooted at rr also uses rr's referents
// (Graph::referents) where it is evaluated.
auto ChainRoot(const Expr& e) -> int;

// Forward graph of the loan pass (history.md#r4-foundations R4a a4, D105):
// statement-granular, since expressions hold no loops (their `match` arms and
// `try` exits stay inside the transfer). Each block runs its steps in order,
// then its branch decides which successors get a state.
struct Step
{
    enum class Kind : uint8_t
    {
        Enter,        // `stmt` starts: one work unit, prune at its Before point
        Simple,       // `stmt` is a binding / assignment / expression / discard / defer
        Close,        // scope `level` ends: drops scopes[scope][0, count) and checks
                      // their loans
        Prune,        // a compound `stmt` joined: prune at its After point
        ClearHeld,    // a jump or back edge drops the temporaries' loans
        LoopExit,     // FR-646: break / continue from a value match leaving arm
        ArmExpr,      // a `match` statement arm without a block: evaluate arm->expr
        ArmGuard,     // L8 (D649): a `match` statement arm's guard, after its bindings
        Return,       // `stmt` returns: no successor
        ReturnEval,   // L7.7: evaluate return value before running active `defer`s
        ReturnFinish, // L7.7: finish return after closing scopes and `defer`s
        End           // the body falls off its end: results must be handled
    } m_Kind = Kind::Enter;
    int m_Level = 0; // scope level the step runs at
    const Stmt* m_Stmt = nullptr;
    const MatchArm* m_Arm = nullptr;
    uint32_t m_Scope = 0, m_Count = 0;
};

struct ForwardBlock
{
    enum class Branch : uint8_t
    {
        Goto, // every successor gets the block's state
        If,   // `stmt` If / IfLet: successors {yes, no}
        Loop, // `stmt` While / For head: successors {body} or {body, exit}
        Match // `stmt` Match: one successor per arm, in arm order
    } m_Branch = Branch::Goto;
    bool m_LoopHead = false;
    // An incoming edge is the predecessor and the index of this block in its
    // successors, so the join reads the predecessor's output slot directly (a
    // wide `match` block has one successor per arm: scanning them per arm would
    // be quadratic).
    struct Edge
    {
        uint32_t m_From, m_Index;
    };
    uint32_t m_StepBegin = 0, m_StepCount = 0;
    uint32_t m_SuccBegin = 0, m_SuccCount = 0;
    uint32_t m_PredBegin = 0, m_PredCount = 0;
    int m_Level = 0;
    const Stmt* m_Stmt = nullptr;
};

// Block 0 = entry. `scopes` = symbols declared per scope instance, append-only:
// a Close step names a prefix, so a jump closes only what is declared before
// it.
struct Forward
{
    std::vector<ForwardBlock> m_Blocks;
    std::vector<Step> m_Steps;
    std::vector<uint32_t> m_Successors;
    std::vector<ForwardBlock::Edge> m_Predecessors;
    std::vector<uint32_t> m_ScopeOffsets;
    std::vector<uint32_t> m_ScopeCounts;
    std::vector<int> m_ScopeData;

    [[nodiscard]]
    auto BlockSteps(uint32_t b) const noexcept -> std::span<const Step>
    {
        const auto& blk = m_Blocks[b];
        return {m_Steps.data() + blk.m_StepBegin, blk.m_StepCount};
    }
    [[nodiscard]]
    auto BlockSuccessors(uint32_t b) const noexcept -> std::span<const uint32_t>
    {
        const auto& blk = m_Blocks[b];
        return {m_Successors.data() + blk.m_SuccBegin, blk.m_SuccCount};
    }
    [[nodiscard]]
    auto BlockPredecessors(uint32_t b) const noexcept -> std::span<const ForwardBlock::Edge>
    {
        const auto& blk = m_Blocks[b];
        return {m_Predecessors.data() + blk.m_PredBegin, blk.m_PredCount};
    }
    [[nodiscard]]
    auto ScopeSymbols(uint32_t scope) const noexcept -> std::span<const int>
    {
        if (scope >= m_ScopeOffsets.size())
        {
            return {};
        }
        return {m_ScopeData.data() + m_ScopeOffsets[scope], m_ScopeCounts[scope]};
    }
    void Clear() noexcept
    {
        m_Blocks.clear();
        m_Steps.clear();
        m_Successors.clear();
        m_Predecessors.clear();
        m_ScopeOffsets.clear();
        m_ScopeCounts.clear();
        m_ScopeData.clear();
    }
};

// `body` = the function body block (scope 0, no Enter step of its own).
void BuildForwardInto(const Stmt& body, Forward& out);
auto BuildForward(const Stmt& body) -> Forward;

// Reverse postorder of the blocks reachable from block 0, the last successor
// searched first, so a loop body ranks before the code after the loop.
// Unreachable blocks rank UINT32_MAX.
auto ForwardRank(const Forward& graph) -> std::vector<uint32_t>;

} // namespace Agni::BorrowCfg
