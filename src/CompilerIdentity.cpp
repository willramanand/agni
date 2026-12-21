#include "CompilerIdentity.hpp"

#include <cstdint>
#include <string>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__linux__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Agni
{
#if defined(_WIN32) || defined(__linux__)
namespace
{
constexpr std::string_view k_SectionName(".cruxid\0", 8);
constexpr std::string_view k_Signature = "CRUXID01";
constexpr size_t k_RecordSize = k_Signature.size() + k_CompilerIdSize + 1;

// Only the fixed header, section table, ELF section names and one record are
// needed. Reject unsupported and extended layouts instead of scanning the file.
class Image
{
public:
    explicit Image(const std::filesystem::path& path)
    {
#ifdef _WIN32
        // Deny writes and replacement for the lifetime of this handle.
        m_File = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                             nullptr);
        if (m_File != INVALID_HANDLE_VALUE && GetFileType(m_File) == FILE_TYPE_DISK &&
            GetFileInformationByHandle(m_File, &m_Initial) && !(m_Initial.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        {
            m_Size = (uint64_t{m_Initial.nFileSizeHigh} << 32U) | m_Initial.nFileSizeLow;
        }
#else
        m_File = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
        if (m_File >= 0 && ::fstat(m_File, &m_Initial) == 0 && S_ISREG(m_Initial.st_mode) && m_Initial.st_size > 0)
        {
            m_Size = static_cast<uint64_t>(m_Initial.st_size);
        }
#endif
    }
    Image(const Image&) = delete;
    auto operator=(const Image&) -> Image& = delete;
    ~Image()
    {
#ifdef _WIN32
        if (m_File != INVALID_HANDLE_VALUE)
        {
            CloseHandle(m_File);
        }
#else
        if (m_File >= 0)
        {
            ::close(m_File);
        }
#endif
    }
    [[nodiscard]]
    auto Current(const std::filesystem::path& path) const -> bool
    {
#ifdef _WIN32
        const Image k_Now(path);
        return m_Size != 0 && m_Size == k_Now.m_Size &&
               m_Initial.dwVolumeSerialNumber == k_Now.m_Initial.dwVolumeSerialNumber &&
               m_Initial.nFileIndexHigh == k_Now.m_Initial.nFileIndexHigh &&
               m_Initial.nFileIndexLow == k_Now.m_Initial.nFileIndexLow;
#else
        struct stat now{};
        return ::stat(path.c_str(), &now) == 0 && m_Initial.st_dev == now.st_dev && m_Initial.st_ino == now.st_ino &&
               m_Initial.st_size == now.st_size && m_Initial.st_mtim.tv_sec == now.st_mtim.tv_sec &&
               m_Initial.st_mtim.tv_nsec == now.st_mtim.tv_nsec && m_Initial.st_ctim.tv_sec == now.st_ctim.tv_sec &&
               m_Initial.st_ctim.tv_nsec == now.st_ctim.tv_nsec;
#endif
    }
    [[nodiscard]]
    auto Contains(uint64_t offset, uint64_t count) const -> bool
    {
        return offset <= m_Size && count <= m_Size - offset;
    }
    [[nodiscard]]
    auto Read(uint64_t offset, uint64_t count) const -> std::string
    {
        if (!Contains(offset, count) || count == 0 || count > 256ULL * 1024)
        {
            return {};
        }
        std::string bytes(static_cast<size_t>(count), '\0');
#ifdef _WIN32
        LARGE_INTEGER at{};
        at.QuadPart = static_cast<LONGLONG>(offset);
        DWORD got = 0;
        if (!SetFilePointerEx(m_File, at, nullptr, FILE_BEGIN) ||
            !ReadFile(m_File, bytes.data(), static_cast<DWORD>(count), &got, nullptr) || got != count)
        {
            return {};
        }
#else
        if (::pread(m_File, bytes.data(), bytes.size(), static_cast<off_t>(offset)) !=
            static_cast<ssize_t>(bytes.size()))
        {
            return {};
        }
#endif
        return bytes;
    }

private:
    uint64_t m_Size = 0;
#ifdef _WIN32
    HANDLE m_File = INVALID_HANDLE_VALUE;
    BY_HANDLE_FILE_INFORMATION m_Initial{};
#else
    int m_File = -1;
    struct stat m_Initial{};
#endif
};

// All offsets below refer to a fixed-size header or a single complete table entry.
auto Little(std::string_view bytes, size_t at, size_t width) -> uint64_t
{
    uint64_t result = 0;
    for (size_t i = 0; i < width; ++i)
    {
        result |= uint64_t{static_cast<unsigned char>(bytes[at + i])} << (8U * i);
    }
    return result;
}

#ifdef _WIN32
auto IdentityRecord(const Image& image) -> std::string
{
    const auto k_Dos = image.Read(0, 64);
    if (!k_Dos.starts_with("MZ"))
    {
        return {};
    }
    const auto k_Pe = Little(k_Dos, 60, 4);
    if (k_Pe < 64 || k_Pe > 1024ULL * 1024)
    {
        return {};
    }
    const auto k_Header = image.Read(k_Pe, 26);
    if (!k_Header.starts_with(std::string_view("PE\0\0", 4)) || Little(k_Header, 4, 2) != 0x8664 ||
        Little(k_Header, 24, 2) != 0x20b)
    {
        return {};
    }
    const auto k_Count = Little(k_Header, 6, 2);
    const auto k_OptionalSize = Little(k_Header, 20, 2);
    if (k_Count == 0 || k_Count > 96 || k_OptionalSize < 112 || k_OptionalSize > 4096)
    {
        return {};
    }
    const auto k_Sections = k_Pe + 24 + k_OptionalSize;
    const auto k_Table = image.Read(k_Sections, k_Count * 40);
    std::string record;
    for (size_t i = 0; i < k_Table.size(); i += 40)
    {
        const auto k_Entry = std::string_view(k_Table).substr(i, 40);
        if (!k_Entry.starts_with(k_SectionName))
        {
            continue;
        }
        const auto k_Raw = Little(k_Entry, 16, 4);
        const auto k_Offset = Little(k_Entry, 20, 4);
        const auto k_Flags = Little(k_Entry, 36, 4);
        if (!record.empty() || Little(k_Entry, 8, 4) != k_RecordSize || (k_Flags & 0xe0000040U) != 0x40000040U ||
            k_Offset < k_Sections + k_Table.size() || k_Raw < k_RecordSize || k_Raw > 65536 ||
            !image.Contains(k_Offset, k_Raw))
        {
            return {};
        }
        record = image.Read(k_Offset, k_RecordSize);
        if (record.empty())
        {
            return {};
        }
    }
    return record;
}
#else
auto IdentityRecord(const Image& image) -> std::string
{
    const auto k_Header = image.Read(0, 64);
    // ELF64, little endian, current version, executable or PIE.
    if (!k_Header.starts_with("\177ELF\2\1\1") || Little(k_Header, 20, 4) != 1 ||
        (Little(k_Header, 16, 2) != 2 && Little(k_Header, 16, 2) != 3) || Little(k_Header, 52, 2) != 64 ||
        Little(k_Header, 58, 2) != 64)
    {
        return {};
    }
    const auto k_Sections = Little(k_Header, 40, 8);
    const auto k_Count = Little(k_Header, 60, 2);
    const auto k_NamesIndex = Little(k_Header, 62, 2);
    if (k_Sections < 64 || k_Count == 0 || k_Count > 4096 || k_NamesIndex == 0 || k_NamesIndex >= k_Count)
    {
        return {};
    }
    const auto k_Table = image.Read(k_Sections, k_Count * 64);
    if (k_Table.empty())
    {
        return {};
    }
    const auto k_NamesEntry = std::string_view(k_Table).substr(k_NamesIndex * 64, 64);
    if (Little(k_NamesEntry, 4, 4) != 3)
    { // SHT_STRTAB
        return {};
    }
    const auto k_Names = image.Read(Little(k_NamesEntry, 24, 8), Little(k_NamesEntry, 32, 8));
    if (k_Names.empty() || k_Names.front() != '\0' || k_Names.back() != '\0')
    {
        return {};
    }
    std::string record;
    for (size_t i = 0; i < k_Table.size(); i += 64)
    {
        const auto k_Entry = std::string_view(k_Table).substr(i, 64);
        const auto k_Name = Little(k_Entry, 0, 4);
        if (k_Name >= k_Names.size())
        {
            return {};
        }
        if (!std::string_view(k_Names).substr(k_Name).starts_with(k_SectionName))
        {
            continue;
        }
        const auto k_Offset = Little(k_Entry, 24, 8);
        // Some linkers keep SHF_GNU_RETAIN from the input object.
        constexpr uint64_t k_Retain = 0x200000;
        if (!record.empty() || Little(k_Entry, 4, 4) != 1 || (Little(k_Entry, 8, 8) & ~k_Retain) != 2 ||
            Little(k_Entry, 32, 8) != k_RecordSize || k_Offset < 64)
        {
            return {};
        }
        record = image.Read(k_Offset, k_RecordSize);
        if (record.empty())
        {
            return {};
        }
    }
    return record;
}
#endif
} // namespace
#endif

auto CompilerHasIdentity(const std::filesystem::path& path, std::string_view expected) -> bool
{
#if defined(_WIN32) || defined(__linux__)
    std::error_code error;
    if (!ValidCompilerId(expected) || !std::filesystem::is_regular_file(path, error))
    {
        return false;
    }
    const Image k_Image(path);
    const auto k_Record = IdentityRecord(k_Image);
    return k_Record.size() == k_RecordSize && k_Record.starts_with(k_Signature) && k_Record.back() == '\0' &&
           std::string_view(k_Record).substr(k_Signature.size(), k_CompilerIdSize) == expected && k_Image.Current(path);
#else
    (void)path;
    (void)expected;
    return false;
#endif
}
} // namespace Agni
