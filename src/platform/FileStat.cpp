#include "platform/FileStat.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <sys/stat.h>
#endif

namespace Agni
{

namespace Fs = std::filesystem;

auto QueryFileStat(const Fs::path& file) -> std::optional<FileStatMeta>
{
#ifdef _WIN32
    const HANDLE k_Handle =
        CreateFileW(file.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (k_Handle == INVALID_HANDLE_VALUE)
    {
        return std::nullopt;
    }
    struct Closer
    {
        HANDLE m_Handle;
        ~Closer()
        {
            CloseHandle(m_Handle);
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
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(k_Handle, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
    {
        return std::nullopt;
    }
    const auto k_FiletimeToUnixNs = [](uint64_t ft100) -> int64_t
    {
        constexpr uint64_t k_UnixEpochTicks = 116444736000000000ULL;
        if (ft100 >= k_UnixEpochTicks &&
            (ft100 - k_UnixEpochTicks) <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) / 100ULL)
        {
            return static_cast<int64_t>((ft100 - k_UnixEpochTicks) * 100ULL);
        }
        return 0;
    };
    FileStatMeta meta;
    // Prefer 128-bit FILE_ID_INFO (ReFS / NTFS) when supported, falling back to
    // 64-bit BY_HANDLE_FILE_INFORMATION on older filesystems.
    FILE_ID_INFO fid{};
    if (GetFileInformationByHandleEx(k_Handle, FileIdInfo, &fid, sizeof fid))
    {
        meta.m_Dev = static_cast<uint64_t>(fid.VolumeSerialNumber);
        uint64_t lo = 0;
        uint64_t hi = 0;
        for (size_t b = 0; b < 8; ++b)
        {
            lo |= static_cast<uint64_t>(fid.FileId.Identifier[b]) << (8U * b);
            hi |= static_cast<uint64_t>(fid.FileId.Identifier[8 + b]) << (8U * b);
        }
        meta.m_FileIdLo = lo;
        meta.m_FileIdHi = hi;
    }
    else
    {
        meta.m_Dev = static_cast<uint64_t>(info.dwVolumeSerialNumber);
        meta.m_FileIdLo =
            (static_cast<uint64_t>(info.nFileIndexHigh) << 32U) | static_cast<uint64_t>(info.nFileIndexLow);
        meta.m_FileIdHi = 0;
    }
    meta.m_Size = (static_cast<uint64_t>(info.nFileSizeHigh) << 32U) | static_cast<uint64_t>(info.nFileSizeLow);
    FILE_BASIC_INFO basic{};
    if (GetFileInformationByHandleEx(k_Handle, FileBasicInfo, &basic, sizeof basic))
    {
        meta.m_MtimeNs = basic.LastWriteTime.QuadPart > 0
                             ? k_FiletimeToUnixNs(static_cast<uint64_t>(basic.LastWriteTime.QuadPart))
                             : 0;
        meta.m_CtimeNs =
            basic.ChangeTime.QuadPart > 0 ? k_FiletimeToUnixNs(static_cast<uint64_t>(basic.ChangeTime.QuadPart)) : 0;
    }
    else
    {
        const uint64_t k_Ft100 = (static_cast<uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32U) |
                                 static_cast<uint64_t>(info.ftLastWriteTime.dwLowDateTime);
        meta.m_MtimeNs = k_FiletimeToUnixNs(k_Ft100);
        meta.m_CtimeNs = 0;
    }
    return meta;
#else
    struct stat st{};
    if (::lstat(file.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
    {
        return std::nullopt;
    }
    const auto k_TimespecToNs = [](int64_t sec, int64_t nsec) -> int64_t
    {
        if (sec > 0 && sec < std::numeric_limits<int64_t>::max() / 1'000'000'000LL)
        {
            return sec * 1'000'000'000LL + nsec;
        }
        return 0;
    };
    FileStatMeta meta;
    meta.m_Dev = static_cast<uint64_t>(st.st_dev);
    meta.m_FileIdLo = static_cast<uint64_t>(st.st_ino);
    meta.m_FileIdHi = 0;
    meta.m_Size = static_cast<uint64_t>(st.st_size);
#if defined(__APPLE__)
    meta.m_MtimeNs =
        k_TimespecToNs(static_cast<int64_t>(st.st_mtimespec.tv_sec), static_cast<int64_t>(st.st_mtimespec.tv_nsec));
    meta.m_CtimeNs =
        k_TimespecToNs(static_cast<int64_t>(st.st_ctimespec.tv_sec), static_cast<int64_t>(st.st_ctimespec.tv_nsec));
#else
    meta.m_MtimeNs = k_TimespecToNs(static_cast<int64_t>(st.st_mtim.tv_sec), static_cast<int64_t>(st.st_mtim.tv_nsec));
    meta.m_CtimeNs = k_TimespecToNs(static_cast<int64_t>(st.st_ctim.tv_sec), static_cast<int64_t>(st.st_ctim.tv_nsec));
#endif
    return meta;
#endif
}

} // namespace Agni
