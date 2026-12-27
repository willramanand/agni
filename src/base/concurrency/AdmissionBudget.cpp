#include "base/concurrency/AdmissionBudget.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <string>

#include "base/concurrency/WorkerLimits.hpp"
#include "platform/Environment.hpp"
#include "support/count/ParseCount.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep

// The SDK declarations require the Windows types above.
#include <sysinfoapi.h>
#else
#include <unistd.h>
#endif

namespace Agni
{

namespace
{

constexpr std::uint64_t k_MiB = 1024ULL * 1024ULL;
constexpr std::uint64_t k_DefaultMinBudgetBytes = 512ULL * k_MiB;
constexpr std::uint64_t k_DefaultMaxBudgetBytes = 8192ULL * k_MiB;
constexpr std::uint64_t k_DefaultSerialHeadroomBytes = 256ULL * k_MiB;
constexpr std::uint64_t k_FallbackHostRamBytes = 2048ULL * k_MiB;

auto EnvDisabled(const char* name) noexcept -> bool
{
    const auto k_Val = TryEnvironmentValue(name);
    if (!k_Val || !*k_Val || (*k_Val)->empty())
    {
        return false;
    }
    std::string lowered = **k_Val;
    for (char& ch : lowered)
    {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return lowered == "off" || lowered == "0" || lowered == "false";
}

auto HostPhysicalMemoryBytes() noexcept -> std::uint64_t
{
#ifdef _WIN32
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status) != 0 && status.ullTotalPhys > 0)
    {
        return static_cast<std::uint64_t>(status.ullTotalPhys);
    }
#else
    const long k_Pages = ::sysconf(_SC_PHYS_PAGES);
    const long k_PageSize = ::sysconf(_SC_PAGE_SIZE);
    if (k_Pages > 0 && k_PageSize > 0)
    {
        const auto k_PagesU = static_cast<std::uint64_t>(k_Pages);
        const auto k_PageSizeU = static_cast<std::uint64_t>(k_PageSize);
        if (k_PagesU <= std::numeric_limits<std::uint64_t>::max() / k_PageSizeU)
        {
            return k_PagesU * k_PageSizeU;
        }
    }
#endif
    return k_FallbackHostRamBytes;
}

auto MakeDefaultBudget() -> AdmissionBudget
{
    const std::size_t k_CpuCapacity = std::max<std::size_t>(1, AvailableCpus());
    if (const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_TRANSIENT_MEM_MIB");
        k_Env && *k_Env && !(*k_Env)->empty())
    {
        if (const auto k_Parsed = ParseCount(**k_Env); k_Parsed && *k_Parsed > 0)
        {
            const auto k_MibCount = static_cast<std::uint64_t>(*k_Parsed);
            const std::uint64_t k_MaxMib = std::numeric_limits<std::uint64_t>::max() / k_MiB;
            const std::uint64_t k_Bytes = k_MibCount <= k_MaxMib ? k_MibCount * k_MiB : std::numeric_limits<std::uint64_t>::max();
            return AdmissionBudget(k_CpuCapacity, k_Bytes, 0);
        }
    }
    const std::uint64_t k_HostHalf = HostPhysicalMemoryBytes() / 2ULL;
    const std::uint64_t k_TransientBytes = std::clamp(k_HostHalf, k_DefaultMinBudgetBytes, k_DefaultMaxBudgetBytes);
    return AdmissionBudget(k_CpuCapacity, k_TransientBytes, k_DefaultSerialHeadroomBytes);
}

} // namespace

auto ResourceClassName(ResourceClass cls) noexcept -> const char*
{
    switch (cls)
    {
    case ResourceClass::General:
        return "general";
    case ResourceClass::FrontendBody:
        return "frontend_body";
    case ResourceClass::BorrowCheck:
        return "borrow_check";
    case ResourceClass::FastCodegen:
        return "fast_codegen";
    case ResourceClass::LlvmCodegen:
        return "llvm_codegen";
    case ResourceClass::Linker:
        return "linker";
    }
    return "general";
}

auto EstimatedTransientBytes(ResourceClass cls) noexcept -> std::uint64_t
{
    switch (cls)
    {
    case ResourceClass::General:
        return 2ULL * k_MiB;
    case ResourceClass::FrontendBody:
        return 4ULL * k_MiB;
    case ResourceClass::BorrowCheck:
        return 4ULL * k_MiB;
    case ResourceClass::FastCodegen:
        return 8ULL * k_MiB;
    case ResourceClass::LlvmCodegen:
        return 48ULL * k_MiB;
    case ResourceClass::Linker:
        return 128ULL * k_MiB;
    }
    return 2ULL * k_MiB;
}

auto CoopAdmissionEnabled() noexcept -> bool
{
    return !EnvDisabled("AGNI_INTERNAL_COOP_ADMISSION");
}

auto MicroBatchEnabled() noexcept -> bool
{
    return !EnvDisabled("AGNI_INTERNAL_MICRO_BATCH");
}

AdmissionLease::AdmissionLease(AdmissionBudget* owner, std::size_t workers, std::uint64_t reservedBytes,
                               bool memoryClamped, bool forwardProgressFallback) noexcept
    : m_Owner(owner),
      m_Workers(workers),
      m_ReservedBytes(reservedBytes),
      m_MemoryClamped(memoryClamped),
      m_ForwardProgressFallback(forwardProgressFallback)
{
}

AdmissionLease::~AdmissionLease() noexcept
{
    Release();
}

AdmissionLease::AdmissionLease(AdmissionLease&& other) noexcept
    : m_Owner(other.m_Owner),
      m_Workers(other.m_Workers),
      m_ReservedBytes(other.m_ReservedBytes),
      m_MemoryClamped(other.m_MemoryClamped),
      m_ForwardProgressFallback(other.m_ForwardProgressFallback)
{
    other.m_Owner = nullptr;
    other.m_Workers = 0;
    other.m_ReservedBytes = 0;
    other.m_MemoryClamped = false;
    other.m_ForwardProgressFallback = false;
}

auto AdmissionLease::operator=(AdmissionLease&& other) noexcept -> AdmissionLease&
{
    if (this != &other)
    {
        Release();
        m_Owner = other.m_Owner;
        m_Workers = other.m_Workers;
        m_ReservedBytes = other.m_ReservedBytes;
        m_MemoryClamped = other.m_MemoryClamped;
        m_ForwardProgressFallback = other.m_ForwardProgressFallback;
        other.m_Owner = nullptr;
        other.m_Workers = 0;
        other.m_ReservedBytes = 0;
        other.m_MemoryClamped = false;
        other.m_ForwardProgressFallback = false;
    }
    return *this;
}

void AdmissionLease::Release() noexcept
{
    if (m_Owner != nullptr)
    {
        m_Owner->ReleaseInternal(m_Workers, m_ReservedBytes);
        m_Owner = nullptr;
        m_Workers = 0;
        m_ReservedBytes = 0;
    }
}

AdmissionBudget::AdmissionBudget(std::size_t cpuCapacity, std::uint64_t transientMemoryBytes,
                                 std::uint64_t serialHeadroomBytes) noexcept
    : m_CpuCapacity(std::max<std::size_t>(1, cpuCapacity)),
      m_TransientMemoryCapacityBytes(transientMemoryBytes),
      m_SerialHeadroomBytes(serialHeadroomBytes)
{
}

auto AdmissionBudget::Acquire(ResourceClass cls, std::size_t requestedWorkers, std::size_t readyTasks) noexcept
    -> AdmissionLease
{
    if (requestedWorkers == 0 || readyTasks == 0)
    {
        return {};
    }
    const std::uint64_t k_TaskBytes = EstimatedTransientBytes(cls);
    const std::size_t k_RawWant = std::min(requestedWorkers, readyTasks);

    const std::lock_guard k_Lock(m_Mutex);
    const std::size_t k_AvailCpu = m_CpuCapacity > m_ActiveCpuPermits ? m_CpuCapacity - m_ActiveCpuPermits : 0;
    const std::uint64_t k_EffectiveMemCap = m_TransientMemoryCapacityBytes > m_SerialHeadroomBytes
                                                ? m_TransientMemoryCapacityBytes - m_SerialHeadroomBytes
                                                : 0;
    const std::uint64_t k_AvailBytes =
        k_EffectiveMemCap > m_ActiveTransientBytes ? k_EffectiveMemCap - m_ActiveTransientBytes : 0;
    const std::uint64_t k_MemFit = k_TaskBytes > 0 ? k_AvailBytes / k_TaskBytes : 0;
    const std::size_t k_MemBound = static_cast<std::size_t>(
        std::min<std::uint64_t>(k_MemFit, static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())));
    const std::size_t k_CpuBound = std::min(k_RawWant, k_AvailCpu);

    std::size_t admitted = std::min(k_CpuBound, k_MemBound);
    const bool k_MemoryClamped = admitted < k_CpuBound;
    bool forwardProgressFallback = false;
    std::uint64_t reservedBytes = 0;

    if (admitted == 0 && m_ActiveCpuPermits == 0 && k_RawWant > 0)
    {
        admitted = 1;
        forwardProgressFallback = true;
        reservedBytes = std::min(k_TaskBytes, k_AvailBytes);
    }
    else if (admitted > 0)
    {
        const auto k_AdmittedU64 = static_cast<std::uint64_t>(admitted);
        if (k_TaskBytes > 0 && k_AdmittedU64 <= std::numeric_limits<std::uint64_t>::max() / k_TaskBytes)
        {
            reservedBytes = std::min(k_AdmittedU64 * k_TaskBytes, k_AvailBytes);
        }
        else
        {
            reservedBytes = k_AvailBytes;
        }
    }

    if (k_MemoryClamped)
    {
        ++m_MemoryClampedLeases;
    }
    if (admitted == 0)
    {
        return AdmissionLease(nullptr, 0, 0, k_MemoryClamped, false);
    }

    ++m_TotalLeases;
    if (forwardProgressFallback)
    {
        ++m_ForwardProgressFallbacks;
    }
    m_ActiveCpuPermits += admitted;
    m_PeakCpuPermits = std::max(m_PeakCpuPermits, m_ActiveCpuPermits);
    m_ActiveTransientBytes += reservedBytes;
    m_PeakTransientBytes = std::max(m_PeakTransientBytes, m_ActiveTransientBytes);

    return AdmissionLease(this, admitted, reservedBytes, k_MemoryClamped, forwardProgressFallback);
}

auto AdmissionBudget::LinkerThreadBudget(std::size_t requestedThreads) const noexcept -> std::size_t
{
    if (requestedThreads <= 1)
    {
        return requestedThreads;
    }
    return std::max<std::size_t>(1, std::min(requestedThreads, m_CpuCapacity));
}

auto AdmissionBudget::Snapshot() const noexcept -> AdmissionStats
{
    const std::lock_guard k_Lock(m_Mutex);
    return AdmissionStats{
        .m_CpuCapacity = m_CpuCapacity,
        .m_TransientMemoryCapacityBytes = m_TransientMemoryCapacityBytes,
        .m_ActiveCpuPermits = m_ActiveCpuPermits,
        .m_PeakCpuPermits = m_PeakCpuPermits,
        .m_ActiveTransientBytes = m_ActiveTransientBytes,
        .m_PeakTransientBytes = m_PeakTransientBytes,
        .m_TotalLeases = m_TotalLeases,
        .m_MemoryClampedLeases = m_MemoryClampedLeases,
        .m_ForwardProgressFallbacks = m_ForwardProgressFallbacks,
    };
}

void AdmissionBudget::ResetPeaksForRequest() noexcept
{
    const std::lock_guard k_Lock(m_Mutex);
    m_PeakCpuPermits = m_ActiveCpuPermits;
    m_PeakTransientBytes = m_ActiveTransientBytes;
    m_TotalLeases = 0;
    m_MemoryClampedLeases = 0;
    m_ForwardProgressFallbacks = 0;
}

void AdmissionBudget::ReleaseInternal(std::size_t workers, std::uint64_t reservedBytes) noexcept
{
    const std::lock_guard k_Lock(m_Mutex);
    m_ActiveCpuPermits = m_ActiveCpuPermits > workers ? m_ActiveCpuPermits - workers : 0;
    m_ActiveTransientBytes = m_ActiveTransientBytes > reservedBytes ? m_ActiveTransientBytes - reservedBytes : 0;
}

auto DefaultAdmissionBudget() -> AdmissionBudget&
{
    static AdmissionBudget budget = MakeDefaultBudget();
    return budget;
}

} // namespace Agni
