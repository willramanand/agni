#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

#include "source/Span.hpp"

namespace Agni
{

struct InferenceLimits;
struct InferenceStats;

enum class ObligationKind : uint8_t
{
    DeferredCall,
    DeferredClosure,
    DeferredNumeric,
    DeferredContextual
};

using ObligationId = size_t;

struct Obligation
{
    ObligationId m_Id = 0;
    ObligationKind m_Kind = ObligationKind::DeferredCall;
    Span m_Span{};
    std::vector<size_t> m_WaitSlots;
    bool m_Ready = false;
    bool m_Done = false;
    size_t m_RetryCount = 0;
    uint64_t m_Payload = 0;
};

// Deterministic dependency-keyed obligation queue with snapshot/rollback for isolated probes (§6.1, S02).
class ObligationQueue
{
public:
    struct Mark
    {
        size_t m_ObligationCount = 0;
        size_t m_UndoCount = 0;
        std::vector<ObligationId> m_ReadyQueue;
        size_t m_PendingCount = 0;
    };

    auto Add(ObligationKind kind, Span span, std::vector<size_t> waitSlots, uint64_t payload = 0,
             InferenceStats* stats = nullptr, const InferenceLimits* limits = nullptr) -> std::optional<ObligationId>;

    void WakeSlot(size_t slot);

    auto TakeReady() -> std::vector<ObligationId>;

    void Complete(ObligationId id);

    auto Requeue(ObligationId id, std::vector<size_t> waitSlots, InferenceStats* stats = nullptr,
                 const InferenceLimits* limits = nullptr) -> bool;

    [[nodiscard]]
    auto PendingCount() const noexcept -> size_t
    {
        return m_PendingCount;
    }

    [[nodiscard]]
    auto Empty() const noexcept -> bool
    {
        return m_PendingCount == 0;
    }

    [[nodiscard]]
    auto Get(ObligationId id) const noexcept -> const Obligation*;

    [[nodiscard]]
    auto TakeMark() const -> Mark;

    void Rollback(const Mark& mark);

    void Clear();

private:
    struct UndoEntry
    {
        ObligationId m_Id = 0;
        std::vector<size_t> m_PrevWaitSlots;
        bool m_PrevReady = false;
        bool m_PrevDone = false;
        size_t m_PrevRetryCount = 0;
        size_t m_PrevPendingCount = 0;
        bool m_WaitSlotsChanged = false;
    };

    void RecordUndo(const Obligation& ob, bool waitSlotsChanged);
    void SubscribeSlots(ObligationId id, const std::vector<size_t>& slots);
    void UnsubscribeSlots(ObligationId id, const std::vector<size_t>& slots);

    std::vector<Obligation> m_Obligations;
    std::map<size_t, std::vector<ObligationId>> m_Waiters;
    std::vector<ObligationId> m_ReadyQueue;
    std::vector<UndoEntry> m_UndoLog;
    size_t m_PendingCount = 0;
};

} // namespace Agni
