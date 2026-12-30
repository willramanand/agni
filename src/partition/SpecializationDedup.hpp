#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace Agni
{

enum class SpecClaimStatus : uint8_t
{
    ComputeOwner = 0, // caller owns computation and MUST call FinishSuccess or FinishFailure
    ReusedReady = 1,  // already completed successfully (outIndex populated)
    Failed = 2,       // previous owner failed; never publish pass verdict
    CycleDetected = 3 // current thread already computing this key (avoid deadlock)
};

struct SpecClaimResult
{
    SpecClaimStatus m_Status = SpecClaimStatus::Failed;
    size_t m_Index = 0;
};

// Single-flight concurrent specialization deduplicator.
// One owner computes a requested key while concurrent waiters block on a
// per-key condition variable without holding the registry mutex.
// Detects recursive same-thread requests before waiting. Failed computations
// wake all waiters and never publish a ready index.
class SpecializationDedup
{
public:
    auto Claim(std::string_view key) -> SpecClaimResult;
    void FinishSuccess(std::string_view key, size_t index);
    void FinishFailure(std::string_view key);
    void Clear();

    [[nodiscard]]
    auto DedupHitCount() const noexcept -> uint64_t;
    [[nodiscard]]
    auto CycleCount() const noexcept -> uint64_t;
    [[nodiscard]]
    auto FailureCount() const noexcept -> uint64_t;
    [[nodiscard]]
    auto UniqueCompletedCount() const noexcept -> uint64_t;

private:
    enum class SlotState : uint8_t
    {
        InProgress,
        Ready,
        Failed
    };
    struct Slot
    {
        std::mutex m_Mu;
        std::condition_variable m_Cv;
        SlotState m_State = SlotState::InProgress;
        size_t m_Index = 0;
    };
    mutable std::mutex m_RegistryMu;
    std::unordered_map<std::string, std::shared_ptr<Slot>> m_Slots;
    uint64_t m_DedupHits = 0;
    uint64_t m_Cycles = 0;
    uint64_t m_Failures = 0;
    uint64_t m_Completed = 0;
};

} // namespace Agni
