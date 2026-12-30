#include "partition/CrossUnit.hpp"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "partition/Partition.hpp"
#include "partition/QueryIndex.hpp"

namespace Agni
{

namespace
{
// P2 a3 (D-P2.30): a body another CGU can lower as its own `internal` copy
// (ImportBody).
auto IsCopyable(const Function& f) -> bool
{
    return f.m_Body && !f.m_Builtin && !f.m_Test && !f.m_Bench && f.m_CAbi == Function::CAbi::None && !f.m_AsyncOp &&
           !f.m_AsyncBody && !f.m_AsyncPoll;
}
// Worth copying for inlining: `inline` (up to explicit_inline_max_bytes), (not
// `noinline`) at most the source byte threshold of its origin class
// (CrossUnitInlineBudget, G0.3 A3), a depth-0 loop-hot callee up to
// loop_hot_max_bytes (G0.3 A4), or a small closure / closure-specialized
// generic instance up to std_callee_max_bytes.
auto IsSmall(const Partition& partition, const Function& f, CopyOrigin origin, bool loopHot = false, size_t depth = 1)
    -> bool
{
    const auto& budget = partition.m_CrossUnitBudget;
    const size_t k_Bytes = FunctionSourceBytes(f);
    if (f.m_InlineHint == "always" || (f.m_InlineHint == "inline" && f.m_Closure))
    {
        return true;
    }
    if (f.m_InlineHint == "inline")
    {
        return k_Bytes <= budget.m_ExplicitInlineMaxBytes;
    }
    if (f.m_InlineHint == "noinline")
    {
        return false;
    }
    if (budget.m_ExplicitInlineOnly)
    {
        return f.m_Instance && k_Bytes <= budget.m_StdCalleeMaxBytes;
    }
    if (k_Bytes <= budget.CalleeMaxBytes(origin))
    {
        return true;
    }
    if (loopHot && depth == 0 && k_Bytes <= budget.m_LoopHotMaxBytes)
    {
        return true;
    }
    return k_Bytes <= budget.m_StdCalleeMaxBytes && (f.m_Closure || IsClosureSpecialized(partition, f));
}

void WalkStmtLoopCalls(const Stmt& st, bool inLoop, std::unordered_set<std::string>& out);

void WalkExprLoopCalls(const Expr& e, bool inLoop, std::unordered_set<std::string>& out)
{
    if (inLoop && e.m_Kind == Expr::Kind::Call && !e.m_LinkName.Empty())
    {
        out.insert(e.m_LinkName.Str());
    }
    for (const auto& arg : e.m_Args)
    {
        if (arg)
        {
            WalkExprLoopCalls(*arg, inLoop, out);
        }
    }
    if (e.m_UpdateBase)
    {
        WalkExprLoopCalls(*e.m_UpdateBase, inLoop, out);
    }
    for (const auto& arm : e.m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        if (arm->m_Guard)
        {
            WalkExprLoopCalls(*arm->m_Guard, inLoop, out);
        }
        if (arm->m_Expr)
        {
            WalkExprLoopCalls(*arm->m_Expr, inLoop, out);
        }
        if (arm->m_Body)
        {
            WalkStmtLoopCalls(*arm->m_Body, inLoop, out);
        }
    }
}

void WalkStmtLoopCalls(const Stmt& st, bool inLoop, std::unordered_set<std::string>& out)
{
    const bool k_BodyLoop = inLoop || st.m_Kind == Stmt::Kind::While || st.m_Kind == Stmt::Kind::For;
    if (st.m_Init)
    {
        WalkStmtLoopCalls(*st.m_Init, inLoop, out);
    }
    if (st.m_Condition)
    {
        WalkExprLoopCalls(*st.m_Condition, k_BodyLoop, out);
    }
    if (st.m_Place)
    {
        WalkExprLoopCalls(*st.m_Place, inLoop, out);
    }
    if (st.m_Expr)
    {
        WalkExprLoopCalls(*st.m_Expr, inLoop, out);
    }
    if (st.m_Increment)
    {
        WalkStmtLoopCalls(*st.m_Increment, k_BodyLoop, out);
    }
    for (const auto& child : st.m_Statements)
    {
        if (child)
        {
            WalkStmtLoopCalls(*child, inLoop, out);
        }
    }
    if (st.m_Body)
    {
        WalkStmtLoopCalls(*st.m_Body, k_BodyLoop, out);
    }
    if (st.m_Otherwise)
    {
        WalkStmtLoopCalls(*st.m_Otherwise, inLoop, out);
    }
}
} // namespace

auto CollectLoopCalled(const Cgu& cgu) -> std::unordered_set<std::string>
{
    std::unordered_set<std::string> out;
    for (const auto& entry : cgu.m_Fns)
    {
        if (entry.m_Function && entry.m_Function->m_Body)
        {
            WalkStmtLoopCalls(*entry.m_Function->m_Body, false, out);
        }
    }
    return out;
}
auto FunctionSourceBytes(const Function& f) -> size_t
{
    return f.m_Span.m_End > f.m_Span.m_Start ? f.m_Span.m_End - f.m_Span.m_Start : 0;
}
auto IsClosureSpecialized(const Partition& partition, const Function& f) -> bool
{
    if (!f.m_Instance || !f.m_Body)
    {
        return false;
    }
    if (partition.m_QueryIndex && partition.m_QueryIndex->m_Mode != QueryIndexMode::Off && !f.m_LinkName.empty())
    {
        const auto& index = *partition.m_QueryIndex;
        if (index.m_CollectStats)
        {
            index.m_ClosureSpecQueries.fetch_add(1, std::memory_order_relaxed);
        }
        const auto k_Indexed = index.LookupClosureSpecializedFor(f);
        if (k_Indexed.has_value())
        {
            if (index.m_Mode == QueryIndexMode::Verify)
            {
                const bool k_Legacy = IsClosureSpecializedLegacy(partition, f);
                if (*k_Indexed != k_Legacy)
                {
                    std::fprintf(stderr, "query index mismatch for IsClosureSpecialized(%s): indexed=%d legacy=%d\n",
                                 f.m_LinkName.c_str(), *k_Indexed ? 1 : 0, k_Legacy ? 1 : 0);
                    std::abort();
                }
                return *k_Indexed;
            }
            if (index.m_CollectStats)
            {
                index.m_ClosureAstWalksAvoided.fetch_add(1, std::memory_order_relaxed);
            }
            return *k_Indexed;
        }
    }
    if (partition.m_QueryIndex && partition.m_QueryIndex->m_CollectStats)
    {
        partition.m_QueryIndex->m_FallbackQueries.fetch_add(1, std::memory_order_relaxed);
    }
    return IsClosureSpecializedLegacy(partition, f);
}
auto IsClosureSpecializedLegacy(const Partition& partition, const Function& f) -> bool
{
    if (!f.m_Instance || !f.m_Body)
    {
        return false;
    }
    // Bounded iterative walk over generic instances called from `f` so chained
    // higher-order helpers (e.g. map -> for_each) are recognized without
    // walking non-instance functions or risking cycles.
    constexpr size_t k_MaxVisitedInstances = 16;
    std::unordered_set<const Function*> visited;
    std::vector<const Function*> work;
    visited.insert(&f);
    work.push_back(&f);
    std::vector<const Stmt*> stmts;
    std::vector<const Expr*> exprs;
    while (!work.empty())
    {
        const Function* current = work.back();
        work.pop_back();
        if (!current->m_Body)
        {
            continue;
        }
        stmts.push_back(current->m_Body.Get());
        while (!stmts.empty())
        {
            const Stmt* st = stmts.back();
            stmts.pop_back();
            if (st->m_Init)
            {
                stmts.push_back(st->m_Init.Get());
            }
            if (st->m_Increment)
            {
                stmts.push_back(st->m_Increment.Get());
            }
            if (st->m_Body)
            {
                stmts.push_back(st->m_Body.Get());
            }
            if (st->m_Otherwise)
            {
                stmts.push_back(st->m_Otherwise.Get());
            }
            for (const auto& child : st->m_Statements)
            {
                if (child)
                {
                    stmts.push_back(child.Get());
                }
            }
            if (st->m_Condition)
            {
                exprs.push_back(st->m_Condition.Get());
            }
            if (st->m_Place)
            {
                exprs.push_back(st->m_Place.Get());
            }
            if (st->m_Expr)
            {
                exprs.push_back(st->m_Expr.Get());
            }
            while (!exprs.empty())
            {
                const Expr* e = exprs.back();
                exprs.pop_back();
                if (e->m_Kind == Expr::Kind::Call && !e->m_LinkName.Empty())
                {
                    const auto k_Found = partition.m_Functions.find(e->m_LinkName.Str());
                    if (k_Found != partition.m_Functions.end() && k_Found->second)
                    {
                        const Function* callee = k_Found->second;
                        if (callee->m_Closure)
                        {
                            return true;
                        }
                        if (callee->m_Instance && visited.size() < k_MaxVisitedInstances &&
                            visited.insert(callee).second)
                        {
                            work.push_back(callee);
                        }
                    }
                }
                for (const auto& arg : e->m_Args)
                {
                    if (arg)
                    {
                        exprs.push_back(arg.Get());
                    }
                }
                for (const auto& arm : e->m_Arms)
                {
                    if (!arm)
                    {
                        continue;
                    }
                    if (arm->m_Guard)
                    {
                        exprs.push_back(arm->m_Guard.Get());
                    }
                    if (arm->m_Expr)
                    {
                        exprs.push_back(arm->m_Expr.Get());
                    }
                    if (arm->m_Body)
                    {
                        stmts.push_back(arm->m_Body.Get());
                    }
                }
            }
        }
    }
    return false;
}
// A bucketed unit's functions call across its own buckets (D36); a unit
// declaring generics has its functions called by instances other CGUs place
// (D116); L3: the entry CGU's test table names every test of the package. P2
// a3: a private function no copy can stand in for.
auto CguVisible(const Partition& partition, const Function& f, size_t buckets) -> bool
{
    // P2 b7 (D-P2.50): with owned instances, a closure or async poll (reached
    // through a type argument: an `Fn` / operation bound) is called from its
    // instance's CGU, so it is `hidden` too (a rule of the function alone, so a
    // cached object never depends on which instances exist). Never with
    // cross_unit_inline (O2 keeps instance copies).
    const bool k_TypeArgumentCallee = partition.m_InstancesOwned && (f.m_Closure || f.m_AsyncBody != nullptr);
    return buckets > 1 || f.m_PublicSymbol || f.m_Test || f.m_Bench || f.m_PanicHook || k_TypeArgumentCallee ||
           !f.m_DestructorTarget.empty() || partition.m_Exported.contains(&f) ||
           (partition.m_CrossUnitInline && !IsCopyable(f));
}
auto CopiedFrom(const Partition& partition, const Function& f) -> std::optional<size_t>
{
    return CopiedFrom(partition, f, false, 1);
}
auto CopiedFrom(const Partition& partition, const Function& f, bool loopHot, size_t depth) -> std::optional<size_t>
{
    if (!partition.m_CrossUnitInline)
    {
        return std::nullopt;
    }
    const auto k_Unit = partition.m_FunctionUnits.find(&f);
    if (k_Unit == partition.m_FunctionUnits.end())
    {
        return std::nullopt;
    }
    // Owned generic instances are already defined (`hidden`) in their owner
    // shard, so only small ones are copied for inlining; unowned instances
    // (`AGNI_INTERNAL_INSTANCES=copies`) must still be copied on demand. An
    // `internal` function of another unit (reached from a copy) is copied
    // whatever its size so private functions keep internal linkage. A visible
    // function is copied only when small or loop-hot at depth 0.
    const bool k_MustCopyInstance = f.m_Instance && !partition.m_InstancesOwned;
    const bool k_MustCopyInternal = !f.m_Instance && !CguVisible(partition, f, partition.m_UnitBuckets[k_Unit->second]);
    const CopyOrigin k_Origin =
        k_Unit->second < partition.m_UnitOrigins.size() ? partition.m_UnitOrigins[k_Unit->second] : CopyOrigin::Root;
    if (!k_MustCopyInstance && !k_MustCopyInternal &&
        !(IsCopyable(f) && IsSmall(partition, f, k_Origin, loopHot, depth)))
    {
        return std::nullopt;
    }
    return k_Unit->second;
}

} // namespace Agni
