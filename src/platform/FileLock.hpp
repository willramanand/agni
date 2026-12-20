#pragma once

#include <expected>
#include <filesystem>
#include <string>

namespace Agni
{

// Exclusive OS advisory lock (LockFileEx / flock) on a persistent lock file,
// held until destruction; the OS releases it if the process dies. Lock files
// are never deleted. A holder that waits more than about 2 s says so on stderr
// ("waiting for lock <path>").
class FileLock
{
public:
    [[nodiscard]]
    static auto TryAcquire(const std::filesystem::path& path) -> std::expected<FileLock, std::string>;
    ~FileLock();
    FileLock(const FileLock&) = delete;
    auto operator=(const FileLock&) -> FileLock& = delete;
    FileLock(FileLock&& other) noexcept;
    auto operator=(FileLock&& other) noexcept -> FileLock&;

private:
#ifdef _WIN32
    explicit FileLock(void* handle) noexcept : m_Handle(handle)
    {
    }
    void* m_Handle = nullptr; // HANDLE
#else
    explicit FileLock(int handle) noexcept : m_Handle(handle)
    {
    }
    int m_Handle = -1;
#endif
};

} // namespace Agni
