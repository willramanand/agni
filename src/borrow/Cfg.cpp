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
// A generic body is checked once for every instance: a type parameter (not
// `Copy`) or a generic struct / enum over one may need cleanup in some instance
// (`Box<own Item>`), while `needs_cleanup` is false for it here. References
// never need cleanup.
auto MayNeedCleanup(const Type& t) -> bool
{
    if (t.NeedsCleanup())
    {
        return true;
    }
    switch (t.m_Form)
    {
    case Type::Form::Parameter:
        return !(t.m_Traits && t.m_Traits->m_Copyable);
    case Type::Form::Named:
        return t.m_Traits && t.m_Traits->m_Parametric;
    case Type::Form::Optional:
    case Type::Form::Array:
        return t.m_Element && MayNeedCleanup(*t.m_Element);
    case Type::Form::Result:
        return (t.m_Element && MayNeedCleanup(*t.m_Element)) || (t.m_Error && MayNeedCleanup(*t.m_Error));
    case Type::Form::SharedReference:
    case Type::Form::MutableReference:
    case Type::Form::Owner:
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
    case Type::Form::Interface:
    case Type::Form::FnPointer:
    case Type::Form::Tuple:
        return false;
    }
}

auto ChainRoot(const Expr& e) -> int
{
    const Expr* at = &e;
    while ((at->m_Kind == Expr::Kind::Member || at->m_Kind == Expr::Kind::Index ||
            at->m_Kind == Expr::Kind::Dereference) &&
           !at->m_Args.empty() && at->m_Args[0])
    {
        at = at->m_Args[0].Get();
    }
    return at->m_Kind == Expr::Kind::Name && at->m_LinkName.Empty() ? at->m_Symbol : -1;
}

namespace
{
// Adds to `out` the locals a value of `e` may refer to: the borrow-carrying
// roots of its `&` operands and the referents of every local it reads.
void ReferentRoots(const Expr& e, const std::vector<std::vector<int>>& referents, std::vector<int>& out)
{
    const auto k_Add = [&out](int symbol)
    {
        if (std::find(out.begin(), out.end(), symbol) == out.end())
        {
            out.push_back(symbol);
        }
    };
    // A view of a place (`xs[a..b]`, `&xs[..]`, the `for (x in xs)` view)
    // borrows its base like `&xs` does: without it, reads through the view
    // never kept xs's loans live.
    if ((e.m_Kind == Expr::Kind::Borrow || e.m_Kind == Expr::Kind::Subslice) && !e.m_Args.empty() && e.m_Args[0])
    {
        const Expr* root = e.m_Args[0].Get();
        while ((root->m_Kind == Expr::Kind::Member || root->m_Kind == Expr::Kind::Index ||
                root->m_Kind == Expr::Kind::Subslice) &&
               !root->m_Args.empty() && root->m_Args[0])
        {
            root = root->m_Args[0].Get();
        }
        if (root->m_Kind == Expr::Kind::Name && root->m_LinkName.Empty() && root->m_Symbol >= 0 &&
            root->m_Type.ContainsBorrow())
        {
            k_Add(root->m_Symbol);
        }
    }
    if (e.m_Kind == Expr::Kind::Name && e.m_LinkName.Empty() && e.m_Symbol >= 0 &&
        static_cast<size_t>(e.m_Symbol) < referents.size())
    {
        for (const int k_Symbol : referents[static_cast<size_t>(e.m_Symbol)])
        {
            k_Add(k_Symbol);
        }
    }
    if (e.m_Kind == Expr::Kind::Integer)
    {
        return;
    }
    for (const auto& arg : e.m_Args)
    {
        if (arg)
        {
            ReferentRoots(*arg, referents, out);
        }
    }
    if (e.m_UpdateBase)
    {
        ReferentRoots(*e.m_UpdateBase, referents, out);
    }
    for (const auto& arm : e.m_Arms)
    {
        if (arm && arm->m_Expr)
        {
            ReferentRoots(*arm->m_Expr, referents, out);
        }
    }
}
// The (target, value) pairs of borrow-carrying bindings and assignments to a
// local, in `st`.
void ArmSources(Expr& e, std::vector<std::pair<int, const Expr*>>& out);
void ReferentSources(Stmt& st, std::vector<std::pair<int, const Expr*>>& out)
{
    if (st.m_Kind == Stmt::Kind::Binding && st.m_Symbol >= 0 && st.m_Expr && st.m_Type.ContainsBorrow())
    {
        out.emplace_back(st.m_Symbol, st.m_Expr.Get());
    }
    else if (st.m_Kind == Stmt::Kind::IfLet && st.m_Symbol >= 0 && st.m_Condition && st.m_Type.ContainsBorrow())
    {
        out.emplace_back(st.m_Symbol, st.m_Condition.Get());
    }
    else if (st.m_Kind == Stmt::Kind::Assign && st.m_Place && st.m_Expr && st.m_Place->m_Type.ContainsBorrow())
    {
        const Expr* root = st.m_Place.Get();
        while ((root->m_Kind == Expr::Kind::Member || root->m_Kind == Expr::Kind::Index) && !root->m_Args.empty() &&
               root->m_Args[0])
        {
            root = root->m_Args[0].Get();
        }
        const bool k_DirectAggregate = root == st.m_Place.Get() || (!root->m_Type.Reference() && !root->m_Type.Slice());
        if (root->m_Kind == Expr::Kind::Name && root->m_LinkName.Empty() && root->m_Symbol >= 0 &&
            root->m_Type.ContainsBorrow() && k_DirectAggregate)
        {
            out.emplace_back(root->m_Symbol, st.m_Expr.Get());
        }
    }
    for (auto& inner : st.m_Statements)
    {
        ReferentSources(*inner, out);
    }
    for (Stmt* child : {st.m_Body.Get(), st.m_Otherwise.Get(), st.m_Init.Get(), st.m_Increment.Get()})
    {
        if (child)
        {
            ReferentSources(*child, out);
        }
    }
    // Arm bodies of every `match` in the statement's expressions (RF2.d.2,
    // D1068: a value match's leaving block arm may bind or assign a local too).
    for (Expr* e : {st.m_Expr.Get(), st.m_Condition.Get(), st.m_Place.Get()})
    {
        if (e)
        {
            ArmSources(*e, out);
        }
    }
}
void ArmSources(Expr& e, std::vector<std::pair<int, const Expr*>>& out)
{
    if (e.m_Kind == Expr::Kind::Match && !e.m_Args.empty() && e.m_Args[0])
    {
        const Expr* scrutinee = e.m_Args[0].Get();
        for (auto& arm : e.m_Arms)
        {
            if (!arm)
            {
                continue;
            }
            for (size_t i = 0; i < arm->m_Symbols.size() && i < arm->m_Types.size(); ++i)
            {
                if (arm->m_Symbols[i] >= 0 && arm->m_Types[i].ContainsBorrow())
                {
                    out.emplace_back(arm->m_Symbols[i], scrutinee);
                }
            }
        }
    }
    for (auto& arg : e.m_Args)
    {
        if (arg)
        {
            ArmSources(*arg, out);
        }
    }
    if (e.m_UpdateBase)
    {
        ArmSources(*e.m_UpdateBase, out);
    }
    for (auto& arm : e.m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        if (arm->m_Body)
        {
            ReferentSources(*arm->m_Body, out);
        }
        if (arm->m_Guard)
        {
            ArmSources(*arm->m_Guard, out);
        }
        if (arm->m_Expr)
        {
            ArmSources(*arm->m_Expr, out);
        }
    }
}
} // namespace

auto CollectReferents(Stmt& body, Graph& graph) -> std::vector<std::vector<int>>
{
    std::vector<std::vector<int>> referents;
    std::vector<std::pair<int, const Expr*>> sources;
    ReferentSources(body, sources);
    bool changed = !sources.empty();
    while (changed)
    { // a fixpoint: a loop body may copy rr before its later
      // `rr = &r`
        changed = false;
        for (const auto& [k_Target, k_Value] : sources)
        {
            std::vector<int> found;
            ReferentRoots(*k_Value, referents, found);
            if (referents.size() <= static_cast<size_t>(k_Target))
            {
                referents.resize(static_cast<size_t>(k_Target) + 1);
            }
            auto& slot = referents[static_cast<size_t>(k_Target)];
            for (const int k_Symbol : found)
            {
                if (k_Symbol != k_Target && std::find(slot.begin(), slot.end(), k_Symbol) == slot.end())
                {
                    slot.push_back(k_Symbol);
                    changed = true;
                }
            }
        }
    }
    const size_t k_RefCount = referents.size();
    graph.m_ReferentOffsets.resize(k_RefCount);
    graph.m_ReferentCounts.resize(k_RefCount);
    uint32_t totalRefs = 0;
    for (size_t i = 0; i < k_RefCount; ++i)
    {
        graph.m_ReferentOffsets[i] = totalRefs;
        const auto k_Sz = static_cast<uint32_t>(referents[i].size());
        graph.m_ReferentCounts[i] = k_Sz;
        totalRefs += k_Sz;
    }
    graph.m_ReferentData.reserve(totalRefs);
    for (const auto& row : referents)
    {
        graph.m_ReferentData.insert(graph.m_ReferentData.end(), row.begin(), row.end());
    }
    return referents;
}

auto ForwardRank(const Forward& graph) -> std::vector<uint32_t>
{
    const auto k_Count = static_cast<uint32_t>(graph.m_Blocks.size());
    std::vector<uint32_t> order;
    std::vector<bool> seen(k_Count, false);
    std::vector<std::pair<uint32_t, size_t>> stack{{0, 0}};
    seen[0] = true;
    while (!stack.empty())
    {
        auto& [at, child] = stack.back();
        const auto k_Successors = graph.BlockSuccessors(at);
        if (child < k_Successors.size())
        {
            const uint32_t k_To = k_Successors[k_Successors.size() - 1 - child++];
            if (!seen[k_To])
            {
                seen[k_To] = true;
                stack.emplace_back(k_To, 0);
            }
            continue;
        }
        order.push_back(at);
        stack.pop_back();
    }
    std::vector<uint32_t> rank(k_Count, UINT32_MAX);
    for (size_t i = 0; i < order.size(); ++i)
    {
        rank[order[i]] = static_cast<uint32_t>(order.size() - 1 - i);
    }
    return rank;
}

} // namespace Agni::BorrowCfg
