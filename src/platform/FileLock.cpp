#include "platform/FileLock.hpp"

#include <chrono>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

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
#include <unistd.h>

#include <cerrno>
#endif

namespace Agni
{

namespace
{
enum class LockAttempt
{
    Locked,
    Busy,
    Failed
};
// Polls a non-blocking lock for about 2 s, then says on stderr that this
// process is waiting (another build holds the lock) and blocks. Returns false
// if locking fails outright.
template <typename Attempt>
auto Acquire(const std::filesystem::path& path, Attempt attempt) -> bool
{
    const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (true)
    {
        const auto k_Result = attempt(false);
        if (k_Result != LockAttempt::Busy)
        {
            return k_Result == LockAttempt::Locked;
        }
        if (std::chrono::steady_clock::now() >= k_Deadline)
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::fprintf(stderr, "waiting for lock %s\n", path.string().c_str());
    std::fflush(stderr);
    return attempt(true) == LockAttempt::Locked;
}
} // namespace
auto FileLock::TryAcquire(const std::filesystem::path& path) -> std::expected<FileLock, std::string>
{
    if (!path.parent_path().empty())
    {
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        if (error)
        {
            return std::unexpected("cannot create lock directory " + path.parent_path().string() + ": " +
                                   error.message());
        }
    }
#ifdef _WIN32
    // Lock files persist: deleting one would let a waiter lock an unlinked file
    // while a newcomer locks its replacement. Sharing flags keep the file
    // openable by every concurrent build. A link planted at the lock name (it may
    // sit in an untrusted tree's `.agni/build`) is opened itself, never followed:
    // no file is created or opened at its target.
    HANDLE file =
        CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        return std::unexpected("cannot open cache lock " + path.string());
    }
    const auto k_Attempt = [&](bool wait)
    {
        OVERLAPPED region{};
        const DWORD k_Flags = LOCKFILE_EXCLUSIVE_LOCK | (wait ? 0 : LOCKFILE_FAIL_IMMEDIATELY);
        if (LockFileEx(file, k_Flags, 0, MAXDWORD, MAXDWORD, &region))
        {
            return LockAttempt::Locked;
        }
        return !wait && GetLastError() == ERROR_LOCK_VIOLATION ? LockAttempt::Busy : LockAttempt::Failed;
    };
    if (!Acquire(path, k_Attempt))
    {
        CloseHandle(file);
        return std::unexpected("cannot lock cache " + path.string());
    }
    return FileLock(file);
#else
    int file = -1;
    do
    {
        // O_NOFOLLOW: a link planted at the lock name fails closed instead of being
        // followed.
        file = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
    } while (file < 0 && errno == EINTR);
    if (file < 0)
    {
        const int k_OpenErrno = errno;
        return std::unexpected("cannot open cache lock " + path.string() +
                               (k_OpenErrno == ELOOP ? " (it is a symbolic link; remove it)" : ""));
    }
    const auto k_Attempt = [&](bool wait)
    {
        int status = 0;
        do
        {
            status = ::flock(file, LOCK_EX | (wait ? 0 : LOCK_NB));
        } while (status != 0 && errno == EINTR);
        if (status == 0)
        {
            return LockAttempt::Locked;
        }
        return !wait && errno == EWOULDBLOCK ? LockAttempt::Busy : LockAttempt::Failed;
    };
    if (!Acquire(path, k_Attempt))
    {
        ::close(file);
        return std::unexpected("cannot lock cache " + path.string());
    }
    return FileLock(file);
#endif
}
FileLock::FileLock(FileLock&& other) noexcept : m_Handle(other.m_Handle)
{
#ifdef _WIN32
    other.m_Handle = nullptr;
#else
    other.m_Handle = -1;
#endif
}
auto FileLock::operator=(FileLock&& other) noexcept -> FileLock&
{
    if (this == &other)
    {
        return *this;
    }
#ifdef _WIN32
    if (m_Handle != nullptr)
    {
        OVERLAPPED region{};
        UnlockFileEx(m_Handle, 0, MAXDWORD, MAXDWORD, &region);
        CloseHandle(m_Handle);
    }
    m_Handle = other.m_Handle;
    other.m_Handle = nullptr;
#else
    if (m_Handle >= 0)
    {
        ::flock(m_Handle, LOCK_UN);
        ::close(m_Handle);
    }
    m_Handle = other.m_Handle;
    other.m_Handle = -1;
#endif
    return *this;
}
FileLock::~FileLock()
{
#ifdef _WIN32
    if (m_Handle != nullptr)
    {
        OVERLAPPED region{};
        UnlockFileEx(m_Handle, 0, MAXDWORD, MAXDWORD, &region);
        CloseHandle(m_Handle);
    }
#else
    if (m_Handle >= 0)
    {
        ::flock(m_Handle, LOCK_UN);
        ::close(m_Handle);
    }
#endif
}

} // namespace Agni
