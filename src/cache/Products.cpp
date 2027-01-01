#include "cache/Products.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/ProductStream.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep

#include <memory>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#endif

namespace Agni
{

namespace Fs = std::filesystem;

namespace CacheInternal
{

auto StreamFile(Hasher& hasher, const Fs::path& file, uint64_t limit, Hasher* also, uint64_t* bytesStreamed)
    -> std::optional<Streamed>
{
#ifdef _WIN32
    // P2 b1: one handle per file (open without following a link, attribute-tag
    // query, reads in up to 1 MiB blocks) instead of a status call plus an
    // ifstream: Windows file-system calls serialize across threads, and the 1M
    // store check opens ~2000 objects. Same share mode as the ifstream (no
    // FILE_SHARE_DELETE: a concurrent replace waits, as before).
    const HANDLE k_Handle =
        CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (k_Handle == INVALID_HANDLE_VALUE)
    {
        return std::nullopt;
    }
    struct Closer
    {
        HANDLE m_Handle;
        explicit Closer(HANDLE h) : m_Handle(h)
        {
        }
        Closer(const Closer&) = delete;
        auto operator=(const Closer&) -> Closer& = delete;
        ~Closer()
        {
            CloseHandle(m_Handle);
        }
    };
    const Closer k_Closer{k_Handle};
    // symlink_status's "regular file": not a directory, not a name-surrogate
    // reparse point, and backed by disk storage.
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (GetFileType(k_Handle) != FILE_TYPE_DISK ||
        !GetFileInformationByHandleEx(k_Handle, FileAttributeTagInfo, &tag, sizeof tag) ||
        (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && IsReparseTagNameSurrogate(tag.ReparseTag)))
    {
        return std::nullopt;
    }
    // One block per thread, reused: a fresh 1 MiB allocation per file is a fresh
    // mapping (page faults + zeroing) on Windows' heap.
    constexpr DWORD k_Block = DWORD{1} << 20U;
    thread_local const std::unique_ptr<char[]> k_Buffer(new char[k_Block]);
    Streamed streamed;
    while (streamed.m_Size < limit)
    {
        const auto k_Want = static_cast<DWORD>(std::min<uint64_t>(k_Block, limit - streamed.m_Size));
        DWORD got = 0;
        if (!ReadFile(k_Handle, k_Buffer.get(), k_Want, &got, nullptr))
        {
            return std::nullopt;
        }
        if (got == 0)
        {
            break;
        }
        streamed.m_Size += got;
        if (bytesStreamed)
        {
            *bytesStreamed += got;
        }
        hasher.Update(k_Buffer.get(), got);
        if (also)
        {
            also->Update(k_Buffer.get(), got);
        }
    }
    if (streamed.m_Size == limit)
    {
        char extra = 0;
        DWORD got = 0;
        if (!ReadFile(k_Handle, &extra, 1, &got, nullptr))
        {
            return std::nullopt;
        }
        streamed.m_More = got == 1;
    }
    return streamed;
#else
    int fd = -1;
    do
    {
        // Open once without following symlinks or blocking on a FIFO; validate
        // the opened descriptor itself before reading any bytes.
        fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK | O_NOFOLLOW);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
    {
        return std::nullopt;
    }
    struct Closer
    {
        int m_Fd;
        explicit Closer(int handle) : m_Fd(handle)
        {
        }
        Closer(const Closer&) = delete;
        auto operator=(const Closer&) -> Closer& = delete;
        ~Closer()
        {
            ::close(m_Fd);
        }
    };
    const Closer k_Closer{fd};
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode))
    {
        return std::nullopt;
    }
    std::array<char, 65536> buffer{};
    Streamed streamed;
    while (streamed.m_Size < limit)
    {
        const auto k_Want = static_cast<size_t>(std::min<uint64_t>(buffer.size(), limit - streamed.m_Size));
        const ssize_t k_Got = ::read(fd, buffer.data(), k_Want);
        if (k_Got < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return std::nullopt;
        }
        if (k_Got == 0)
        {
            break;
        }
        const auto k_Count = static_cast<size_t>(k_Got);
        streamed.m_Size += k_Count;
        if (bytesStreamed)
        {
            *bytesStreamed += k_Count;
        }
        hasher.Update(buffer.data(), k_Count);
        if (also)
        {
            also->Update(buffer.data(), k_Count);
        }
    }
    if (streamed.m_Size == limit)
    {
        char extra = 0;
        ssize_t got = 0;
        do
        {
            got = ::read(fd, &extra, 1);
        } while (got < 0 && errno == EINTR);
        if (got < 0)
        {
            return std::nullopt;
        }
        streamed.m_More = (got == 1);
    }
    return streamed;
#endif
}

} // namespace CacheInternal

using CacheInternal::StreamFile;

auto ProductDigest(const Digest& secret, std::string_view bytes) -> Digest
{
    Hasher hasher(secret);
    hasher.Update("agni-file-1\n").Update(bytes);
    return hasher.GetDigest();
}
auto FileProductDigest(const Digest& secret, const Fs::path& file, uint64_t limit) -> std::optional<FileDigest>
{
    Hasher hasher(secret);
    hasher.Update("agni-file-1\n");
    const auto k_Streamed = StreamFile(hasher, file, limit);
    if (!k_Streamed || k_Streamed->m_More)
    {
        return std::nullopt;
    }
    return FileDigest{hasher.GetDigest(), k_Streamed->m_Size};
}

} // namespace Agni
