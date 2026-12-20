#include "platform/Files.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "platform/Environment.hpp"

#ifdef _WIN32
#include <chrono>
#include <thread>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#endif

namespace Agni
{

namespace
{
// HX1.7: `path` (canonical) is `root` or below it, component-wise; Windows
// compares case-insensitively (the final path's case can differ from the root's
// spelling).
auto UnderRoot(const std::filesystem::path& path, const std::filesystem::path& root) -> bool
{
    auto r = root.begin();
    auto p = path.begin();
    for (; r != root.end(); ++r, ++p)
    {
        if (p == path.end())
        {
            return false;
        }
#ifdef _WIN32
        if (_wcsicmp(r->c_str(), p->c_str()) != 0)
        {
            return false;
        }
#else
        if (*r != *p)
        {
            return false;
        }
#endif
    }
    return true;
}
#ifdef _WIN32
// The handle's own path as the OS resolved it (links, junctions and swaps
// included); empty when it cannot be read.
auto HandlePath(HANDLE file) -> std::filesystem::path
{
    std::wstring buffer(512, L'\0');
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        const DWORD k_Size = GetFinalPathNameByHandleW(file, buffer.data(), static_cast<DWORD>(buffer.size()),
                                                       FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (k_Size == 0)
        {
            return {};
        }
        if (k_Size < buffer.size())
        {
            buffer.resize(k_Size);
            if (buffer.rfind(L"\\\\?\\UNC\\", 0) == 0)
            {
                return L"\\\\" + buffer.substr(8);
            }
            if (buffer.rfind(L"\\\\?\\", 0) == 0)
            {
                return buffer.substr(4);
            }
            return buffer;
        }
        buffer.assign(k_Size, L'\0');
    }
    return {};
}
#else
auto HandlePath(int file) -> std::filesystem::path
{
#if defined(__linux__)
    std::error_code error;
    const auto k_Path = std::filesystem::read_symlink("/proc/self/fd/" + std::to_string(file), error);
    return error ? std::filesystem::path() : k_Path;
#elif defined(__APPLE__)
    char buffer[PATH_MAX];
    return ::fcntl(file, F_GETPATH, buffer) == 0 ? std::filesystem::path(buffer) : std::filesystem::path();
#else
    (void)file;
    return {};
#endif
}
#endif

auto ReadBoundedIn(const std::filesystem::path& path, size_t limit, const std::filesystem::path* confine) -> BoundedRead
{
    BoundedRead result;
    // Stat first: refuse anything but a regular file before opening it (opening a
    // FIFO or a device can block or never end).
    std::error_code error;
    const auto k_Status = std::filesystem::status(path, error);
    if (error || !std::filesystem::exists(k_Status))
    {
        return result;
    }
    if (!std::filesystem::is_regular_file(k_Status))
    {
        result.m_Status = BoundedRead::Status::NotRegular;
        return result;
    }
    // The handle is re-checked after opening, so a path swapped after the stat is
    // still refused.
    const size_t k_Wanted = limit == SIZE_MAX ? limit : limit + 1;
    std::string text;
#ifdef _WIN32
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        return result;
    }
    BY_HANDLE_FILE_INFORMATION information{};
    if (GetFileType(file) != FILE_TYPE_DISK || !GetFileInformationByHandle(file, &information) ||
        (information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
    {
        CloseHandle(file);
        result.m_Status = BoundedRead::Status::NotRegular;
        return result;
    }
    if (confine)
    {
        // The opened file, not the path checked earlier: a component swapped for a
        // junction / link since then shows in the handle's final path; a second
        // name is a hard link.
        const auto k_Opened = HandlePath(file);
        const auto k_Verdict = k_Opened.empty() || !UnderRoot(k_Opened, *confine) ? BoundedRead::Status::Outside
                               : information.nNumberOfLinks != 1                  ? BoundedRead::Status::HardLink
                                                                                  : BoundedRead::Status::Ok;
        if (k_Verdict != BoundedRead::Status::Ok)
        {
            CloseHandle(file);
            result.m_Status = k_Verdict;
            return result;
        }
    }
    const auto k_Size = (uint64_t{information.nFileSizeHigh} << 32U) | uint64_t{information.nFileSizeLow};
    if (k_Size > limit)
    {
        CloseHandle(file);
        result.m_Status = BoundedRead::Status::TooLarge;
        return result;
    }
    text.resize(std::min<uint64_t>(k_Size + 1, k_Wanted));
    size_t total = 0;
    while (true)
    {
        if (total == text.size())
        {
            if (text.size() >= k_Wanted)
            {
                break;
            }
            text.resize(std::min(k_Wanted, text.size() * 2 + 4096));
        }
        DWORD chunk = 0;
        const auto k_Request = static_cast<DWORD>(std::min<size_t>(text.size() - total, 1U << 20U));
        if (!ReadFile(file, text.data() + total, k_Request, &chunk, nullptr))
        {
            CloseHandle(file);
            return result;
        }
        if (chunk == 0)
        {
            break;
        }
        total += chunk;
    }
    CloseHandle(file);
#else
    int file = -1;
    do
    {
        // Non-blocking: a FIFO swapped in after the stat must not block the open.
        // Confined: the last component must not have become a link either.
        file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK | (confine ? O_NOFOLLOW : 0));
    } while (file < 0 && errno == EINTR);
    if (file < 0)
    {
        if (confine && errno == ELOOP)
        {
            result.m_Status = BoundedRead::Status::Outside;
        }
        return result;
    }
    struct stat information{};
    if (::fstat(file, &information) != 0 || !S_ISREG(information.st_mode))
    {
        ::close(file);
        result.m_Status = BoundedRead::Status::NotRegular;
        return result;
    }
    if (confine)
    {
        const auto k_Opened = HandlePath(file);
        const auto k_Verdict = k_Opened.empty() || !UnderRoot(k_Opened, *confine) ? BoundedRead::Status::Outside
                               : information.st_nlink != 1                        ? BoundedRead::Status::HardLink
                                                                                  : BoundedRead::Status::Ok;
        if (k_Verdict != BoundedRead::Status::Ok)
        {
            ::close(file);
            result.m_Status = k_Verdict;
            return result;
        }
    }
    if (static_cast<uint64_t>(information.st_size) > limit)
    {
        ::close(file);
        result.m_Status = BoundedRead::Status::TooLarge;
        return result;
    }
    text.resize(std::min<uint64_t>(static_cast<uint64_t>(information.st_size) + 1, k_Wanted));
    size_t total = 0;
    while (true)
    {
        if (total == text.size())
        {
            if (text.size() >= k_Wanted)
            {
                break;
            }
            text.resize(std::min(k_Wanted, text.size() * 2 + 4096));
        }
        const auto k_Chunk = ::read(file, text.data() + total, text.size() - total);
        if (k_Chunk < 0 && errno == EINTR)
        {
            continue;
        }
        if (k_Chunk < 0)
        {
            ::close(file);
            return result;
        }
        if (k_Chunk == 0)
        {
            break;
        }
        total += static_cast<size_t>(k_Chunk);
    }
    ::close(file);
#endif
    // A file that grew after the size check is caught here: never more than limit
    // + 1 bytes.
    if (total > limit)
    {
        result.m_Status = BoundedRead::Status::TooLarge;
        return result;
    }
    text.resize(total);
    result.m_Status = BoundedRead::Status::Ok;
    result.m_Text = std::move(text);
    return result;
}
} // namespace
auto ReadBounded(const std::filesystem::path& path, size_t limit) -> BoundedRead
{
    return ReadBoundedIn(path, limit, nullptr);
}
auto GetFileIdentity(const std::filesystem::path& path) -> std::optional<FileIdentity>
{
    FileIdentity identity;
#ifdef _WIN32
    // As the MSVC STL's equivalent(): attributes-only open that follows links,
    // FILE_ID_INFO, else the volume serial + 64-bit index of
    // BY_HANDLE_FILE_INFORMATION.
    HANDLE file =
        CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        return std::nullopt;
    }
    FILE_ID_INFO idInfo{};
    bool known = false;
    if (GetFileInformationByHandleEx(file, FileIdInfo, &idInfo, sizeof idInfo))
    {
        identity.m_Volume = idInfo.VolumeSerialNumber;
        static_assert(sizeof idInfo.FileId.Identifier == sizeof identity.m_Id);
        std::memcpy(identity.m_Id.data(), idInfo.FileId.Identifier, identity.m_Id.size());
        known = true;
    }
    else if (GetLastError() == ERROR_INVALID_PARAMETER)
    {
        BY_HANDLE_FILE_INFORMATION information{};
        if (GetFileInformationByHandle(file, &information))
        {
            identity.m_Volume = information.dwVolumeSerialNumber;
            const uint64_t k_Index =
                (static_cast<uint64_t>(information.nFileIndexHigh) << 32U) | information.nFileIndexLow;
            std::memcpy(identity.m_Id.data(), &k_Index, sizeof k_Index);
            known = true;
        }
    }
    CloseHandle(file);
    if (!known)
    {
        return std::nullopt;
    }
#else
    struct stat information{};
    if (::stat(path.c_str(), &information) != 0)
    {
        return std::nullopt;
    }
    identity.m_Volume = static_cast<uint64_t>(information.st_dev);
    const auto k_Inode = static_cast<uint64_t>(information.st_ino);
    std::memcpy(identity.m_Id.data(), &k_Inode, sizeof k_Inode);
#endif
    return identity;
}
auto ReadBoundedConfined(const std::filesystem::path& path, size_t limit, const std::filesystem::path& root)
    -> BoundedRead
{
    return ReadBoundedIn(path, limit, &root);
}
void InternalRaceHook(const char* name)
{
    static std::atomic<bool> done{false};
    const auto k_Spec = TryEnvironmentValue(name);
    if (!k_Spec || !*k_Spec || done.exchange(true))
    {
        return;
    }
    const auto k_Bar = (*k_Spec)->find('|');
    if (k_Bar == std::string::npos)
    {
        return;
    }
    const auto k_Utf8 = [](const std::string& text)
    {
        std::u8string utf8(text.size(), u8'\0');
        if (!text.empty())
        {
            std::memcpy(utf8.data(), text.data(), text.size());
        }
        return std::filesystem::path(utf8);
    };
    const auto k_Target = k_Utf8((*k_Spec)->substr(0, k_Bar));
    std::error_code ignored;
    std::filesystem::rename(k_Target, std::filesystem::path(k_Target).concat(".gone"), ignored);
    std::filesystem::rename(k_Utf8((*k_Spec)->substr(k_Bar + 1)), k_Target, ignored);
}
auto TryReadWholeFile(const std::filesystem::path& path, size_t limit) -> std::expected<std::string, std::string>
{
    auto read = ReadBounded(path, limit);
    switch (read.m_Status)
    {
    case BoundedRead::Status::Ok:
        return std::move(read.m_Text);
    case BoundedRead::Status::TooLarge:
        return std::unexpected(path.string() + " exceeds the " + std::to_string(limit) + "-byte read limit");
    case BoundedRead::Status::NotRegular:
        return std::unexpected(path.string() + " is not a regular file");
    case BoundedRead::Status::Unreadable:
    case BoundedRead::Status::Outside:
    case BoundedRead::Status::HardLink:
        break;
    }
    return std::unexpected("cannot read " + path.string());
}
auto TryStageFile(const std::filesystem::path& staged, const std::string& text,
                  [[maybe_unused]] const std::filesystem::path& like) -> std::expected<void, std::string>
{
    // A leftover staging entry is removed by name and never followed: writing
    // through a planted symlink or hard link would overwrite whatever it points
    // at. A directory is left in place, so the exclusive create below fails
    // closed.
    std::error_code error;
    const auto k_Existing = std::filesystem::symlink_status(staged, error);
    if (!error && std::filesystem::exists(k_Existing) && !std::filesystem::is_directory(k_Existing))
    {
        std::filesystem::remove(staged, error);
    }
    const auto k_Failed = [&](const std::string& reason)
    {
        return std::unexpected("cannot stage " + staged.string() + ": " + reason);
    };
#ifdef _WIN32
    HANDLE file = CreateFileW(staged.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        return k_Failed("the file already exists or cannot be created");
    }
    size_t total = 0;
    bool written = true;
    while (written && total < text.size())
    {
        DWORD chunk = 0;
        const auto k_Request = static_cast<DWORD>(std::min<size_t>(text.size() - total, 1U << 20U));
        written = WriteFile(file, text.data() + total, k_Request, &chunk, nullptr) && chunk != 0;
        total += chunk;
    }
    written = CloseHandle(file) && written;
#else
    int file = -1;
    do
    {
        file = ::open(staged.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    } while (file < 0 && errno == EINTR);
    if (file < 0)
    {
        return k_Failed("the file already exists or cannot be created");
    }
    bool written = true;
    // The replacement keeps the target's permission bits (a 0600 lock stays
    // 0600).
    struct stat target{};
    if (::lstat(like.c_str(), &target) == 0 && S_ISREG(target.st_mode))
    {
        written = ::fchmod(file, target.st_mode & 07777U) == 0;
    }
    size_t total = 0;
    while (written && total < text.size())
    {
        const auto k_Chunk = ::write(file, text.data() + total, text.size() - total);
        if (k_Chunk < 0 && errno == EINTR)
        {
            continue;
        }
        written = k_Chunk > 0;
        total += written ? static_cast<size_t>(k_Chunk) : 0;
    }
    written = ::close(file) == 0 && written;
#endif
    if (!written)
    {
        std::filesystem::remove(staged, error);
        return k_Failed("write failed");
    }
    return {};
}
auto RemoveTreeOrWarn(const std::filesystem::path& path) -> bool
{
    std::error_code error;
    std::filesystem::remove_all(path, error);
    if (!error)
    {
        return true;
    }
    std::fprintf(stderr, "warning: could not remove %s: %s\n", path.string().c_str(), error.message().c_str());
    return false;
}
namespace
{
enum class Entry
{
    Missing,
    Plain,
    Link
};
// The entry itself, never what it points at.
auto InspectEntry(const std::filesystem::path& path) -> std::expected<Entry, std::string>
{
#ifdef _WIN32
    const DWORD k_Attributes = GetFileAttributesW(path.c_str());
    if (k_Attributes == INVALID_FILE_ATTRIBUTES)
    {
        const DWORD k_Code = GetLastError();
        if (k_Code == ERROR_FILE_NOT_FOUND || k_Code == ERROR_PATH_NOT_FOUND)
        {
            return Entry::Missing;
        }
        return std::unexpected("cannot inspect " + path.string() + " (error " + std::to_string(k_Code) + ")");
    }
    if (!(k_Attributes & FILE_ATTRIBUTE_REPARSE_POINT))
    {
        return Entry::Plain;
    }
    // Only name surrogates (symlinks, junctions, mount points) redirect to
    // another path; other tags (cloud-file placeholders, deduplication, WOF
    // compression) stay where they are. A tag that cannot be read counts as a
    // link (fail closed).
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW(path.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE)
    {
        return Entry::Link;
    }
    FindClose(find);
    return IsReparseTagNameSurrogate(data.dwReserved0) ? Entry::Link : Entry::Plain;
#else
    struct stat entry{};
    if (::lstat(path.c_str(), &entry) != 0)
    {
        if (errno == ENOENT)
        {
            return Entry::Missing;
        }
        return std::unexpected("cannot inspect " + path.string() + ": " + std::strerror(errno));
    }
    return S_ISLNK(entry.st_mode) ? Entry::Link : Entry::Plain;
#endif
}
} // namespace
auto TryRequireNoLinks(const std::filesystem::path& base, const std::filesystem::path& relative, std::string_view what)
    -> std::expected<void, std::string>
{
    auto at = base;
    for (const auto& component : relative.relative_path())
    {
        if (component.empty() || component == ".")
        {
            continue;
        }
        at = at.empty() ? component : at / component;
        const auto k_Entry = InspectEntry(at);
        if (!k_Entry)
        {
            return std::unexpected(k_Entry.error());
        }
        switch (*k_Entry)
        {
        case Entry::Missing:
            return {};
        case Entry::Link:
            return std::unexpected("refusing to use " + std::string(what) + " " + (base / relative).string() + ": " +
                                   at.string() +
                                   " is a symbolic link or junction, which could "
                                   "redirect writes and deletions "
                                   "outside this directory; remove it (a build "
                                   "directory is always a real "
                                   "directory) or choose another location");
        case Entry::Plain:
            break;
        }
    }
    return {};
}
auto SamePath(const std::filesystem::path& a, const std::filesystem::path& b) -> bool
{
    if (a == b)
    {
        return true;
    }
    std::error_code aErr;
    std::error_code bErr;
    std::error_code eqErr;
    if (std::filesystem::exists(a, aErr) && !aErr && std::filesystem::exists(b, bErr) && !bErr)
    {
        const bool k_Eq = std::filesystem::equivalent(a, b, eqErr);
        if (!eqErr)
        {
            return k_Eq;
        }
    }
    std::error_code caErr;
    std::error_code cbErr;
    const auto k_Ca = std::filesystem::weakly_canonical(a, caErr);
    const auto k_Cb = std::filesystem::weakly_canonical(b, cbErr);
    return !caErr && !cbErr && k_Ca == k_Cb;
}
auto TryWriteWholeFile(const std::filesystem::path& path, std::string_view text) -> std::expected<void, std::string>
{
    if (!path.parent_path().empty())
    {
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        if (error)
        {
            return std::unexpected("cannot create parent directory for " + path.string() + ": " + error.message());
        }
    }
    std::ofstream out(path, std::ios::binary);
    out << text;
    // Buffered data reaches the file only at close; a failed flush must not pass
    // silently.
    out.close();
    if (!out)
    {
        return std::unexpected("cannot write " + path.string());
    }
    return {};
}
auto TryPublishFile(const std::filesystem::path& staged, const std::filesystem::path& destination)
    -> std::expected<void, std::string>
{
    std::error_code error;
    std::filesystem::rename(staged, destination, error);
#ifdef _WIN32
    // Windows refuses to replace a file another process still holds open without
    // delete sharing: an executable that has just exited, an antivirus scan, an
    // indexer. Those holds are brief, so retry for up to about 3 s before
    // reporting the output as unreplaceable.
    for (int attempt = 0; error == std::errc::permission_denied && attempt < 30; ++attempt)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        error.clear();
        std::filesystem::rename(staged, destination, error);
    }
#endif
    if (error)
    {
        std::error_code ignored;
        std::filesystem::remove(staged, ignored);
        return std::unexpected("cannot replace " + destination.string() + ": " + error.message());
    }
    return {};
}
auto TryReplaceFileContents(const std::filesystem::path& path, const std::string& text)
    -> std::expected<void, std::string>
{
    auto staged = path;
    staged += ".staged";
    // The name is predictable and may sit in an untrusted tree's cache slot:
    // TryStageFile unlinks a planted link there and creates the file exclusively,
    // never writing through it.
    if (!path.parent_path().empty())
    {
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        if (error)
        {
            return std::unexpected("cannot create parent directory for " + path.string() + ": " + error.message());
        }
    }
    if (const auto k_Res = TryStageFile(staged, text, path); !k_Res)
    {
        return k_Res;
    }
    return TryPublishFile(staged, path);
}

} // namespace Agni
