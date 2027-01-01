#include "borrow/Cfg.hpp"
#include "borrow/CfgInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"

namespace Agni::BorrowCfg
{

namespace
{
// Lowers one body into the forward graph. Scope levels follow the old recursive
// walk: a block statement, an `if let` binding, a `match` arm and a loop (its
// init) each open one level, and every jump out of a level closes it on the way
// (`return` closes nothing: no successor).
class ForwardBuilder
{
public:
    explicit ForwardBuilder(Forward& graph) : m_Graph(graph)
    {
        graph.m_Blocks.resize(1);
    }
    void Body(const Stmt& st)
    {
        Open();
        for (const auto& inner : st.m_Statements)
        {
            Statement(*inner);
        }
        if (HasActiveDefers())
        {
            CloseTo(-1);
        }
        Emit({Step::Kind::End});
        Finalize();
    }

private:
    struct Loop
    {
        uint32_t m_Exit, m_Next;
        int m_Level;
    };
    struct StagedEdge
    {
        uint32_t m_From, m_To, m_Index;
    };
    struct DeferItem
    {
        bool m_IsDefer = false;
        uint32_t m_ScopeSeg = 0;
        const Stmt* m_DeferSt = nullptr;
    };
    Forward& m_Graph;
    uint32_t m_Current = 0;
    int m_Level = -1;
    std::vector<std::vector<DeferItem>> m_ScopeItems; // interleaved scope segments & defers per level
    std::vector<uint32_t> m_ScopeCounts;
    std::vector<std::pair<uint32_t, int>> m_StagedScopes;
    std::vector<std::pair<uint32_t, Step>> m_StagedSteps;
    std::vector<StagedEdge> m_StagedEdges;
    std::vector<Loop> m_Loops;
    std::vector<const Stmt*> m_ActiveDefers;

    auto NewScope() -> uint32_t
    {
        m_ScopeCounts.push_back(0);
        return static_cast<uint32_t>(m_ScopeCounts.size() - 1);
    }
    [[nodiscard]]
    auto HasActiveDefers() const -> bool
    {
        for (int i = 0; i <= m_Level; ++i)
        {
            for (const auto& item : m_ScopeItems[static_cast<size_t>(i)])
            {
                if (item.m_IsDefer &&
                    std::find(m_ActiveDefers.begin(), m_ActiveDefers.end(), item.m_DeferSt) == m_ActiveDefers.end())
                {
                    return true;
                }
            }
        }
        return false;
    }

    auto Block() -> uint32_t
    {
        m_Graph.m_Blocks.emplace_back();
        return static_cast<uint32_t>(m_Graph.m_Blocks.size() - 1);
    }
    void Edge(uint32_t from, uint32_t to)
    {
        const uint32_t k_Index = m_Graph.m_Blocks[from].m_SuccCount++;
        m_Graph.m_Blocks[to].m_PredCount++;
        m_StagedEdges.push_back({from, to, k_Index});
    }
    void Emit(Step step)
    {
        step.m_Level = m_Level;
        m_Graph.m_Blocks[m_Current].m_StepCount++;
        m_StagedSteps.emplace_back(m_Current, step);
    }
    void Open()
    {
        ++m_Level;
        m_ScopeItems.push_back({DeferItem{false, NewScope(), nullptr}});
    }
    void Declare(int symbol)
    {
        if (symbol >= 0)
        {
            if (m_ScopeItems.back().back().m_IsDefer)
            {
                m_ScopeItems.back().push_back(DeferItem{false, NewScope(), nullptr});
            }
            const uint32_t k_Scope = m_ScopeItems.back().back().m_ScopeSeg;
            m_ScopeCounts[k_Scope]++;
            m_StagedScopes.emplace_back(k_Scope, symbol);
        }
    }
    // The call temporaries `e` materializes (Expr::Kind::Temporary) live in the scope
    // that holds the statement, as a binding does, so its Close step drops them
    // (D105). Arms of a `match` expression are walked too: their payload bindings
    // close with the arm, their temporaries with this scope.
    void Temporaries(const Expr& e)
    {
        if (e.m_Kind == Expr::Kind::Integer)
        {
            return;
        }
        for (const auto& arg : e.m_Args)
        {
            Temporaries(*arg);
        }
        if (e.m_UpdateBase)
        {
            Temporaries(*e.m_UpdateBase);
        }
        for (const auto& arm : e.m_Arms)
        {
            if (arm->m_Guard)
            {
                Temporaries(*arm->m_Guard);
            }
            // RF2.d.2 (D1068): a leaving block arm of a value match (straight-line
            // statements ending in `return` / panic): its bindings and temporaries
            // join this scope. D1107: an `if` arm's statements run before its value.
            if (arm->m_Body)
            {
                for (const auto& st : arm->m_Body->m_Statements)
                {
                    if (!st)
                    {
                        continue;
                    }
                    Temporaries(st->m_Place);
                    Temporaries(st->m_Expr);
                    if (st->m_Kind == Stmt::Kind::Binding)
                    {
                        Declare(st->m_Symbol);
                    }
                }
            }
            if (arm->m_Expr)
            {
                Temporaries(*arm->m_Expr);
            }
        }
        if (e.m_Kind == Expr::Kind::Temporary)
        {
            Declare(e.m_Symbol);
        }
    }
    void Temporaries(const E& e)
    {
        if (e)
        {
            Temporaries(*e);
        }
    }
    void CloseTo(int target)
    { // closes levels (target, level], innermost first
        for (int at = m_Level; at > target; --at)
        {
            const size_t k_NItems = m_ScopeItems[static_cast<size_t>(at)].size();
            for (size_t idx = k_NItems; idx-- > 0;)
            {
                const DeferItem k_Item = m_ScopeItems[static_cast<size_t>(at)][idx];
                if (!k_Item.m_IsDefer)
                {
                    if (m_ScopeCounts[k_Item.m_ScopeSeg] > 0)
                    {
                        Step step{Step::Kind::Close};
                        step.m_Scope = k_Item.m_ScopeSeg;
                        step.m_Count = m_ScopeCounts[k_Item.m_ScopeSeg];
                        step.m_Level = at;
                        m_Graph.m_Blocks[m_Current].m_StepCount++;
                        m_StagedSteps.emplace_back(m_Current, step);
                    }
                }
                else if (k_Item.m_DeferSt && k_Item.m_DeferSt->m_Body &&
                         std::find(m_ActiveDefers.begin(), m_ActiveDefers.end(), k_Item.m_DeferSt) ==
                             m_ActiveDefers.end())
                {
                    m_ActiveDefers.push_back(k_Item.m_DeferSt);
                    Emit({Step::Kind::ClearHeld});
                    if (k_Item.m_DeferSt->m_Body->m_Kind == Stmt::Kind::Block)
                    {
                        Statement(*k_Item.m_DeferSt->m_Body);
                    }
                    else
                    {
                        Open();
                        Statement(*k_Item.m_DeferSt->m_Body);
                        Close();
                    }
                    Emit({Step::Kind::ClearHeld});
                    m_ActiveDefers.pop_back();
                }
            }
        }
    }
    void Finalize()
    {
        const size_t k_NBlocks = m_Graph.m_Blocks.size();
        uint32_t stepTotal = 0;
        uint32_t succTotal = 0;
        uint32_t predTotal = 0;
        for (size_t b = 0; b < k_NBlocks; ++b)
        {
            auto& blk = m_Graph.m_Blocks[b];
            blk.m_StepBegin = stepTotal;
            stepTotal += blk.m_StepCount;
            blk.m_SuccBegin = succTotal;
            succTotal += blk.m_SuccCount;
            blk.m_PredBegin = predTotal;
            predTotal += blk.m_PredCount;
        }
        m_Graph.m_Steps.resize(stepTotal);
        m_Graph.m_Successors.resize(succTotal);
        m_Graph.m_Predecessors.resize(predTotal);
        std::vector<uint32_t> stepCursor(k_NBlocks);
        std::vector<uint32_t> succCursor(k_NBlocks);
        std::vector<uint32_t> predCursor(k_NBlocks);
        for (size_t b = 0; b < k_NBlocks; ++b)
        {
            stepCursor[b] = m_Graph.m_Blocks[b].m_StepBegin;
            succCursor[b] = m_Graph.m_Blocks[b].m_SuccBegin;
            predCursor[b] = m_Graph.m_Blocks[b].m_PredBegin;
        }
        for (const auto& [k_B, k_Step] : m_StagedSteps)
        {
            m_Graph.m_Steps[stepCursor[k_B]++] = k_Step;
        }
        for (const auto& e : m_StagedEdges)
        {
            m_Graph.m_Successors[succCursor[e.m_From]++] = e.m_To;
            m_Graph.m_Predecessors[predCursor[e.m_To]++] = {e.m_From, e.m_Index};
        }
        const size_t k_NScopes = m_ScopeCounts.size();
        m_Graph.m_ScopeOffsets.resize(k_NScopes);
        m_Graph.m_ScopeCounts = std::move(m_ScopeCounts);
        uint32_t scopeTotal = 0;
        for (size_t s = 0; s < k_NScopes; ++s)
        {
            m_Graph.m_ScopeOffsets[s] = scopeTotal;
            scopeTotal += m_Graph.m_ScopeCounts[s];
        }
        m_Graph.m_ScopeData.resize(scopeTotal);
        std::vector<uint32_t> scopeCursor = m_Graph.m_ScopeOffsets;
        for (const auto& [k_Sc, k_Sym] : m_StagedScopes)
        {
            m_Graph.m_ScopeData[scopeCursor[k_Sc]++] = k_Sym;
        }
    }
    void Close()
    {
        CloseTo(m_Level - 1);
        m_ScopeItems.pop_back();
        --m_Level;
    }
    void Branch(ForwardBlock::Branch kind, const Stmt& st)
    {
        m_Graph.m_Blocks[m_Current].m_Branch = kind;
        m_Graph.m_Blocks[m_Current].m_Stmt = &st;
        m_Graph.m_Blocks[m_Current].m_Level = m_Level;
    }
    void Jump(uint32_t target, int targetLevel)
    {
        Emit({Step::Kind::ClearHeld});
        CloseTo(targetLevel);
        Edge(m_Current, target);
        m_Current = Block();
    }
    void Statements(const Stmt& blockStatement)
    {
        for (const auto& inner : blockStatement.m_Statements)
        {
            Statement(*inner);
        }
    }

    static auto HasEarlyExit(const Stmt& st) -> bool
    {
        if (st.m_Kind == Stmt::Kind::Defer)
        {
            return false;
        }
        if (HasEarlyExit(st.m_Place) || HasEarlyExit(st.m_Expr) || HasEarlyExit(st.m_Condition))
        {
            return true;
        }
        for (const auto& inner : st.m_Statements)
        {
            if (inner && HasEarlyExit(*inner))
            {
                return true;
            }
        }
        for (const auto* child : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment})
        {
            if (*child && HasEarlyExit(**child))
            {
                return true;
            }
        }
        return false;
    }
    static auto HasEarlyExit(const Expr& e) -> bool
    {
        if (e.m_Kind == Expr::Kind::Try || e.m_Kind == Expr::Kind::Await)
        {
            return true;
        }
        for (const auto& arg : e.m_Args)
        {
            if (arg && HasEarlyExit(*arg))
            {
                return true;
            }
        }
        if (e.m_UpdateBase && HasEarlyExit(*e.m_UpdateBase))
        {
            return true;
        }
        for (const auto& arm : e.m_Arms)
        {
            if (arm->m_Guard && HasEarlyExit(*arm->m_Guard))
            {
                return true;
            }
            if (arm->m_Body && HasEarlyExit(*arm->m_Body))
            {
                return true;
            }
            if (arm->m_Expr && HasEarlyExit(*arm->m_Expr))
            {
                return true;
            }
        }
        return false;
    }
    static auto HasEarlyExit(const E& e) -> bool
    {
        return e && HasEarlyExit(*e);
    }
    static void CollectLoopExits(const Stmt& st, std::vector<const Stmt*>& out)
    {
        if (st.m_Kind == Stmt::Kind::Break || st.m_Kind == Stmt::Kind::Continue)
        {
            out.push_back(&st);
            return;
        }
        if (st.m_Kind == Stmt::Kind::Defer || st.m_Kind == Stmt::Kind::While || st.m_Kind == Stmt::Kind::For ||
            st.m_Kind == Stmt::Kind::ConstFor)
        {
            return;
        }
        CollectLoopExits(st.m_Place, out);
        CollectLoopExits(st.m_Expr, out);
        CollectLoopExits(st.m_Condition, out);
        for (const auto& inner : st.m_Statements)
        {
            if (inner)
            {
                CollectLoopExits(*inner, out);
            }
        }
        for (const auto* child : {&st.m_Body, &st.m_Otherwise})
        {
            if (*child)
            {
                CollectLoopExits(**child, out);
            }
        }
    }
    static void CollectLoopExits(const Expr& e, std::vector<const Stmt*>& out)
    {
        for (const auto& arg : e.m_Args)
        {
            if (arg)
            {
                CollectLoopExits(*arg, out);
            }
        }
        if (e.m_UpdateBase)
        {
            CollectLoopExits(*e.m_UpdateBase, out);
        }
        for (const auto& arm : e.m_Arms)
        {
            if (arm->m_Guard)
            {
                CollectLoopExits(*arm->m_Guard, out);
            }
            if (arm->m_Body)
            {
                CollectLoopExits(*arm->m_Body, out);
            }
            if (arm->m_Expr)
            {
                CollectLoopExits(*arm->m_Expr, out);
            }
        }
    }
    static void CollectLoopExits(const E& e, std::vector<const Stmt*>& out)
    {
        if (e)
        {
            CollectLoopExits(*e, out);
        }
    }
    void LoopExitBranchEdges(uint32_t from, const std::vector<const Stmt*>& exits)
    {
        for (const Stmt* exitSt : exits)
        {
            const auto& loop = TargetLoop(m_Loops, *exitSt);
            const uint32_t k_Exit = Block();
            Edge(from, k_Exit);
            m_Current = k_Exit;
            Emit({Step::Kind::LoopExit, 0, exitSt});
            Emit({Step::Kind::ClearHeld});
            Jump(exitSt->m_Kind == Stmt::Kind::Break ? loop.m_Exit : loop.m_Next, loop.m_Level);
        }
    }
    void LoopExitExprBranches(const E& first, const E& second = E{})
    {
        if (m_Loops.empty())
        {
            return;
        }
        std::vector<const Stmt*> exits;
        CollectLoopExits(first, exits);
        CollectLoopExits(second, exits);
        if (exits.empty())
        {
            return;
        }
        const uint32_t k_From = m_Current;
        const uint32_t k_Cont = Block();
        LoopExitBranchEdges(k_From, exits);
        Edge(k_From, k_Cont);
        m_Current = k_Cont;
    }
    void LoopExitBranches(const Stmt& st)
    {
        LoopExitExprBranches(st.m_Place, st.m_Expr);
    }
    void LoopExitAppendEdges(uint32_t from, const E& expr)
    {
        if (m_Loops.empty())
        {
            return;
        }
        std::vector<const Stmt*> exits;
        CollectLoopExits(expr, exits);
        if (exits.empty())
        {
            return;
        }
        const uint32_t k_Saved = m_Current;
        LoopExitBranchEdges(from, exits);
        m_Current = k_Saved;
    }
    void TryFailureBranch()
    {
        if (!HasActiveDefers())
        {
            return;
        }
        const uint32_t k_Ok = Block();
        const uint32_t k_Err = Block();
        Edge(m_Current, k_Ok);
        Edge(m_Current, k_Err);
        m_Current = k_Err;
        Emit({Step::Kind::ClearHeld});
        CloseTo(-1);
        Emit({Step::Kind::ReturnFinish});
        m_Current = k_Ok;
    }

    void Statement(const Stmt& st)
    {
        Emit({Step::Kind::Enter, 0, &st});
        switch (st.m_Kind)
        {
        case Stmt::Kind::Block:
        {
            Open();
            Statements(st);
            const bool k_HadDefer = std::any_of(m_ScopeItems.back().begin(), m_ScopeItems.back().end(),
                                                [](const DeferItem& item)
                                                {
                                                    return item.m_IsDefer;
                                                });
            Close();
            if (k_HadDefer)
            {
                Emit({Step::Kind::Prune, 0, &st});
            }
            return;
        }
        case Stmt::Kind::Binding:
            Emit({Step::Kind::Simple, 0, &st});
            Temporaries(st.m_Expr);
            LoopExitBranches(st);
            if (HasEarlyExit(st.m_Expr))
            {
                TryFailureBranch();
            }
            Declare(st.m_Symbol);
            return;
        case Stmt::Kind::Defer:
            Emit({Step::Kind::Simple, 0, &st});
            m_ScopeItems.back().push_back(DeferItem{true, 0, &st});
            return;
        case Stmt::Kind::Assign:
        case Stmt::Kind::Expression:
        case Stmt::Kind::Discard:
            Emit({Step::Kind::Simple, 0, &st});
            Temporaries(st.m_Place);
            Temporaries(st.m_Expr);
            LoopExitBranches(st);
            if (HasEarlyExit(st.m_Place) || HasEarlyExit(st.m_Expr))
            {
                TryFailureBranch();
            }
            // H2.1d: a `never` call ends the path; no return-time obligation checks
            // run, the following code starts in a block without predecessors
            // (unreachable).
            if (st.m_Kind == Stmt::Kind::Expression && st.m_Expr->m_Kind == Expr::Kind::Call && st.m_Expr->m_Terminates)
            {
                m_Current = Block();
            }
            return;
        case Stmt::Kind::Return:
        {
            std::vector<const Stmt*> exits;
            if (!m_Loops.empty())
            {
                CollectLoopExits(st.m_Expr, exits);
            }
            if (!exits.empty())
            {
                Temporaries(st.m_Expr);
            }
            const uint32_t k_From = m_Current;
            if (HasActiveDefers())
            {
                Emit({Step::Kind::ReturnEval, 0, &st});
                if (!exits.empty())
                {
                    LoopExitExprBranches(st.m_Expr);
                }
                Emit({Step::Kind::ClearHeld});
                CloseTo(-1);
                Emit({Step::Kind::ReturnFinish, 0, &st});
            }
            else
            {
                Emit({Step::Kind::Return, 0, &st});
                if (!exits.empty())
                {
                    LoopExitBranchEdges(k_From, exits);
                }
            }
            m_Current = Block();
            return;
        }
        case Stmt::Kind::Break:
            Jump(TargetLoop(m_Loops, st).m_Exit, TargetLoop(m_Loops, st).m_Level);
            return;
        case Stmt::Kind::Continue:
            Jump(TargetLoop(m_Loops, st).m_Next, TargetLoop(m_Loops, st).m_Level);
            return;
        case Stmt::Kind::If:
        case Stmt::Kind::IfLet:
        {
            Branch(ForwardBlock::Branch::If, st);
            Temporaries(st.m_Condition);
            const uint32_t k_From = m_Current;
            const uint32_t k_Yes = Block();
            const uint32_t k_Join = Block();
            Edge(k_From, k_Yes);
            m_Current = k_Yes;
            if (HasEarlyExit(st.m_Condition))
            {
                TryFailureBranch();
            }
            if (st.m_Kind == Stmt::Kind::IfLet)
            {
                Open();
                Declare(st.m_Symbol);
                Statements(*st.m_Body);
                Close();
            }
            else
            {
                Statement(*st.m_Body);
            }
            Edge(m_Current, k_Join);
            if (st.m_Otherwise)
            {
                m_Current = Block();
                Edge(k_From, m_Current);
                Statement(*st.m_Otherwise);
                Edge(m_Current, k_Join);
            }
            else
            {
                Edge(k_From, k_Join);
            }
            LoopExitAppendEdges(k_From, st.m_Condition);
            m_Current = k_Join;
            Emit({Step::Kind::Prune, 0, &st});
            return;
        }
        case Stmt::Kind::Match:
        {
            Branch(ForwardBlock::Branch::Match, st);
            Temporaries(*st.m_Expr->m_Args[0]);
            const uint32_t k_From = m_Current;
            const uint32_t k_Join = Block();
            for (const auto& arm : st.m_Expr->m_Arms)
            {
                m_Current = Block();
                Edge(k_From, m_Current);
                Open();
                for (const int k_Symbol : arm->m_Symbols)
                {
                    Declare(k_Symbol);
                }
                if (arm->m_Guard)
                {
                    Step guard{Step::Kind::ArmGuard};
                    guard.m_Arm = arm.Get();
                    Emit(guard);
                    Temporaries(*arm->m_Guard);
                    LoopExitExprBranches(arm->m_Guard);
                    if (HasEarlyExit(*arm->m_Guard))
                    {
                        TryFailureBranch();
                    }
                }
                if (arm->m_Body)
                {
                    Statements(*arm->m_Body);
                }
                else
                {
                    Step step{Step::Kind::ArmExpr};
                    step.m_Arm = arm.Get();
                    Emit(step);
                    Temporaries(*arm->m_Expr);
                    LoopExitExprBranches(arm->m_Expr);
                    if (HasEarlyExit(*arm->m_Expr))
                    {
                        TryFailureBranch();
                    }
                }
                Close();
                Edge(m_Current, k_Join);
            }
            if (HasEarlyExit(*st.m_Expr->m_Args[0]) && HasActiveDefers())
            {
                // CR-018: scrutinee failure happens before arm feasibility; keep its
                // exit independent of any first arm (at edge index m_Arms.size()).
                const uint32_t k_Err = Block();
                Edge(k_From, k_Err);
                m_Current = k_Err;
                Emit({Step::Kind::ClearHeld});
                CloseTo(-1);
                Emit({Step::Kind::ReturnFinish});
            }
            LoopExitAppendEdges(k_From, st.m_Expr->m_Args[0]);
            m_Current = k_Join;
            Emit({Step::Kind::Prune, 0, &st});
            return;
        }
        case Stmt::Kind::While:
        case Stmt::Kind::For:
        {
            Open();
            if (st.m_Init)
            {
                Statement(*st.m_Init);
            }
            const uint32_t k_Head = Block();
            Edge(m_Current, k_Head);
            m_Current = k_Head;
            m_Graph.m_Blocks[k_Head].m_LoopHead = true;
            Branch(ForwardBlock::Branch::Loop, st);
            Temporaries(st.m_Condition);
            const uint32_t k_Body = Block();
            const uint32_t k_Exit = Block();
            const uint32_t k_Next = st.m_Increment ? Block() : k_Head;
            Edge(k_Head, k_Body);
            const auto& condition = st.m_Condition;
            if (condition && (!condition->m_Constant || !*condition->m_Constant))
            {
                Edge(k_Head, k_Exit);
            }
            LoopExitAppendEdges(k_Head, st.m_Condition);
            m_Loops.push_back({k_Exit, k_Next, m_Level});
            m_Current = k_Body;
            if (HasEarlyExit(st.m_Condition))
            {
                TryFailureBranch();
            }
            Statement(*st.m_Body);
            Emit({Step::Kind::ClearHeld});
            Edge(m_Current, k_Next);
            if (st.m_Increment)
            {
                m_Current = k_Next;
                Statement(*st.m_Increment);
                Emit({Step::Kind::ClearHeld});
                Edge(m_Current, k_Head);
            }
            m_Loops.pop_back();
            m_Current = k_Exit;
            Close();
            Emit({Step::Kind::Prune, 0, &st});
            return;
        }
        case Stmt::Kind::ConstFor:
        {
            if (st.m_Body)
            {
                Open();
                const uint32_t k_Head = Block();
                Edge(m_Current, k_Head);
                m_Current = k_Head;
                m_Graph.m_Blocks[k_Head].m_LoopHead = true;
                Branch(ForwardBlock::Branch::Loop, st);
                const uint32_t k_Body = Block();
                const uint32_t k_Exit = Block();
                Edge(k_Head, k_Body);
                Edge(k_Head, k_Exit);
                m_Loops.push_back({k_Exit, k_Head, m_Level});
                m_Current = k_Body;
                Open();
                Declare(st.m_Symbol);
                Statement(*st.m_Body);
                Close();
                Emit({Step::Kind::ClearHeld});
                Edge(m_Current, k_Head);
                m_Loops.pop_back();
                m_Current = k_Exit;
                Close();
                Emit({Step::Kind::Prune, 0, &st});
                return;
            }
            Open();
            const uint32_t k_Exit = Block();
            for (size_t i = 0; i < st.m_Statements.size(); ++i)
            {
                const bool k_Last = i + 1 == st.m_Statements.size();
                const uint32_t k_Next = k_Last ? k_Exit : Block();
                m_Loops.push_back({k_Exit, k_Next, m_Level});
                Statement(*st.m_Statements[i]);
                Emit({Step::Kind::ClearHeld});
                Edge(m_Current, k_Next);
                m_Loops.pop_back();
                if (!k_Last)
                {
                    m_Current = k_Next;
                }
            }
            if (st.m_Statements.empty())
            {
                Edge(m_Current, k_Exit);
            }
            m_Current = k_Exit;
            Close();
            Emit({Step::Kind::Prune, 0, &st});
            return;
        }
        }
    }
};
} // namespace

void BuildForwardInto(const Stmt& body, Forward& out)
{
    out.Clear();
    ForwardBuilder(out).Body(body);
}

auto BuildForward(const Stmt& body) -> Forward
{
    Forward graph;
    BuildForwardInto(body, graph);
    return graph;
}

} // namespace Agni::BorrowCfg
