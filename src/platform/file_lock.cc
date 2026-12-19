#include "platform/file_lock.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace crux {

namespace {
enum class LockAttempt { Locked, Busy, Failed };
// Polls a non-blocking lock for about 2 s, then says on stderr that this process is waiting
// (another build holds the lock) and blocks. Returns false if locking fails outright.
template <typename Attempt> bool acquire(const std::filesystem::path& path, Attempt attempt) {
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + seconds(2);
    while (true) {
        const auto result = attempt(false);
        if (result != LockAttempt::Busy) {
            return result == LockAttempt::Locked;
        }
        if (steady_clock::now() >= deadline) {
            break;
        }
        std::this_thread::sleep_for(milliseconds(20));
    }
    std::fprintf(stderr, "waiting for lock %s\n", path.string().c_str());
    std::fflush(stderr);
    return attempt(true) == LockAttempt::Locked;
}
} // namespace
FileLock::FileLock(const std::filesystem::path& path) {
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path());
    }
#ifdef _WIN32
    // Lock files persist: deleting one would let a waiter lock an unlinked file while a newcomer
    // locks its replacement. Sharing flags keep the file openable by every concurrent build.
    // A link planted at the lock name (it may sit in an untrusted tree's `.agni/build`) is opened
    // itself, never followed: no file is created or opened at its target.
    HANDLE file =
        CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        throw std::runtime_error("cannot open cache lock " + path.string());
    }
    auto attempt = [&](bool wait) {
        OVERLAPPED region{};
        const DWORD flags = LOCKFILE_EXCLUSIVE_LOCK | (wait ? 0 : LOCKFILE_FAIL_IMMEDIATELY);
        if (LockFileEx(file, flags, 0, MAXDWORD, MAXDWORD, &region)) {
            return LockAttempt::Locked;
        }
        return !wait && GetLastError() == ERROR_LOCK_VIOLATION ? LockAttempt::Busy
                                                               : LockAttempt::Failed;
    };
    if (!acquire(path, attempt)) {
        CloseHandle(file);
        throw std::runtime_error("cannot lock cache " + path.string());
    }
    handle = file;
#else
    int file = -1;
    do {
        // O_NOFOLLOW: a link planted at the lock name fails closed instead of being followed.
        file = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
    } while (file < 0 && errno == EINTR);
    if (file < 0) {
        throw std::runtime_error("cannot open cache lock " + path.string() +
                                 (errno == ELOOP ? " (it is a symbolic link; remove it)" : ""));
    }
    auto attempt = [&](bool wait) {
        int status = 0;
        do {
            status = ::flock(file, LOCK_EX | (wait ? 0 : LOCK_NB));
        } while (status != 0 && errno == EINTR);
        if (status == 0) {
            return LockAttempt::Locked;
        }
        return !wait && errno == EWOULDBLOCK ? LockAttempt::Busy : LockAttempt::Failed;
    };
    if (!acquire(path, attempt)) {
        ::close(file);
        throw std::runtime_error("cannot lock cache " + path.string());
    }
    handle = file;
#endif
}
FileLock::~FileLock() {
#ifdef _WIN32
    OVERLAPPED region{};
    UnlockFileEx(handle, 0, MAXDWORD, MAXDWORD, &region);
    CloseHandle(handle);
#else
    ::flock(handle, LOCK_UN);
    ::close(handle);
#endif
}

} // namespace crux
