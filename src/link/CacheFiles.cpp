#include "link/CacheFiles.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>

#include "platform/Files.hpp"

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace Agni
{
namespace Fs = std::filesystem;

namespace LinkInternal
{
auto BundleUniqueSuffix() -> std::string
{
    static std::atomic<std::uint64_t> counter{0};
#ifdef _WIN32
    const auto k_Pid = static_cast<unsigned long long>(_getpid());
#else
    const auto k_Pid = static_cast<unsigned long long>(::getpid());
#endif
    const auto k_Now = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto k_Seq = counter.fetch_add(1, std::memory_order_relaxed);
    return std::to_string(k_Pid) + "-" + std::to_string(k_Now) + "-" + std::to_string(k_Seq);
}

auto PublishBundleBestEffort(const Fs::path& staged, const Fs::path& dest) -> bool
{
    if (TryPublishFile(staged, dest))
    {
        return true;
    }
    std::error_code ec;
    Fs::remove(staged, ec);
    return false;
}
} // namespace LinkInternal

} // namespace Agni
