#include "borrow/Cfg.hpp"
#include "borrow/CfgInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"

namespace Agni::BorrowCfg
{
namespace
{
constexpr uint32_t k_EntryBlock = 0;
constexpr uint32_t k_ExitBlock = 1;

// Lowers one body into blocks. Evaluation order is the old recursive liveness
// walk's, run forwards: arguments left to right, then the expression itself;
// statements record their Before point first and their After point last.
class Builder
{
public:
    explicit Builder(Graph& graph) : m_Graph(graph)
    {
        graph.m_Blocks.resize(2);
    }
    void Body(Stmt& st)
    {
        m_Referents = CollectReferents(st, m_Graph);
        Statement(st);
        Edge(m_Current, k_ExitBlock);
        Finalize();
        auto& a = m_Graph.m_Addressed;
        std::sort(a.begin(), a.end());
        a.erase(std::unique(a.begin(), a.end()), a.end());
    }

private:
    struct Loop
    {
        uint32_t m_Exit, m_Next;
    };
    Graph& m_Graph;
    uint32_t m_Current = k_EntryBlock;
    std::vector<Loop> m_Loops;
    std::vector<std::pair<uint32_t, Instruction>> m_StagedInstrs;
    std::vector<std::pair<uint32_t, uint32_t>> m_StagedEdges;
    // DF.3b K20 (D763): per open level (block, `if let` binding, `match` arm,
    // loop), the bindings and call temporaries whose destructor may read their
    // loans. Levels mirror ForwardBuilder's scopes, so each use sits where the
    // value is dropped.
    std::vector<std::vector<int>> m_Drops;
    std::vector<std::vector<Stmt*>> m_Defers;
    size_t m_DeferEvalDepth = 0;
    size_t m_DeferDropsFloor = 0;
    std::vector<const Stmt*> m_ActiveDefers;
    // The level a call temporary (Expr::Kind::Temporary) of the current statement drops
    // with: the statement's own level, or a `match` statement arm's (D764).
    size_t m_TempLevel = 0;
    // D765: the root local of the current assignment's place (written, not read,
    // under `&`).
    const Expr* m_AssignRoot = nullptr;
    // DF.3b slice 7 (D769): per borrow-carrying local, the borrow-carrying locals
    // it may refer to
    // (`let rr = &r`, also through copies `let r2 = rr`): each use of it also
    // uses them, so the loans r holds stay live while rr can reach them.
    // Collected before the walk (loops).
    std::vector<std::vector<int>> m_Referents;

    // Opens a drop level holding `symbols` (those whose drop reads loans), runs
    // `code`, then uses them at the level's end.
    template <class Code>
    void DropLevel(const std::vector<int>& symbols, const std::vector<Type>& types, Code&& code)
    {
        m_Drops.emplace_back();
        m_Defers.emplace_back();
        for (size_t i = 0; i < symbols.size() && i < types.size(); ++i)
        {
            if (symbols[i] >= 0 && DropReadsLoans(types[i]))
            {
                m_Drops.back().push_back(symbols[i]);
            }
        }
        code();
        DropUses(m_Drops.size() - 1);
        m_Drops.pop_back();
        m_Defers.pop_back();
    }

    // DF.3b K20 (D763): a value that holds loans and whose drop may read them (an
    // own destructor, or a field with one, see `Type::drop_reads_loans`) stays
    // live to its scope end (no early end of its loans). An owned field without a
    // destructor cannot reach the loans.
    static auto DropReadsLoans(const Type& t) -> bool
    {
        return t.DropReadsLoans();
    }
    // The drops a jump out of `from` levels runs: one use per binding, innermost
    // first.
    void DropUses(size_t from)
    {
        for (size_t level = m_Drops.size(); level-- > from;)
        {
            for (auto it = m_Drops[level].rbegin(); it != m_Drops[level].rend(); ++it)
            {
                Emit({Instruction::Kind::Evaluate, *it});
            }
            if (level < m_Defers.size())
            {
                for (auto it = m_Defers[level].rbegin(); it != m_Defers[level].rend(); ++it)
                {
                    const Stmt* deferSt = *it;
                    if (deferSt->m_Body &&
                        std::find(m_ActiveDefers.begin(), m_ActiveDefers.end(), deferSt) == m_ActiveDefers.end())
                    {
                        m_ActiveDefers.push_back(deferSt);
                        ++m_DeferEvalDepth;
                        const size_t k_SavedFloor = m_DeferDropsFloor;
                        m_DeferDropsFloor = m_Drops.size();
                        if (deferSt->m_Body->m_Kind != Stmt::Kind::Block)
                        {
                            DropLevel({}, {},
                                      [&]
                                      {
                                          m_TempLevel = m_Drops.size() - 1;
                                          Statement(*deferSt->m_Body);
                                      });
                        }
                        else
                        {
                            Statement(*deferSt->m_Body);
                        }
                        m_DeferDropsFloor = k_SavedFloor;
                        --m_DeferEvalDepth;
                        m_ActiveDefers.pop_back();
                    }
                }
            }
        }
    }

    // A (D186): the local a loan path can start at, the root of `e` through
    // Member / Index / Subslice / Dereference.
    void AddressRoot(const Expr& e)
    {
        const Expr* at = &e;
        while ((at->m_Kind == Expr::Kind::Member || at->m_Kind == Expr::Kind::Index ||
                at->m_Kind == Expr::Kind::Subslice || at->m_Kind == Expr::Kind::Dereference) &&
               !at->m_Args.empty() && at->m_Args[0])
        {
            at = at->m_Args[0].Get();
        }
        if ((at->m_Kind == Expr::Kind::Name || at->m_Kind == Expr::Kind::Temporary) && at->m_Symbol >= 0)
        {
            m_Graph.m_Addressed.push_back(at->m_Symbol);
        }
    }

    auto Block() -> uint32_t
    {
        m_Graph.m_Blocks.emplace_back();
        return static_cast<uint32_t>(m_Graph.m_Blocks.size() - 1);
    }
    void Edge(uint32_t from, uint32_t to)
    {
        m_Graph.m_Blocks[from].m_SuccCount++;
        m_Graph.m_Blocks[to].m_PredCount++;
        m_StagedEdges.emplace_back(from, to);
    }
    void Emit(Instruction instruction)
    {
        m_Graph.m_Blocks[m_Current].m_InstrCount++;
        m_StagedInstrs.emplace_back(m_Current, instruction);
    }
    void Finalize()
    {
        const size_t k_NBlocks = m_Graph.m_Blocks.size();
        uint32_t instrTotal = 0;
        uint32_t succTotal = 0;
        uint32_t predTotal = 0;
        for (size_t b = 0; b < k_NBlocks; ++b)
        {
            auto& blk = m_Graph.m_Blocks[b];
            blk.m_InstrBegin = instrTotal;
            instrTotal += blk.m_InstrCount;
            blk.m_SuccBegin = succTotal;
            succTotal += blk.m_SuccCount;
            blk.m_PredBegin = predTotal;
            predTotal += blk.m_PredCount;
        }
        m_Graph.m_Instructions.resize(instrTotal);
        m_Graph.m_Successors.resize(succTotal);
        m_Graph.m_Predecessors.resize(predTotal);
        std::vector<uint32_t> instrCursor(k_NBlocks);
        std::vector<uint32_t> succCursor(k_NBlocks);
        std::vector<uint32_t> predCursor(k_NBlocks);
        for (size_t b = 0; b < k_NBlocks; ++b)
        {
            instrCursor[b] = m_Graph.m_Blocks[b].m_InstrBegin;
            succCursor[b] = m_Graph.m_Blocks[b].m_SuccBegin;
            predCursor[b] = m_Graph.m_Blocks[b].m_PredBegin;
        }
        for (const auto& [k_B, k_Ins] : m_StagedInstrs)
        {
            m_Graph.m_Instructions[instrCursor[k_B]++] = k_Ins;
        }
        for (const auto& [k_From, k_To] : m_StagedEdges)
        {
            m_Graph.m_Successors[succCursor[k_From]++] = k_To;
            m_Graph.m_Predecessors[predCursor[k_To]++] = k_From;
        }
    }
    // Control leaves for `target`; what follows is unreachable but keeps its
    // syntactic successor.
    void Jump(uint32_t target)
    {
        Edge(m_Current, target);
        m_Current = Block();
    }
    void Value(const E& e, bool address = false)
    {
        if (e)
        {
            Expression(*e, address);
        }
    }
    // Each arm starts from `from`, records its entry, defines its bindings, then
    // joins. L8 (D649): a guard runs after the bindings; its false edge reaches
    // every later arm. D764 (K20): an arm's drop-reading bindings are used at the
    // arm's end and before a false guard leaves; a statement arm's temporaries
    // drop with the arm, an expression arm's with the enclosing statement.
    template <class Arm>
    void Arms(std::vector<AstPtr<MatchArm>>& all, bool statementArm, Arm&& armCode)
    {
        const uint32_t k_From = m_Current;
        const uint32_t k_Join = Block();
        std::vector<uint32_t> entries;
        for (size_t i = 0; i < all.size(); ++i)
        {
            entries.push_back(Block());
            Edge(k_From, entries.back());
        }
        const size_t k_OuterTempLevel = m_TempLevel;
        for (size_t i = 0; i < all.size(); ++i)
        {
            auto& arm = all[i];
            m_Current = entries[i];
            if (m_DeferEvalDepth == 0)
            {
                Emit({Instruction::Kind::Arm, -1, nullptr, nullptr, arm.Get()});
            }
            DropLevel(arm->m_Symbols, arm->m_Types,
                      [&]
                      {
                          if (statementArm)
                          {
                              m_TempLevel = m_Drops.size() - 1;
                          }
                          if (arm->m_Guard)
                          {
                              Expression(*arm->m_Guard, false);
                              DropUses(m_Drops.size() - 1);
                              const uint32_t k_Guarded = m_Current;
                              for (size_t j = i + 1; j < all.size(); ++j)
                              {
                                  Edge(k_Guarded, entries[j]);
                              }
                              m_Current = Block();
                              Edge(k_Guarded, m_Current);
                          }
                          armCode(*arm);
                      });
            m_TempLevel = k_OuterTempLevel;
            Edge(m_Current, k_Join);
        }
        m_Current = k_Join;
    }

    void Expression(Expr& e, bool address)
    {
        // `&` operand roots; D401: an `Index` base is held (a shared loan) while
        // the index runs. A subslice also borrows its base, including when written
        // without an explicit &.
        if ((e.m_Kind == Expr::Kind::Borrow || e.m_Kind == Expr::Kind::Index || e.m_Kind == Expr::Kind::Subslice) &&
            !e.m_Args.empty() && e.m_Args[0])
        {
            AddressRoot(*e.m_Args[0]);
        }
        else if (e.m_Kind == Expr::Kind::Temporary && e.m_Symbol >= 0)
        {
            m_Graph.m_Addressed.push_back(e.m_Symbol);
        }
        // D764 (K20): a call temporary whose drop reads its loans is used where it
        // drops.
        const bool k_TemporaryDrop = e.m_Kind == Expr::Kind::Temporary && e.m_Symbol >= 0 &&
                                     m_TempLevel < m_Drops.size() && DropReadsLoans(e.m_Type);
        if (k_TemporaryDrop)
        {
            m_Drops[m_TempLevel].push_back(e.m_Symbol);
        }
        if (e.m_Kind == Expr::Kind::Match)
        {
            if (e.m_Args[0]->m_Type.Reference())
            {
                AddressRoot(*e.m_Args[0]);
            }
            Expression(*e.m_Args[0], false);
            Arms(e.m_Arms, false,
                 [&](MatchArm& arm)
                 {
                     if (arm.m_Body && arm.m_Expr)
                     {
                         // D1107: an `if` arm's statements, in the arm's drop level, then its
                         // value.
                         for (auto& inner : arm.m_Body->m_Statements)
                         {
                             Statement(*inner);
                         }
                     }
                     else if (arm.m_Body)
                     { // RF2.d.2 (D1068): a leaving block arm
                         Statement(*arm.m_Body);
                     }
                     if (arm.m_Expr)
                     {
                         Expression(*arm.m_Expr, false);
                         if (arm.m_Terminates)
                         { // D1107: a `never` call value leaves
                             Jump(k_ExitBlock);
                         }
                     }
                 });
            if (m_DeferEvalDepth == 0)
            {
                Emit({Instruction::Kind::Evaluate, -1, &e});
            }
            return;
        }
        if (e.m_Kind == Expr::Kind::Integer)
        {
            if (m_DeferEvalDepth == 0)
            {
                Emit({Instruction::Kind::Evaluate, -1, &e});
            }
            return;
        }
        // A place under `&` (and the base of a member path under it) is addressed,
        // not read.
        const bool k_ChildAddress = (address && e.m_Kind == Expr::Kind::Member) || e.m_Kind == Expr::Kind::Borrow;
        // PF1.b (D1036): a borrowed element read takes the array's loans after the
        // index ran, so the base is read (live) until then.
        const bool k_IndexLast = e.m_Kind == Expr::Kind::Index && e.m_Args.size() > 1 && e.m_Type.ContainsBorrow();
        if ((e.m_OperandsFirst || k_IndexLast) && e.m_Args.size() > 1)
        { // c7 slice 4: engine order
            for (size_t i = 1; i < e.m_Args.size(); ++i)
            {
                Expression(*e.m_Args[i], k_ChildAddress);
            }
            Expression(*e.m_Args[0], k_ChildAddress);
        }
        else
        {
            for (auto& arg : e.m_Args)
            {
                Expression(*arg, k_ChildAddress);
            }
        }
        if (e.m_UpdateBase)
        {
            Expression(*e.m_UpdateBase, k_ChildAddress);
        }
        // R4b b7 (D745) + D765: `&t` of any borrow-carrying value (ref struct,
        // reference, view) reads t's loans (the reference carries them); an
        // assignment's target root does not (it is overwritten), unless it is a ref
        // struct (as before).
        const bool k_Reads = e.m_Kind == Expr::Kind::Name && e.m_LinkName.Empty() && e.m_Type.ContainsBorrow() &&
                             (!address || e.m_Type.RefStruct() || &e != m_AssignRoot);
        // D769: a read of rr, and every level of a place chain rooted at it
        // (`(*rr).a`), reads r's loans; used before the level's record point, where
        // the forward pass touches r, so r is pruned at the chain's outermost level
        // when that was its last use.
        const int k_Root =
            e.m_Kind == Expr::Kind::Name ? (k_Reads ? e.m_Symbol : -1)
            : e.m_Kind == Expr::Kind::Member || e.m_Kind == Expr::Kind::Dereference || e.m_Kind == Expr::Kind::Index
                ? ChainRoot(e)
                : -1;
        if (k_Root >= 0 && static_cast<size_t>(k_Root) < m_Referents.size())
        {
            for (const int k_Symbol : m_Referents[static_cast<size_t>(k_Root)])
            {
                Emit({Instruction::Kind::Evaluate, k_Symbol});
            }
        }
        if (k_Reads || m_DeferEvalDepth == 0)
        {
            Emit({Instruction::Kind::Evaluate, k_Reads ? e.m_Symbol : -1, m_DeferEvalDepth > 0 ? nullptr : &e});
        }
        if (e.m_Kind == Expr::Kind::Try || e.m_Kind == Expr::Kind::Await)
        {
            // `try` failure and `await` cancellation both exit running active defer
            // uses on the failure edge only, without altering the success state.
            const bool k_HasCleanup = std::any_of(m_Drops.begin(), m_Drops.end(),
                                                  [](const auto& level)
                                                  {
                                                      return !level.empty();
                                                  }) ||
                                      std::any_of(m_Defers.begin(), m_Defers.end(),
                                                  [](const auto& level)
                                                  {
                                                      return !level.empty();
                                                  });
            const uint32_t k_Next = Block();
            if (k_HasCleanup)
            {
                const uint32_t k_Fail = Block();
                Edge(m_Current, k_Fail);
                Edge(m_Current, k_Next);
                m_Current = k_Fail;
                // Keep a record point on the failure edge even when deferred cleanup
                // contains no borrow reads (so Liveness::Check sees a valid target).
                Emit({Instruction::Kind::Evaluate, -1, nullptr});
                DropUses(0);
                Edge(m_Current, k_ExitBlock);
            }
            else
            {
                Edge(m_Current, k_ExitBlock);
                Edge(m_Current, k_Next);
            }
            m_Current = k_Next;
        }
    }

    // An assignment's place; its member-path root is written, not read (D765).
    void AssignPlace(Stmt& st)
    {
        const Expr* root = st.m_Place.Get();
        while (root && root->m_Kind == Expr::Kind::Member && !root->m_Args.empty())
        {
            root = root->m_Args[0].Get();
        }
        m_AssignRoot = root;
        Value(st.m_Place, st.m_Op == "=");
        m_AssignRoot = nullptr;
    }
    void Statement(Stmt& st)
    {
        const size_t k_OuterTempLevel = m_TempLevel;
        if (!m_Drops.empty())
        {
            m_TempLevel = m_Drops.size() - 1;
        }
        StatementBody(st);
        m_TempLevel = k_OuterTempLevel;
    }
    void StatementBody(Stmt& st)
    {
        if (m_DeferEvalDepth == 0)
        {
            Emit({Instruction::Kind::Before, -1, nullptr, &st});
        }
        switch (st.m_Kind)
        {
        case Stmt::Kind::Block:
            m_Drops.emplace_back();
            m_Defers.emplace_back();
            for (auto& inner : st.m_Statements)
            {
                Statement(*inner);
            }
            DropUses(m_Drops.size() - 1);
            m_Drops.pop_back();
            m_Defers.pop_back();
            break;
        case Stmt::Kind::Binding:
            Value(st.m_Expr);
            Emit({Instruction::Kind::Kill, st.m_Symbol});
            if (!m_Drops.empty() && st.m_Symbol >= 0 && (st.m_AsyncLet || DropReadsLoans(st.m_Type)))
            {
                m_Drops.back().push_back(st.m_Symbol);
            }
            break;
        case Stmt::Kind::Assign:
            // D401: a projected target is reserved (a loan on its root).
            if (st.m_Place && st.m_Place->m_Kind != Expr::Kind::Name)
            {
                AddressRoot(*st.m_Place);
            }
            if (st.m_ValueFirst)
            { // c7 slice 4: the right side runs before the
              // place
                Value(st.m_Expr);
                AssignPlace(st);
            }
            else
            {
                AssignPlace(st);
                Value(st.m_Expr);
            }
            if (st.m_Place->m_Kind == Expr::Kind::Name && st.m_Op == "=")
            {
                Emit({Instruction::Kind::Kill, st.m_Place->m_Symbol});
            }
            break;
        // L7.7: lazy `defer` has no eager argument evaluation; its body runs on
        // exit edges.
        case Stmt::Kind::Defer:
            if (!m_Defers.empty())
            {
                m_Defers.back().push_back(&st);
            }
            break;
        case Stmt::Kind::Expression:
        case Stmt::Kind::Discard:
            Value(st.m_Expr);
            // H2.1d: a statement call to a `never` fn leaves like `return` (nothing
            // live after).
            if (st.m_Kind == Stmt::Kind::Expression && st.m_Expr->m_Kind == Expr::Kind::Call && st.m_Expr->m_Terminates)
            {
                Jump(k_ExitBlock);
            }
            break;
        case Stmt::Kind::Match:
            if (st.m_Expr->m_Args[0]->m_Type.Reference())
            { // a borrowed scrutinee
                AddressRoot(*st.m_Expr->m_Args[0]);
            }
            Value(st.m_Expr->m_Args[0]);
            // D764: a statement arm's bindings and its guard / expression
            // temporaries drop with the arm (ForwardBuilder opens one scope per
            // arm).
            Arms(st.m_Expr->m_Arms, true,
                 [&](MatchArm& arm)
                 {
                     if (arm.m_Body)
                     {
                         Statement(*arm.m_Body);
                     }
                     else
                     {
                         Expression(*arm.m_Expr, false);
                     }
                 });
            break;
        case Stmt::Kind::Return:
            Value(st.m_Expr);
            DropUses(0);
            Jump(k_ExitBlock);
            break;
        // Conservative (D763): every open level's drops, not only the loop's own
        // levels (an outer binding is used at its scope end anyway, which the
        // loop exit reaches).
        case Stmt::Kind::Break:
            DropUses(m_DeferEvalDepth > 0 ? m_DeferDropsFloor : 0);
            Jump(TargetLoop(m_Loops, st).m_Exit);
            break;
        case Stmt::Kind::Continue:
            DropUses(m_DeferEvalDepth > 0 ? m_DeferDropsFloor : 0);
            Jump(TargetLoop(m_Loops, st).m_Next);
            break;
        case Stmt::Kind::If:
        case Stmt::Kind::IfLet:
        {
            if (st.m_Kind == Stmt::Kind::IfLet && st.m_Condition && st.m_Condition->m_Type.Reference())
            {
                AddressRoot(*st.m_Condition); // a borrowed scrutinee
            }
            Value(st.m_Condition);
            const uint32_t k_From = m_Current;
            const uint32_t k_Join = Block();
            m_Current = Block();
            Edge(k_From, m_Current);
            if (st.m_Kind == Stmt::Kind::IfLet)
            {
                Emit({Instruction::Kind::Kill, st.m_Symbol});
                // D764: the binding drops at the body's end (its own level).
                DropLevel({st.m_Symbol}, {st.m_Type},
                          [&]
                          {
                              Statement(*st.m_Body);
                          });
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
            m_Current = k_Join;
            break;
        }
        case Stmt::Kind::While:
        case Stmt::Kind::For:
        {
            // D764: the init binding and condition temporaries drop at the loop
            // exit (one level).
            m_Drops.emplace_back();
            m_Defers.emplace_back();
            m_TempLevel = m_Drops.size() - 1;
            if (st.m_Init)
            {
                Statement(*st.m_Init);
            }
            const uint32_t k_Head = Block();
            m_Graph.m_Blocks[k_Head].m_LoopHead = true;
            Edge(m_Current, k_Head);
            m_Current = k_Head;
            Value(st.m_Condition);
            // No condition keeps the exit edge too (the old walk joined the exit
            // set either way).
            const uint32_t k_Body = Block();
            const uint32_t k_Exit = Block();
            Edge(m_Current, k_Body);
            Edge(m_Current, k_Exit);
            const uint32_t k_Next = st.m_Increment ? Block() : k_Head;
            m_Loops.push_back({k_Exit, k_Next});
            m_Current = k_Body;
            Statement(*st.m_Body);
            Edge(m_Current, k_Next);
            if (st.m_Increment)
            {
                m_Current = k_Next;
                Statement(*st.m_Increment);
                Edge(m_Current, k_Head);
            }
            m_Loops.pop_back();
            m_Current = k_Exit;
            DropUses(m_Drops.size() - 1);
            m_Drops.pop_back();
            m_Defers.pop_back();
            break;
        }
        case Stmt::Kind::ConstFor:
        {
            if (st.m_Body)
            {
                m_Drops.emplace_back();
                m_Defers.emplace_back();
                m_TempLevel = m_Drops.size() - 1;
                const uint32_t k_Head = Block();
                m_Graph.m_Blocks[k_Head].m_LoopHead = true;
                Edge(m_Current, k_Head);
                m_Current = k_Head;
                const uint32_t k_Body = Block();
                const uint32_t k_Exit = Block();
                Edge(m_Current, k_Body);
                Edge(m_Current, k_Exit);
                m_Loops.push_back({k_Exit, k_Head});
                m_Current = k_Body;
                Emit({Instruction::Kind::Kill, st.m_Symbol});
                DropLevel({st.m_Symbol}, {st.m_Type},
                          [&]
                          {
                              Statement(*st.m_Body);
                          });
                Edge(m_Current, k_Head);
                m_Loops.pop_back();
                m_Current = k_Exit;
                DropUses(m_Drops.size() - 1);
                m_Drops.pop_back();
                m_Defers.pop_back();
                break;
            }
            m_Drops.emplace_back();
            m_Defers.emplace_back();
            m_TempLevel = m_Drops.size() - 1;
            const uint32_t k_Exit = Block();
            for (size_t i = 0; i < st.m_Statements.size(); ++i)
            {
                const bool k_Last = i + 1 == st.m_Statements.size();
                const uint32_t k_Next = k_Last ? k_Exit : Block();
                m_Loops.push_back({k_Exit, k_Next});
                Statement(*st.m_Statements[i]);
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
            DropUses(m_Drops.size() - 1);
            m_Drops.pop_back();
            m_Defers.pop_back();
            break;
        }
        }
        if (m_DeferEvalDepth == 0)
        {
            Emit({Instruction::Kind::After, -1, nullptr, &st});
        }
    }
};

} // namespace

void BuildInto(Stmt& body, Graph& out)
{
    out.Clear();
    Builder(out).Body(body);
}

auto Build(Stmt& body) -> Graph
{
    Graph graph;
    BuildInto(body, graph);
    return graph;
}

} // namespace Agni::BorrowCfg
