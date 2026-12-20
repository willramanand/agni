#include "partition/CrossUnit.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <unordered_set>

#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "partition/Partition.hpp"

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
// (CrossUnitInlineBudget, G0.3 A3), or a depth-0 loop-hot callee up to
// loop_hot_max_bytes (G0.3 A4).
auto IsSmall(const Partition& partition, const Function& f, CopyOrigin origin, bool loopHot = false, size_t depth = 1)
    -> bool
{
    const auto& budget = partition.m_CrossUnitBudget;
    const size_t k_Bytes = FunctionSourceBytes(f);
    if (f.m_InlineHint == "inline")
    {
        return k_Bytes <= budget.m_ExplicitInlineMaxBytes;
    }
    if (f.m_InlineHint == "noinline")
    {
        return false;
    }
    if (k_Bytes <= budget.CalleeMaxBytes(origin))
    {
        return true;
    }
    return loopHot && depth == 0 && k_Bytes <= budget.m_LoopHotMaxBytes;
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
