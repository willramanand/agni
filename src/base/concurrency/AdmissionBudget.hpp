#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>

namespace Agni
{

enum class ResourceClass : std::uint8_t
{
    General,
    FrontendBody,
    BorrowCheck,
    FastCodegen,
    LlvmCodegen,
    Linker,
};

[[nodiscard]]
auto ResourceClassName(ResourceClass cls) noexcept -> const char*;

[[nodiscard]]
auto EstimatedTransientBytes(ResourceClass cls) noexcept -> std::uint64_t;

[[nodiscard]]
auto CoopAdmissionEnabled() noexcept -> bool;

[[nodiscard]]
auto MicroBatchEnabled() noexcept -> bool;

struct AdmissionStats
{
    std::size_t m_CpuCapacity = 0;
    std::uint64_t m_TransientMemoryCapacityBytes = 0;
    std::size_t m_ActiveCpuPermits = 0;
    std::size_t m_PeakCpuPermits = 0;
    std::uint64_t m_ActiveTransientBytes = 0;
    std::uint64_t m_PeakTransientBytes = 0;
    std::uint64_t m_TotalLeases = 0;
    std::uint64_t m_MemoryClampedLeases = 0;
    std::uint64_t m_ForwardProgressFallbacks = 0;
};

class AdmissionBudget;

class AdmissionLease
{
public:
    AdmissionLease() noexcept = default;
    ~AdmissionLease() noexcept;

    AdmissionLease(const AdmissionLease&) = delete;
    auto operator=(const AdmissionLease&) -> AdmissionLease& = delete;

    AdmissionLease(AdmissionLease&& other) noexcept;
    auto operator=(AdmissionLease&& other) noexcept -> AdmissionLease&;

    [[nodiscard]]
    auto Workers() const noexcept -> std::size_t
    {
        return m_Workers;
    }

    [[nodiscard]]
    auto ReservedBytes() const noexcept -> std::uint64_t
    {
        return m_ReservedBytes;
    }

    [[nodiscard]]
    auto MemoryClamped() const noexcept -> bool
    {
        return m_MemoryClamped;
    }

    [[nodiscard]]
    auto ForwardProgressFallback() const noexcept -> bool
    {
        return m_ForwardProgressFallback;
    }

    void Release() noexcept;

private:
    friend class AdmissionBudget;

    AdmissionLease(AdmissionBudget* owner, std::size_t workers, std::uint64_t reservedBytes, bool memoryClamped,
                   bool forwardProgressFallback) noexcept;

    AdmissionBudget* m_Owner = nullptr;
    std::size_t m_Workers = 0;
    std::uint64_t m_ReservedBytes = 0;
    bool m_MemoryClamped = false;
    bool m_ForwardProgressFallback = false;
};

class AdmissionBudget
{
public:
    AdmissionBudget(std::size_t cpuCapacity, std::uint64_t transientMemoryBytes,
                    std::uint64_t serialHeadroomBytes = 0) noexcept;

    AdmissionBudget(const AdmissionBudget&) = delete;
    auto operator=(const AdmissionBudget&) -> AdmissionBudget& = delete;
    AdmissionBudget(AdmissionBudget&&) = delete;
    auto operator=(AdmissionBudget&&) -> AdmissionBudget& = delete;

    [[nodiscard]]
    auto Acquire(ResourceClass cls, std::size_t requestedWorkers, std::size_t readyTasks) noexcept -> AdmissionLease;

    [[nodiscard]]
    auto LinkerThreadBudget(std::size_t requestedThreads) const noexcept -> std::size_t;

    [[nodiscard]]
    auto Snapshot() const noexcept -> AdmissionStats;

    void ResetPeaksForRequest() noexcept;

private:
    friend class AdmissionLease;

    void ReleaseInternal(std::size_t workers, std::uint64_t reservedBytes) noexcept;

    std::size_t m_CpuCapacity = 1;
    std::uint64_t m_TransientMemoryCapacityBytes = 0;
    std::uint64_t m_SerialHeadroomBytes = 0;
    mutable std::mutex m_Mutex;
    std::size_t m_ActiveCpuPermits = 0;
    std::size_t m_PeakCpuPermits = 0;
    std::uint64_t m_ActiveTransientBytes = 0;
    std::uint64_t m_PeakTransientBytes = 0;
    std::uint64_t m_TotalLeases = 0;
    std::uint64_t m_MemoryClampedLeases = 0;
    std::uint64_t m_ForwardProgressFallbacks = 0;
};

[[nodiscard]]
auto DefaultAdmissionBudget() -> AdmissionBudget&;

} // namespace Agni
