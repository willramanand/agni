#pragma once

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace Agni
{

// Kernel-reclaimable per-slot file-lock jobserver (`LockFileEx` on Windows,
// `flock` on POSIX). Holding threads/processes acquire up to `wanted` exclusive
// non-blocking locks on `slot-<k>.lock` files; abnormal termination (`SIGKILL`,
// `TerminateProcess`, crash) lets the OS kernel reclaim every lock immediately
// without leaking slots.
class Jobserver
{
public:
    Jobserver(std::filesystem::path dir, std::size_t capacity, bool customCap = false);
    ~Jobserver();
    Jobserver(const Jobserver&) = delete;
    auto operator=(const Jobserver&) -> Jobserver& = delete;

    [[nodiscard]]
    auto Capacity() const noexcept -> std::size_t;
    [[nodiscard]]
    auto Enabled() const noexcept -> bool;
    [[nodiscard]]
    auto CustomCapacity() const noexcept -> bool;
    auto TryAcquireOne() -> std::optional<std::size_t>;
    void ReleaseOne(std::size_t slot);

private:
    friend class JobserverSlot;
    struct Impl;
    std::unique_ptr<Impl> m_Impl;
};

class JobserverSlot
{
public:
    explicit JobserverSlot(std::size_t wanted);
    JobserverSlot(Jobserver& server, std::size_t wanted);
    ~JobserverSlot();
    JobserverSlot(const JobserverSlot&) = delete;
    auto operator=(const JobserverSlot&) -> JobserverSlot& = delete;

    [[nodiscard]]
    auto Count() const noexcept -> std::size_t;

private:
    Jobserver* m_Server = nullptr;
    std::vector<std::size_t> m_Held;
    std::size_t m_FallbackCount = 0;
};

auto DefaultJobserver() -> Jobserver&;

} // namespace Agni
