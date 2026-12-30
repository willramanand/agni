#include "cache/StdlibFiles.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "platform/Files.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <process.h>
#include <windows.h> // IWYU pragma: keep

// The SDK time declarations require the types in windows.h first.
#include <sysinfoapi.h>

#include <chrono>
#include <memory>
#include <thread>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace Agni::StdlibInternal
{

namespace Fs = std::filesystem;

auto UniqueTempSuffix() -> std::string
{
    static std::atomic<uint64_t> counter{0};
#ifdef _WIN32
    const auto k_Pid = static_cast<unsigned long long>(_getpid());
#else
    const auto k_Pid = static_cast<unsigned long long>(::getpid());
#endif
    return std::to_string(k_Pid) + "-" + std::to_string(++counter);
}

auto StreamRegularFile(const Fs::path& file, uint64_t limit, const Digest* productSecret, const Fs::path* copyTo,
                       uint64_t* bytesStreamed) -> std::optional<DualHash>
{
    Hasher raw;
    std::optional<Hasher> prod;
    if (productSecret)
    {
        prod.emplace(*productSecret);
        prod->Update("agni-file-1\n");
    }
#ifdef _WIN32
    const HANDLE k_Handle =
        CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (k_Handle == INVALID_HANDLE_VALUE)
    {
        return std::nullopt;
    }
    struct Closer
    {
        HANDLE m_H;
        ~Closer()
        {
            if (m_H != INVALID_HANDLE_VALUE)
            {
                CloseHandle(m_H);
            }
        }
    };
    const Closer k_Closer{k_Handle};
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (!GetFileInformationByHandleEx(k_Handle, FileAttributeTagInfo, &tag, sizeof tag) ||
        (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && IsReparseTagNameSurrogate(tag.ReparseTag)))
    {
        return std::nullopt;
    }
    HANDLE outHandle = INVALID_HANDLE_VALUE;
    Closer outCloser{INVALID_HANDLE_VALUE};
    if (copyTo)
    {
        outHandle = CreateFileW(copyTo->c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (outHandle == INVALID_HANDLE_VALUE)
        {
            return std::nullopt;
        }
        outCloser.m_H = outHandle;
    }
    constexpr DWORD k_Block = DWORD{1} << 20U;
    thread_local const std::unique_ptr<char[]> k_Buffer(new char[k_Block]);
    uint64_t total = 0;
    while (total < limit)
    {
        const auto k_Want = static_cast<DWORD>(std::min<uint64_t>(k_Block, limit - total));
        DWORD got = 0;
        if (!ReadFile(k_Handle, k_Buffer.get(), k_Want, &got, nullptr))
        {
            return std::nullopt;
        }
        if (got == 0)
        {
            break;
        }
        total += got;
        if (bytesStreamed)
        {
            *bytesStreamed += got;
        }
        raw.Update(k_Buffer.get(), got);
        if (prod)
        {
            prod->Update(k_Buffer.get(), got);
        }
        if (outHandle != INVALID_HANDLE_VALUE)
        {
            DWORD writtenTotal = 0;
            while (writtenTotal < got)
            {
                DWORD chunk = 0;
                if (!WriteFile(outHandle, k_Buffer.get() + writtenTotal, got - writtenTotal, &chunk, nullptr) ||
                    chunk == 0)
                {
                    return std::nullopt;
                }
                writtenTotal += chunk;
            }
        }
    }
    if (total == limit)
    {
        char extra = 0;
        DWORD got = 0;
        if (!ReadFile(k_Handle, &extra, 1, &got, nullptr) || got != 0)
        {
            return std::nullopt;
        }
    }
    if (outHandle != INVALID_HANDLE_VALUE)
    {
        const bool k_Closed = CloseHandle(outHandle) != 0;
        outCloser.m_H = INVALID_HANDLE_VALUE;
        if (!k_Closed)
        {
            return std::nullopt;
        }
    }
    DualHash out;
    out.m_Size = total;
    out.m_Raw = raw.GetDigest();
    if (prod)
    {
        out.m_Product = prod->GetDigest();
    }
    return out;
#else
    int fd = -1;
    do
    {
        fd = ::open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
    {
        return std::nullopt;
    }
    struct FdCloser
    {
        int m_Fd;
        explicit FdCloser(int f) : m_Fd(f)
        {
        }
        FdCloser(const FdCloser&) = delete;
        auto operator=(const FdCloser&) -> FdCloser& = delete;
        ~FdCloser()
        {
            if (m_Fd >= 0)
            {
                ::close(m_Fd);
            }
        }
    };
    const FdCloser k_InCloser{fd};
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
    {
        return std::nullopt;
    }
    int outFd = -1;
    FdCloser outCloser{-1};
    if (copyTo)
    {
        do
        {
            outFd = ::open(copyTo->c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
        } while (outFd < 0 && errno == EINTR);
        if (outFd < 0)
        {
            return std::nullopt;
        }
        outCloser.m_Fd = outFd;
    }
    std::array<char, 65536> buffer{};
    uint64_t total = 0;
    while (total < limit)
    {
        const auto k_Want = static_cast<size_t>(std::min<uint64_t>(buffer.size(), limit - total));
        ssize_t got = -1;
        do
        {
            got = ::read(fd, buffer.data(), k_Want);
        } while (got < 0 && errno == EINTR);
        if (got < 0)
        {
            return std::nullopt;
        }
        if (got == 0)
        {
            break;
        }
        total += static_cast<uint64_t>(got);
        if (bytesStreamed)
        {
            *bytesStreamed += static_cast<uint64_t>(got);
        }
        raw.Update(buffer.data(), static_cast<size_t>(got));
        if (prod)
        {
            prod->Update(buffer.data(), static_cast<size_t>(got));
        }
        if (outFd >= 0)
        {
            size_t writtenTotal = 0;
            while (writtenTotal < static_cast<size_t>(got))
            {
                const ssize_t k_Chunk =
                    ::write(outFd, buffer.data() + writtenTotal, static_cast<size_t>(got) - writtenTotal);
                if (k_Chunk < 0 && errno == EINTR)
                {
                    continue;
                }
                if (k_Chunk <= 0)
                {
                    return std::nullopt;
                }
                writtenTotal += static_cast<size_t>(k_Chunk);
            }
        }
    }
    if (total == limit)
    {
        char extra = 0;
        ssize_t got = -1;
        do
        {
            got = ::read(fd, &extra, 1);
        } while (got < 0 && errno == EINTR);
        if (got != 0)
        {
            return std::nullopt;
        }
    }
    if (outFd >= 0)
    {
        const bool k_Closed = ::close(outFd) == 0;
        outCloser.m_Fd = -1;
        if (!k_Closed)
        {
            return std::nullopt;
        }
    }
    DualHash out;
    out.m_Size = total;
    out.m_Raw = raw.GetDigest();
    if (prod)
    {
        out.m_Product = prod->GetDigest();
    }
    return out;
#endif
}

auto HashRegularFile(const Fs::path& file, uint64_t limit, const Digest* productSecret) -> std::optional<DualHash>
{
    return StreamRegularFile(file, limit, productSecret, nullptr);
}

auto AtomicPublishBestEffort(const Fs::path& staged, const Fs::path& destination) -> bool
{
    std::error_code ec;
    for (int attempt = 0;; ++attempt)
    {
        Fs::rename(staged, destination, ec);
        if (!ec)
        {
            return true;
        }
        if (attempt == 5)
        {
            break;
        }
#ifdef _WIN32
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
#else
        break;
#endif
    }
    // Fall back to publish_file (handles overwrite on Windows via
    // ReplaceFile/MoveFileEx).
    if (!TryPublishFile(staged, destination))
    {
        std::error_code ignored;
        Fs::remove(staged, ignored);
        return false;
    }
    return true;
}

auto WriteAndPublishBestEffort(const Fs::path& destination, const std::string& content) -> bool
{
    std::error_code ec;
    Fs::create_directories(destination.parent_path(), ec);
    if (ec)
    {
        return false;
    }
    const Fs::path k_Staged =
        destination.parent_path() / ("." + destination.filename().string() + ".tmp-" + UniqueTempSuffix());
    if (!TryStageFile(k_Staged, content, destination))
    {
        std::error_code ignored;
        Fs::remove(k_Staged, ignored);
        return false;
    }
    return AtomicPublishBestEffort(k_Staged, destination);
}

// Symlink-safe best-effort mtime touch so actively used cache entries stay hot
// for LRU eviction.
void TouchMtimeBestEffort(const Fs::path& file)
{
#ifdef _WIN32
    const HANDLE k_Handle =
        CreateFileW(file.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (k_Handle == INVALID_HANDLE_VALUE)
    {
        return;
    }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (GetFileInformationByHandleEx(k_Handle, FileAttributeTagInfo, &tag, sizeof tag) &&
        (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
        ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 || !IsReparseTagNameSurrogate(tag.ReparseTag)))
    {
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        SetFileTime(k_Handle, nullptr, nullptr, &ft);
    }
    CloseHandle(k_Handle);
#else
    (void)::utimensat(AT_FDCWD, file.c_str(), nullptr, AT_SYMLINK_NOFOLLOW);
#endif
}

auto ReadRegularFileBounded(const Fs::path& file, size_t limit) -> std::optional<std::string>
{
#ifdef _WIN32
    const HANDLE k_Handle =
        CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (k_Handle == INVALID_HANDLE_VALUE)
    {
        return std::nullopt;
    }
    struct Closer
    {
        HANDLE m_H;
        ~Closer()
        {
            if (m_H != INVALID_HANDLE_VALUE)
            {
                CloseHandle(m_H);
            }
        }
    };
    const Closer k_Closer{k_Handle};
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (!GetFileInformationByHandleEx(k_Handle, FileAttributeTagInfo, &tag, sizeof tag) ||
        (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && IsReparseTagNameSurrogate(tag.ReparseTag)))
    {
        return std::nullopt;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(k_Handle, &size) || size.QuadPart < 0 || static_cast<uint64_t>(size.QuadPart) > limit)
    {
        return std::nullopt;
    }
    std::string out;
    out.reserve(static_cast<size_t>(size.QuadPart));
    std::array<char, 65536> buf{};
    for (;;)
    {
        DWORD got = 0;
        if (!ReadFile(k_Handle, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr))
        {
            return std::nullopt;
        }
        if (got == 0)
        {
            break;
        }
        if (out.size() + got > limit)
        {
            return std::nullopt;
        }
        out.append(buf.data(), got);
    }
    return out;
#else
    int fd = -1;
    do
    {
        fd = ::open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
    {
        return std::nullopt;
    }
    struct FdCloser
    {
        int m_Fd;
        explicit FdCloser(int f) : m_Fd(f)
        {
        }
        FdCloser(const FdCloser&) = delete;
        auto operator=(const FdCloser&) -> FdCloser& = delete;
        ~FdCloser()
        {
            if (m_Fd >= 0)
            {
                ::close(m_Fd);
            }
        }
    };
    const FdCloser k_Closer{fd};
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || static_cast<uint64_t>(st.st_size) > limit)
    {
        return std::nullopt;
    }
    std::string out;
    out.reserve(static_cast<size_t>(st.st_size));
    std::array<char, 65536> buf{};
    for (;;)
    {
        ssize_t got = 0;
        do
        {
            got = ::read(fd, buf.data(), buf.size());
        } while (got < 0 && errno == EINTR);
        if (got < 0)
        {
            return std::nullopt;
        }
        if (got == 0)
        {
            break;
        }
        if (out.size() + static_cast<size_t>(got) > limit)
        {
            return std::nullopt;
        }
        out.append(buf.data(), static_cast<size_t>(got));
    }
    return out;
#endif
}

} // namespace Agni::StdlibInternal
