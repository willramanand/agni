#include "partition/QueryIndex.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "partition/Partition.hpp"
#include "platform/Environment.hpp"

namespace Agni
{

namespace
{

template <typename Callback>
void WalkBodyCalls(const Stmt& root, std::vector<const Stmt*>& stmts, std::vector<const Expr*>& exprs,
                   Callback&& onCall)
{
    stmts.clear();
    exprs.clear();
    stmts.push_back(&root);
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
                onCall(std::string_view(e->m_LinkName.Str()));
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

} // namespace

auto ParseQueryIndexMode() -> QueryIndexMode
{
    const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_QUERY_INDEX");
    if (!k_Env.has_value() || !k_Env->has_value())
    {
        return QueryIndexMode::Use;
    }
    std::string value = **k_Env;
    for (char& ch : value)
    {
        if (ch >= 'A' && ch <= 'Z')
        {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    if (value == "off" || value == "0" || value == "false")
    {
        return QueryIndexMode::Off;
    }
    if (value == "verify")
    {
        return QueryIndexMode::Verify;
    }
    return QueryIndexMode::Use;
}

auto QueryIndexModeName(QueryIndexMode mode) -> std::string_view
{
    switch (mode)
    {
    case QueryIndexMode::Off:
        return "off";
    case QueryIndexMode::Verify:
        return "verify";
    case QueryIndexMode::Use:
        return "use";
    }
    return "use";
}

auto PartitionQueryIndex::Build(const Partition& partition, QueryIndexMode mode, bool collectStats)
    -> std::shared_ptr<PartitionQueryIndex>
{
    auto index = std::make_shared<PartitionQueryIndex>();
    index->m_Mode = mode;
    index->m_CollectStats = collectStats;
    if (mode == QueryIndexMode::Off)
    {
        index->m_EdgeOffsets.push_back(0);
        return index;
    }

    const auto k_Start = std::chrono::steady_clock::now();

    std::vector<const Stmt*> stmts;
    std::vector<const Expr*> exprs;

    const auto k_CollectInlineCaller = [&](const Function* caller)
    {
        if (!caller || (caller->m_InlineHint != "inline" && caller->m_InlineHint != "always") || !caller->m_Body)
        {
            return;
        }
        WalkBodyCalls(*caller->m_Body, stmts, exprs,
                      [&](std::string_view targetLink)
                      {
                          index->m_InlineCalledLinks.insert(targetLink);
                      });
    };
    for (const auto& inst : partition.m_Instances)
    {
        k_CollectInlineCaller(inst.get());
    }
    for (const auto& entry : partition.m_Functions)
    {
        k_CollectInlineCaller(entry.second);
    }

    std::vector<std::pair<std::string_view, const Function*>> entries;
    entries.reserve(partition.m_Functions.size());
    for (const auto& [k_LinkName, k_Fn] : partition.m_Functions)
    {
        if (k_LinkName.empty() || !k_Fn)
        {
            continue;
        }
        entries.emplace_back(k_LinkName, k_Fn);
    }
    std::ranges::sort(entries,
                      [](const auto& a, const auto& b)
                      {
                          return a.first < b.first;
                      });

    const size_t k_FnCount = entries.size();
    index->m_FunctionCount = static_cast<uint64_t>(k_FnCount);
    index->m_IsClosure.assign(k_FnCount, 0);
    index->m_IsInstance.assign(k_FnCount, 0);
    index->m_ClosureSpecialized.assign(k_FnCount, 0);
    index->m_FunctionPtrs.assign(k_FnCount, nullptr);
    index->m_EdgeOffsets.resize(k_FnCount + 1, 0);
    index->m_LinkToId.reserve(k_FnCount);

    for (size_t i = 0; i < k_FnCount; ++i)
    {
        const auto k_Id = static_cast<uint32_t>(i);
        const Function* fn = entries[i].second;
        index->m_IsClosure[i] = fn->m_Closure ? 1 : 0;
        index->m_IsInstance[i] = fn->m_Instance ? 1 : 0;
        index->m_FunctionPtrs[i] = fn;
        index->m_LinkToId.emplace(entries[i].first, k_Id);
    }

    for (size_t i = 0; i < k_FnCount; ++i)
    {
        index->m_EdgeOffsets[i] = static_cast<uint32_t>(index->m_Edges.size());
        const Function* fn = entries[i].second;
        if (!fn->m_Instance || !fn->m_Body)
        {
            continue;
        }
        WalkBodyCalls(*fn->m_Body, stmts, exprs,
                      [&](std::string_view targetLink)
                      {
                          const auto k_Found = index->m_LinkToId.find(targetLink);
                          if (k_Found != index->m_LinkToId.end())
                          {
                              index->m_Edges.push_back(k_Found->second);
                          }
                      });
    }
    index->m_EdgeOffsets[k_FnCount] = static_cast<uint32_t>(index->m_Edges.size());
    index->m_EdgeCount = static_cast<uint64_t>(index->m_Edges.size());

    constexpr size_t k_MaxVisitedInstances = 16;
    std::vector<uint8_t> visitedFlag(k_FnCount, 0);
    std::vector<uint32_t> visitedList;
    std::vector<uint32_t> work;
    visitedList.reserve(k_MaxVisitedInstances);
    work.reserve(k_MaxVisitedInstances);

    for (size_t rootIdx = 0; rootIdx < k_FnCount; ++rootIdx)
    {
        if (index->m_IsInstance[rootIdx] == 0)
        {
            continue;
        }
        const auto k_RootId = static_cast<uint32_t>(rootIdx);
        visitedFlag[rootIdx] = 1;
        visitedList.push_back(k_RootId);
        work.push_back(k_RootId);
        bool foundClosure = false;
        while (!work.empty() && !foundClosure)
        {
            const uint32_t k_Cur = work.back();
            work.pop_back();
            for (const uint32_t k_CalleeId : index->EdgeSlice(k_Cur))
            {
                if (index->m_IsClosure[k_CalleeId] != 0)
                {
                    foundClosure = true;
                    break;
                }
                if (index->m_IsInstance[k_CalleeId] != 0 && visitedList.size() < k_MaxVisitedInstances &&
                    visitedFlag[k_CalleeId] == 0)
                {
                    visitedFlag[k_CalleeId] = 1;
                    visitedList.push_back(k_CalleeId);
                    work.push_back(k_CalleeId);
                }
            }
        }
        index->m_ClosureSpecialized[rootIdx] = foundClosure ? 1 : 0;
        for (const uint32_t k_VisitedId : visitedList)
        {
            visitedFlag[k_VisitedId] = 0;
        }
        visitedList.clear();
        work.clear();
    }

    const auto k_End = std::chrono::steady_clock::now();
    index->m_BuildMs = std::chrono::duration<double, std::milli>(k_End - k_Start).count();
    return index;
}

auto PartitionQueryIndex::IsCalledByInline(std::string_view linkName) const -> bool
{
    return m_InlineCalledLinks.contains(linkName);
}

auto PartitionQueryIndex::LookupClosureSpecialized(std::string_view linkName) const -> std::optional<bool>
{
    const auto k_It = m_LinkToId.find(linkName);
    if (k_It == m_LinkToId.end() || k_It->second >= m_ClosureSpecialized.size())
    {
        return std::nullopt;
    }
    return m_ClosureSpecialized[k_It->second] != 0;
}

auto PartitionQueryIndex::LookupClosureSpecializedFor(const Function& fn) const -> std::optional<bool>
{
    const auto k_It = m_LinkToId.find(fn.m_LinkName);
    if (k_It == m_LinkToId.end() || k_It->second >= m_ClosureSpecialized.size() ||
        k_It->second >= m_FunctionPtrs.size() || m_FunctionPtrs[k_It->second] != &fn)
    {
        return std::nullopt;
    }
    return m_ClosureSpecialized[k_It->second] != 0;
}

auto PartitionQueryIndex::EdgeSlice(uint32_t fnId) const -> std::span<const uint32_t>
{
    if (static_cast<size_t>(fnId) + 1 >= m_EdgeOffsets.size())
    {
        return {};
    }
    const uint32_t k_Begin = m_EdgeOffsets[fnId];
    const uint32_t k_End = m_EdgeOffsets[fnId + 1];
    if (k_Begin > k_End || k_End > m_Edges.size())
    {
        return {};
    }
    return std::span<const uint32_t>(m_Edges.data() + k_Begin, k_End - k_Begin);
}

auto PartitionQueryIndex::Snapshot() const -> QueryIndexSnapshot
{
    QueryIndexSnapshot snap;
    snap.m_Mode = std::string(QueryIndexModeName(m_Mode));
    snap.m_Functions = m_FunctionCount;
    snap.m_Edges = m_EdgeCount;
    snap.m_InlineCallerQueries = m_InlineCallerQueries.load(std::memory_order_relaxed);
    snap.m_ClosureSpecQueries = m_ClosureSpecQueries.load(std::memory_order_relaxed);
    snap.m_InlineAstWalksAvoided = m_InlineAstWalksAvoided.load(std::memory_order_relaxed);
    snap.m_ClosureAstWalksAvoided = m_ClosureAstWalksAvoided.load(std::memory_order_relaxed);
    snap.m_FallbackQueries = m_FallbackQueries.load(std::memory_order_relaxed);
    snap.m_BuildMs = m_BuildMs;
    return snap;
}

} // namespace Agni
