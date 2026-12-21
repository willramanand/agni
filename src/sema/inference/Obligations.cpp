#include "sema/inference/Obligations.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "sema/inference/WorkBudget.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{

void NormalizeSlots(std::vector<size_t>& slots)
{
    std::sort(slots.begin(), slots.end());
    slots.erase(std::unique(slots.begin(), slots.end()), slots.end());
}

} // namespace

void ObligationQueue::RecordUndo(const Obligation& ob, bool waitSlotsChanged)
{
    UndoEntry entry;
    entry.m_Id = ob.m_Id;
    entry.m_PrevReady = ob.m_Ready;
    entry.m_PrevDone = ob.m_Done;
    entry.m_PrevRetryCount = ob.m_RetryCount;
    entry.m_PrevPendingCount = m_PendingCount;
    entry.m_WaitSlotsChanged = waitSlotsChanged;
    if (waitSlotsChanged)
    {
        entry.m_PrevWaitSlots = ob.m_WaitSlots;
    }
    m_UndoLog.push_back(std::move(entry));
}

void ObligationQueue::SubscribeSlots(ObligationId id, const std::vector<size_t>& slots)
{
    for (const size_t k_Slot : slots)
    {
        auto& list = m_Waiters[k_Slot];
        const auto k_Pos = std::lower_bound(list.begin(), list.end(), id);
        if (k_Pos == list.end() || *k_Pos != id)
        {
            list.insert(k_Pos, id);
        }
    }
}

void ObligationQueue::UnsubscribeSlots(ObligationId id, const std::vector<size_t>& slots)
{
    for (const size_t k_Slot : slots)
    {
        const auto k_It = m_Waiters.find(k_Slot);
        if (k_It == m_Waiters.end())
        {
            continue;
        }
        auto& list = k_It->second;
        list.erase(std::remove(list.begin(), list.end(), id), list.end());
        if (list.empty())
        {
            m_Waiters.erase(k_It);
        }
    }
}

auto ObligationQueue::Add(ObligationKind kind, Span span, std::vector<size_t> waitSlots, uint64_t payload,
                          InferenceStats* stats, const InferenceLimits* limits) -> std::optional<ObligationId>
{
    const size_t k_NextPending = m_PendingCount + 1;
    if (stats && limits && !stats->TryConsumeObligation(*limits, k_NextPending))
    {
        return std::nullopt;
    }
    if (limits && k_NextPending > limits->m_MaxPendingObligations)
    {
        return std::nullopt;
    }

    NormalizeSlots(waitSlots);
    const ObligationId k_Id = m_Obligations.size();
    const bool k_ReadyNow = waitSlots.empty();

    Obligation ob;
    ob.m_Id = k_Id;
    ob.m_Kind = kind;
    ob.m_Span = span;
    ob.m_WaitSlots = std::move(waitSlots);
    ob.m_Ready = k_ReadyNow;
    ob.m_Done = false;
    ob.m_RetryCount = 0;
    ob.m_Payload = payload;

    m_Obligations.push_back(std::move(ob));
    ++m_PendingCount;

    if (k_ReadyNow)
    {
        m_ReadyQueue.push_back(k_Id);
    }
    else
    {
        SubscribeSlots(k_Id, m_Obligations[k_Id].m_WaitSlots);
    }
    return k_Id;
}

void ObligationQueue::WakeSlot(size_t slot)
{
    const auto k_It = m_Waiters.find(slot);
    if (k_It == m_Waiters.end())
    {
        return;
    }
    const std::vector<ObligationId> k_Ids = k_It->second;
    for (const ObligationId k_Id : k_Ids)
    {
        if (k_Id >= m_Obligations.size())
        {
            continue;
        }
        Obligation& ob = m_Obligations[k_Id];
        if (ob.m_Done || ob.m_Ready)
        {
            continue;
        }
        RecordUndo(ob, false);
        ob.m_Ready = true;
        m_ReadyQueue.push_back(k_Id);
    }
}

auto ObligationQueue::TakeReady() -> std::vector<ObligationId>
{
    std::vector<ObligationId> ready;
    ready.reserve(m_ReadyQueue.size());
    for (const ObligationId k_Id : m_ReadyQueue)
    {
        if (k_Id >= m_Obligations.size())
        {
            continue;
        }
        Obligation& ob = m_Obligations[k_Id];
        if (ob.m_Done || !ob.m_Ready)
        {
            continue;
        }
        RecordUndo(ob, false);
        ob.m_Ready = false;
        ready.push_back(k_Id);
    }
    m_ReadyQueue.clear();
    return ready;
}

void ObligationQueue::Complete(ObligationId id)
{
    if (id >= m_Obligations.size())
    {
        return;
    }
    Obligation& ob = m_Obligations[id];
    if (ob.m_Done)
    {
        return;
    }
    RecordUndo(ob, false);
    ob.m_Done = true;
    ob.m_Ready = false;
    if (m_PendingCount > 0)
    {
        --m_PendingCount;
    }
    UnsubscribeSlots(id, ob.m_WaitSlots);
}

auto ObligationQueue::Requeue(ObligationId id, std::vector<size_t> waitSlots, InferenceStats* stats,
                              const InferenceLimits* limits) -> bool
{
    if (id >= m_Obligations.size())
    {
        return false;
    }
    Obligation& ob = m_Obligations[id];
    if (ob.m_Done)
    {
        return false;
    }
    if (stats)
    {
        stats->RecordObligationRetry();
        if (limits && !stats->TryConsumeConstraintFiring(*limits))
        {
            return false;
        }
    }

    NormalizeSlots(waitSlots);
    RecordUndo(ob, true);
    UnsubscribeSlots(id, ob.m_WaitSlots);
    ob.m_WaitSlots = std::move(waitSlots);
    ++ob.m_RetryCount;

    if (ob.m_WaitSlots.empty())
    {
        ob.m_Ready = true;
        m_ReadyQueue.push_back(id);
    }
    else
    {
        ob.m_Ready = false;
        SubscribeSlots(id, ob.m_WaitSlots);
    }
    return true;
}

auto ObligationQueue::Get(ObligationId id) const noexcept -> const Obligation*
{
    return id < m_Obligations.size() ? &m_Obligations[id] : nullptr;
}

auto ObligationQueue::TakeMark() const -> Mark
{
    return Mark{m_Obligations.size(), m_UndoLog.size(), m_ReadyQueue, m_PendingCount};
}

void ObligationQueue::Rollback(const Mark& mark)
{
    while (m_UndoLog.size() > mark.m_UndoCount)
    {
        const UndoEntry k_Entry = std::move(m_UndoLog.back());
        m_UndoLog.pop_back();
        if (k_Entry.m_Id < m_Obligations.size())
        {
            Obligation& ob = m_Obligations[k_Entry.m_Id];
            if (k_Entry.m_WaitSlotsChanged)
            {
                UnsubscribeSlots(k_Entry.m_Id, ob.m_WaitSlots);
                ob.m_WaitSlots = k_Entry.m_PrevWaitSlots;
                if (!k_Entry.m_PrevDone)
                {
                    SubscribeSlots(k_Entry.m_Id, ob.m_WaitSlots);
                }
            }
            else if (ob.m_Done && !k_Entry.m_PrevDone)
            {
                SubscribeSlots(k_Entry.m_Id, ob.m_WaitSlots);
            }
            ob.m_Ready = k_Entry.m_PrevReady;
            ob.m_Done = k_Entry.m_PrevDone;
            ob.m_RetryCount = k_Entry.m_PrevRetryCount;
        }
        m_PendingCount = k_Entry.m_PrevPendingCount;
    }

    while (m_Obligations.size() > mark.m_ObligationCount)
    {
        const Obligation& ob = m_Obligations.back();
        UnsubscribeSlots(ob.m_Id, ob.m_WaitSlots);
        m_Obligations.pop_back();
    }

    m_ReadyQueue = mark.m_ReadyQueue;
    m_PendingCount = mark.m_PendingCount;
}

void ObligationQueue::Clear()
{
    m_Obligations.clear();
    m_Waiters.clear();
    m_ReadyQueue.clear();
    m_UndoLog.clear();
    m_PendingCount = 0;
}

} // namespace Agni
