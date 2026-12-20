#include "base/concurrency/Jobserver.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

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
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
auto JobserverDisabled() -> bool
{
    const auto k_Val = TryEnvironmentValue("AGNI_INTERNAL_JOBSERVER");
    return k_Val && *k_Val && (**k_Val == "0" || **k_Val == "off");
}

auto MaxGlobalJobs(bool& custom) -> size_t
{
    if (const auto k_Env = TryAgniEnv("MAX_GLOBAL_JOBS"); k_Env && *k_Env && !(*k_Env)->empty())
    {
        if (const auto k_Parsed = Agni::ParseCount(**k_Env); k_Parsed && *k_Parsed > 0)
        {
            custom = true;
            return std::clamp<size_t>(*k_Parsed, 1, 1024);
        }
    }
    custom = false;
    const size_t k_Avail = AvailableCpus();
    const size_t k_Headroom = k_Avail > 2 ? k_Avail - 2 : k_Avail;
    return std::max<size_t>(1, std::min(k_Headroom, PhysicalCpus()));
}

auto DefaultJobserverDir(bool custom, size_t cap) -> Fs::path
{
    if (const auto k_OverrideDir = TryEnvironmentValue("AGNI_INTERNAL_JOBSERVER_DIR");
        k_OverrideDir && *k_OverrideDir && !(*k_OverrideDir)->empty())
    {
        return Fs::path(**k_OverrideDir);
    }
    const std::string k_Leaf = custom ? ("agni-jobserver-v1-" + std::to_string(cap)) : std::string("agni-jobserver-v1");
#ifdef _WIN32
    if (const auto k_Local = TryEnvironmentValue("LOCALAPPDATA"); k_Local && *k_Local && !(*k_Local)->empty())
    {
        return Fs::path(**k_Local) / "agni" / k_Leaf;
    }
    std::error_code ec;
    const Fs::path k_Temp = Fs::temp_directory_path(ec);
    if (ec || k_Temp.empty())
    {
        return {};
    }
    return k_Temp / k_Leaf;
#else
    if (const auto k_Xdg = TryEnvironmentValue("XDG_RUNTIME_DIR"); k_Xdg && *k_Xdg && !(*k_Xdg)->empty())
    {
        return Fs::path(**k_Xdg) / k_Leaf;
    }
    if (const auto k_Home = TryEnvironmentValue("HOME"); k_Home && *k_Home && !(*k_Home)->empty())
    {
        return Fs::path(**k_Home) / ".cache" / "agni" / (k_Leaf + "-" + std::to_string(::geteuid()));
    }
    return Fs::path("/tmp") / (k_Leaf + "-" + std::to_string(::geteuid()));
#endif
}

auto EnsureSafeLockDir(const Fs::path& dir) -> bool
{
    if (dir.empty())
    {
        return false;
    }
#ifdef _WIN32
    std::error_code ec;
    Fs::create_directories(dir, ec);
    if (ec)
    {
        return false;
    }
    const DWORD k_Attrs = GetFileAttributesW(dir.c_str());
    return k_Attrs != INVALID_FILE_ATTRIBUTES && (k_Attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
           (k_Attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
#else
    std::error_code ec;
    if (const auto k_Parent = dir.parent_path(); !k_Parent.empty())
    {
        Fs::create_directories(k_Parent, ec);
        if (ec)
        {
            return false;
        }
    }
    const bool k_Created = ::mkdir(dir.c_str(), 0700) == 0;
    if (!k_Created && errno != EEXIST)
    {
        return false;
    }
    if (k_Created)
    {
        (void)::chmod(dir.c_str(), 0700);
    }
    struct stat st{};
    if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid())
    {
        return false;
    }
    if ((st.st_mode & 0022U) != 0)
    {
        if (::chmod(dir.c_str(), 0700) != 0 || ::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) ||
            st.st_uid != ::geteuid() || (st.st_mode & 0022U) != 0)
        {
            return false;
        }
    }
    return true;
#endif
}

// True when `dir` is our own directory that stays group / other writable after
// chmod 0700: a filesystem without POSIX modes (WSL /mnt/c, some network
// mounts) reports 0777 whatever chmod sets, so ensure_safe_lock_dir refuses it
// and the jobserver is off.
auto LockDirNotPrivate([[maybe_unused]] const Fs::path& dir) -> bool
{
#ifdef _WIN32
    return false;
#else
    struct stat st{};
    return !dir.empty() && ::lstat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == ::geteuid() &&
           (st.st_mode & 0022U) != 0;
#endif
}

#ifdef _WIN32
using LockHandle = HANDLE;
inline auto InvalidLockHandle() noexcept -> LockHandle
{
    return INVALID_HANDLE_VALUE;
}

auto OpenSlotFile(const Fs::path& path) -> LockHandle
{
    HANDLE h =
        CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE)
    {
        return INVALID_HANDLE_VALUE;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
    {
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

auto TryLockSlotFile(LockHandle h) -> bool
{
    OVERLAPPED ov{};
    return LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov) != 0;
}

void UnlockSlotFile(LockHandle h)
{
    OVERLAPPED ov{};
    UnlockFileEx(h, 0, 1, 0, &ov);
}

void CloseSlotFile(LockHandle h)
{
    if (h != INVALID_HANDLE_VALUE)
    {
        CloseHandle(h);
    }
}
#else
using LockHandle = int;
inline auto InvalidLockHandle() noexcept -> LockHandle
{
    return -1;
}

auto OpenSlotFile(const Fs::path& path) -> LockHandle
{
    int fd = -1;
    do
    {
        fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
    {
        return -1;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
    {
        ::close(fd);
        return -1;
    }
    return fd;
}

auto TryLockSlotFile(LockHandle fd) -> bool
{
    int status = 0;
    do
    {
        status = ::flock(fd, LOCK_EX | LOCK_NB);
    } while (status != 0 && errno == EINTR);
    return status == 0;
}

void UnlockSlotFile(LockHandle fd)
{
    int status = 0;
    do
    {
        status = ::flock(fd, LOCK_UN);
    } while (status != 0 && errno == EINTR);
}

void CloseSlotFile(LockHandle fd)
{
    if (fd >= 0)
    {
        ::close(fd);
    }
}
#endif

struct SlotState
{
    LockHandle m_Handle = InvalidLockHandle();
    bool m_InUse = false;
    bool m_Unusable = false;
};

} // namespace
struct Jobserver::Impl
{
    Fs::path m_Dir;
    size_t m_Cap = 0;
    bool m_Custom = false;
    bool m_Active = false;
    std::mutex m_Mutex;
    std::atomic<size_t> m_NextHint{0};
    std::vector<SlotState> m_Slots;

    Impl(Fs::path dirIn, size_t capIn, bool customIn)
        : m_Dir(std::move(dirIn)), m_Cap(capIn), m_Custom(customIn), m_Active(capIn > 0 && EnsureSafeLockDir(m_Dir)),
          m_Slots(m_Active ? capIn : 0)
    {
    }

    ~Impl()
    {
        for (auto& slot : m_Slots)
        {
            if (slot.m_Handle != InvalidLockHandle())
            {
                if (slot.m_InUse)
                {
                    UnlockSlotFile(slot.m_Handle);
                }
                CloseSlotFile(slot.m_Handle);
                slot.m_Handle = InvalidLockHandle();
            }
        }
    }

    auto TryLockSlot(size_t k) -> bool
    {
        auto& slot = m_Slots[k];
        if (slot.m_InUse || slot.m_Unusable)
        {
            return false;
        }
        if (slot.m_Handle == InvalidLockHandle())
        {
            slot.m_Handle = OpenSlotFile(m_Dir / ("slot-" + std::to_string(k) + ".lock"));
            if (slot.m_Handle == InvalidLockHandle())
            {
                slot.m_Unusable = true;
                return false;
            }
        }
        if (TryLockSlotFile(slot.m_Handle))
        {
            slot.m_InUse = true;
            return true;
        }
        return false;
    }
};

Jobserver::Jobserver(Fs::path dir, size_t capacity, bool customCap)
    : m_Impl(std::make_unique<Impl>(std::move(dir), capacity, customCap))
{
}

Jobserver::~Jobserver() = default;

auto Jobserver::Capacity() const noexcept -> size_t
{
    return m_Impl ? m_Impl->m_Cap : 0;
}

auto Jobserver::Enabled() const noexcept -> bool
{
    return m_Impl && m_Impl->m_Active;
}

auto Jobserver::CustomCapacity() const noexcept -> bool
{
    return m_Impl && m_Impl->m_Custom;
}

auto Jobserver::TryAcquireOne() -> std::optional<size_t>
{
    if (!Enabled() || m_Impl->m_Cap == 0)
    {
        return std::nullopt;
    }
    const std::lock_guard k_Lock(m_Impl->m_Mutex);
    const size_t k_Start = m_Impl->m_NextHint.fetch_add(1, std::memory_order_relaxed) % m_Impl->m_Cap;
    for (size_t offset = 0; offset < m_Impl->m_Cap; ++offset)
    {
        const size_t k_K = (k_Start + offset) % m_Impl->m_Cap;
        if (m_Impl->TryLockSlot(k_K))
        {
            return k_K;
        }
    }
    return std::nullopt;
}

void Jobserver::ReleaseOne(size_t slot)
{
    if (!Enabled())
    {
        return;
    }
    const std::lock_guard k_Lock(m_Impl->m_Mutex);
    if (slot < m_Impl->m_Slots.size() && m_Impl->m_Slots[slot].m_Handle != InvalidLockHandle() &&
        m_Impl->m_Slots[slot].m_InUse)
    {
        UnlockSlotFile(m_Impl->m_Slots[slot].m_Handle);
        m_Impl->m_Slots[slot].m_InUse = false;
    }
}

auto DefaultJobserver() -> Jobserver&
{
    static Jobserver instance = []()
    {
        if (JobserverDisabled())
        {
            return Jobserver(Fs::path{}, 0, false);
        }
        bool custom = false;
        const size_t k_Cap = MaxGlobalJobs(custom);
        return Jobserver(DefaultJobserverDir(custom, k_Cap), k_Cap, custom);
    }();
    static const bool k_Warned = []
    {
        if (JobserverDisabled() || instance.Enabled() || instance.Capacity() == 0)
        {
            return false;
        }
        bool custom = false;
        const size_t k_Cap = MaxGlobalJobs(custom);
        const Fs::path k_Dir = DefaultJobserverDir(custom, k_Cap);
        if (!LockDirNotPrivate(k_Dir))
        {
            return false;
        }
        // Refusing a shared dir is right (another user could hold every slot), but
        // silently dropping the global job cap surprises: say why, once per
        // process.
        std::fprintf(stderr,
                     "warning: jobserver directory %s stays writable by others "
                     "after chmod 0700 "
                     "(filesystem without POSIX modes?); the cross-process job "
                     "limit is off\n",
                     k_Dir.string().c_str());
        return true;
    }();
    (void)k_Warned;
    return instance;
}
JobserverSlot::JobserverSlot(size_t wanted) : JobserverSlot(DefaultJobserver(), wanted)
{
}

JobserverSlot::JobserverSlot(Jobserver& server, size_t wanted) : m_Server(&server)
{
    if (wanted == 0)
    {
        return;
    }
    if (!m_Server->Enabled())
    {
        m_FallbackCount = wanted;
        return;
    }
    auto& impl = *m_Server->m_Impl;
    const size_t k_Target = std::min(wanted, impl.m_Cap);
    m_Held.reserve(k_Target);
    const std::lock_guard k_Lock(impl.m_Mutex);
    for (size_t k = 0; k < impl.m_Cap && m_Held.size() < k_Target; ++k)
    {
        if (impl.TryLockSlot(k))
        {
            m_Held.push_back(k);
        }
    }
}

JobserverSlot::~JobserverSlot()
{
    if (!m_Server || !m_Server->Enabled() || m_Held.empty())
    {
        return;
    }
    auto& impl = *m_Server->m_Impl;
    const std::lock_guard k_Lock(impl.m_Mutex);
    for (const size_t k_K : m_Held)
    {
        if (k_K < impl.m_Slots.size() && impl.m_Slots[k_K].m_Handle != InvalidLockHandle() && impl.m_Slots[k_K].m_InUse)
        {
            UnlockSlotFile(impl.m_Slots[k_K].m_Handle);
            impl.m_Slots[k_K].m_InUse = false;
        }
    }
}

auto JobserverSlot::Count() const noexcept -> size_t
{
    return m_Server && m_Server->Enabled() ? m_Held.size() : m_FallbackCount;
}

} // namespace Agni
