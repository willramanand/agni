#include "cache/KeyFile.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "base/Digest.hpp"
#include "platform/CacheLocation.hpp"
#include "platform/Files.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h> // IWYU pragma: keep
// windows.h first: these use its types.
#include <accctrl.h>
#include <aclapi.h>
#include <bcrypt.h>
#include <process.h>
#include <sddl.h>
#include <securitybaseapi.h>

#include <climits>
#else
#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
auto RandomBytes(unsigned char* out, size_t size) -> std::expected<void, std::string>
{
#ifdef _WIN32
    if (size > ULONG_MAX ||
        BCryptGenRandom(nullptr, out, static_cast<ULONG>(size), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
    {
        return std::unexpected("cannot draw random bytes for the cache key");
    }
#else
    while (size > 0)
    {
#ifdef __linux__
        const ssize_t k_Got = ::getrandom(out, size, 0);
        if (k_Got < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return std::unexpected(std::string("cannot draw random bytes for the cache key: ") + std::strerror(errno));
        }
        out += k_Got;
        size -= static_cast<size_t>(k_Got);
#else
        const size_t k_Chunk = size < 256 ? size : 256;
        if (::getentropy(out, k_Chunk) != 0)
        {
            return std::unexpected(std::string("cannot draw random bytes for the cache key: ") + std::strerror(errno));
        }
        out += k_Chunk;
        size -= k_Chunk;
#endif
    }
#endif
    return {};
}

auto CheckKeyDirectory(const Fs::path& directory) -> std::expected<void, std::string>;
// Missing when the key vanished (replaced concurrently: the caller re-reads);
// Busy when it cannot be inspected right now (Windows: a concurrent replace is
// in flight; retried, D63).
enum class OwnerCheck
{
    Missing,
    Busy,
    Mine
};
auto CheckKeyOwner(const Fs::path& key) -> std::expected<OwnerCheck, std::string>;

// Busy = the key exists but cannot be opened right now (Windows: a concurrent
// replace of it is in flight); the caller retries, and reports it only if it
// lasts (D63).
enum class KeyState
{
    Missing,
    WrongSize,
    Valid,
    Busy
};
auto ReadKey(const Fs::path& path, Digest& out) -> std::expected<KeyState, std::string>
{
    if (auto dirOk = CheckKeyDirectory(path.parent_path()); !dirOk)
    {
        return std::unexpected(dirOk.error());
    }
    std::error_code error;
    const auto k_Status = Fs::symlink_status(path, error);
    if (k_Status.type() == Fs::file_type::not_found)
    {
        return KeyState::Missing;
    }
    if (error)
    {
        return std::unexpected("cannot inspect cache key " + path.string() + ": " + error.message());
    }
    if (k_Status.type() != Fs::file_type::regular)
    {
        return std::unexpected("refusing to use cache key " + path.string() +
                               ": not a regular file; remove it so a new key can be created");
    }
    const auto k_Owner = CheckKeyOwner(path);
    if (!k_Owner)
    {
        return std::unexpected(k_Owner.error());
    }
    switch (*k_Owner)
    {
    case OwnerCheck::Missing:
        return KeyState::Missing;
    case OwnerCheck::Busy:
        return KeyState::Busy;
    case OwnerCheck::Mine:
        break;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        if (Fs::symlink_status(path, error).type() == Fs::file_type::not_found)
        {
            return KeyState::Missing; // replaced concurrently: retry
        }
        return KeyState::Busy;
    }
    // One byte past the key size tells an exact key from a longer file.
    constexpr size_t k_KeyBytes = Digest{}.size();
    std::array<char, k_KeyBytes + 1> buffer{};
    in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    if (in.bad())
    {
        return std::unexpected("cannot read cache key " + path.string());
    }
    if (static_cast<size_t>(in.gcount()) != k_KeyBytes)
    {
        return KeyState::WrongSize;
    }
    std::memcpy(out.data(), buffer.data(), k_KeyBytes);
    return KeyState::Valid;
}

auto CreateOwnerDirectory(const Fs::path& path) -> std::expected<void, std::string>
{
#ifdef _WIN32
    std::error_code error;
    Fs::create_directory(path, error);
    if (error)
    {
        return std::unexpected("cannot create " + path.string() + ": " + error.message());
    }
#else
    // Owner-only: other local users cannot list or plant entries next to the key.
    if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST)
    {
        return std::unexpected("cannot create " + path.string() + ": " + std::strerror(errno));
    }
#endif
    return {};
}

#ifdef _WIN32
// The process token's user: a TOKEN_USER buffer (its SID points into it).
auto ReadProcessTokenUser() -> std::expected<std::vector<unsigned char>, std::string>
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
    {
        return std::unexpected("cannot open the process token for the cache key");
    }
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<unsigned char> buffer(size);
    const bool k_HaveUser = size != 0 && GetTokenInformation(token, TokenUser, buffer.data(), size, &size);
    CloseHandle(token);
    if (!k_HaveUser)
    {
        return std::unexpected("cannot read the user of the process token");
    }
    return buffer;
}
auto UserSid(const std::vector<unsigned char>& user) -> PSID
{
    TOKEN_USER tokenUser{};
    if (user.size() < sizeof(tokenUser))
    {
        return nullptr;
    }
    std::memcpy(&tokenUser, user.data(), sizeof(tokenUser));
    return tokenUser.User.Sid;
}
#else
auto OctalMode(mode_t mode) -> std::string
{
    std::array<char, 8> text{};
    std::snprintf(text.data(), text.size(), "%04o", static_cast<unsigned>(mode) & 07777U);
    return text.data();
}

// How to recover from a key / key directory another user owns. Root (sudo
// keeping HOME) must not remove or take over the invoking user's cache: it gets
// a cache of its own instead (D62).
auto ForeignOwnerFix(const char* what) -> std::string
{
    if (::geteuid() == 0)
    {
        return std::string("; running as root: leave it in place and give root its own cache "
                           "(set XDG_CACHE_HOME, or sudo -H)");
    }
    return std::string("; remove it so a new ") + what + " can be created";
}
#endif

// D62: a key read back from disk must be the current user's alone. Another
// account's file, or on POSIX one that group / others may read or write (the
// key could be known, or swapped), is refused with how to recover, never
// silently used or replaced. POSIX also requires the key directory to be owned
// by the user and not group / world writable (anyone who can write there can
// swap the key between builds). Windows checks the key's owner (D58 sets it to
// the token user); its directory inherits %LOCALAPPDATA%'s ACL.
auto CheckKeyDirectory([[maybe_unused]] const Fs::path& directory) -> std::expected<void, std::string>
{
#ifndef _WIN32
    struct stat info{};
    if (::lstat(directory.c_str(), &info) != 0)
    {
        if (errno == ENOENT)
        {
            return {}; // created owner-only before the key is written
        }
        return std::unexpected("cannot inspect cache key directory " + directory.string() + ": " +
                               std::strerror(errno));
    }
    if (info.st_uid != ::geteuid())
    {
        return std::unexpected("refusing to use cache key directory " + directory.string() + ": owned by another user" +
                               ForeignOwnerFix("directory"));
    }
    if ((static_cast<unsigned>(info.st_mode) & 022U) != 0)
    {
        return std::unexpected("refusing to use cache key directory " + directory.string() +
                               ": writable by other users (mode " + OctalMode(info.st_mode) +
                               "); make it owner-only (chmod 700) or remove it");
    }
#endif
    return {};
}
auto CheckKeyOwner(const Fs::path& key) -> std::expected<OwnerCheck, std::string>
{
#ifdef _WIN32
    auto user = ReadProcessTokenUser();
    if (!user)
    {
        return std::unexpected(user.error());
    }
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    const DWORD k_Status = GetNamedSecurityInfoW(key.c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner,
                                                 nullptr, nullptr, nullptr, &descriptor);
    if (k_Status == ERROR_FILE_NOT_FOUND)
    {
        return OwnerCheck::Missing;
    }
    // Like the read in read_key: a key being replaced (delete pending, or held
    // without FILE_SHARE_DELETE by the replacing process) cannot be opened for a
    // moment.
    if (k_Status == ERROR_ACCESS_DENIED || k_Status == ERROR_SHARING_VIOLATION)
    {
        return OwnerCheck::Busy;
    }
    if (k_Status != ERROR_SUCCESS)
    {
        return std::unexpected("cannot read the owner of cache key " + key.string() + " (error " +
                               std::to_string(k_Status) + ")");
    }
    const PSID k_UserSid = UserSid(*user);
    const bool k_Mine = owner != nullptr && k_UserSid != nullptr && EqualSid(owner, k_UserSid);
    LocalFree(descriptor);
    if (!k_Mine)
    {
        return std::unexpected("refusing to use cache key " + key.string() +
                               ": owned by another account; remove it so a new key can be "
                               "created");
    }
    return OwnerCheck::Mine;
#else
    struct stat info{};
    if (::lstat(key.c_str(), &info) != 0)
    {
        if (errno == ENOENT)
        {
            return OwnerCheck::Missing;
        }
        return std::unexpected("cannot inspect cache key " + key.string() + ": " + std::strerror(errno));
    }
    if (info.st_uid != ::geteuid())
    {
        return std::unexpected("refusing to use cache key " + key.string() + ": owned by another user" +
                               ForeignOwnerFix("key"));
    }
    if ((static_cast<unsigned>(info.st_mode) & 077U) != 0)
    {
        return std::unexpected("refusing to use cache key " + key.string() +
                               ": readable or writable by other users (mode " + OctalMode(info.st_mode) +
                               "); remove it so a new key can be created");
    }
    return OwnerCheck::Mine;
#endif
}

#ifdef _WIN32
// SDDL for the key file: owner = the process token's user, one protected ACE
// (full access) for that user (D58).
auto KeyFileSddl() -> std::expected<std::wstring, std::string>
{
    auto user = ReadProcessTokenUser();
    if (!user)
    {
        return std::unexpected(user.error());
    }
    const PSID k_UserSid = UserSid(*user);
    LPWSTR text = nullptr;
    if (k_UserSid == nullptr || !ConvertSidToStringSidW(k_UserSid, &text))
    {
        return std::unexpected("cannot format the user SID for the cache key");
    }
    const std::wstring k_Sid = text;
    LocalFree(text);
    return L"O:" + k_Sid + L"D:P(A;;FA;;;" + k_Sid + L")";
}
#endif

// Writes `key` to a new file at `path` (which must not exist), readable and
// writable by its owner only, flushed to disk before returning.
auto WriteNewKeyFile(const Fs::path& path, const Digest& key) -> std::expected<void, std::string>
{
#ifdef _WIN32
    // Protected DACL with one ACE: full access for the current user's SID (POSIX
    // 0600), nothing inherited. Owner and ACE name the token user explicitly:
    // with OWNER RIGHTS (OW) an elevated admin token owns the file as
    // BUILTIN\Administrators, and a later non-elevated run of the same user could
    // not open the key.
    const auto k_Sddl = KeyFileSddl();
    if (!k_Sddl)
    {
        return std::unexpected(k_Sddl.error());
    }
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(k_Sddl->c_str(), SDDL_REVISION_1, &descriptor, nullptr))
    {
        return std::unexpected("cannot build the cache key security descriptor");
    }
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, &attributes, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    LocalFree(descriptor);
    if (file == INVALID_HANDLE_VALUE)
    {
        return std::unexpected("cannot create " + path.string());
    }
    DWORD written = 0;
    const bool k_Ok = WriteFile(file, key.data(), static_cast<DWORD>(key.size()), &written, nullptr) &&
                      written == key.size() && FlushFileBuffers(file);
    CloseHandle(file);
    if (!k_Ok)
    {
        return std::unexpected("cannot write " + path.string());
    }
#else
    const int k_File = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (k_File < 0)
    {
        return std::unexpected("cannot create " + path.string() + ": " + std::strerror(errno));
    }
    size_t done = 0;
    bool ok = true;
    while (ok && done < key.size())
    {
        const ssize_t k_Wrote = ::write(k_File, key.data() + done, key.size() - done);
        if (k_Wrote < 0 && errno == EINTR)
        {
            continue;
        }
        ok = k_Wrote > 0;
        done += ok ? static_cast<size_t>(k_Wrote) : 0;
    }
    ok = ok && ::fsync(k_File) == 0;
    ok = ::close(k_File) == 0 && ok;
    if (!ok)
    {
        return std::unexpected("cannot write " + path.string());
    }
#endif
    return {};
}

enum class Published
{
    Done,
    Lost,
    Denied
};
// Moves `temp` to `target`. `replace` = overwrite an existing (wrong-size)
// file; otherwise an existing target means another process published first
// (Lost). Windows refuses to replace a file another process has open, but also
// one it may never replace (read-only, denied by its ACL): Denied (error in
// `denied`); the caller re-reads and retries; only a denial that lasts to its
// last round is an error (D62).
auto Publish(const Fs::path& temp, const Fs::path& target, bool replace, [[maybe_unused]] unsigned long& denied)
    -> std::expected<Published, std::string>
{
#ifdef _WIN32
    const DWORD k_Flags = MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
    if (MoveFileExW(temp.c_str(), target.c_str(), k_Flags))
    {
        return Published::Done;
    }
    const DWORD k_Error = GetLastError();
    if (k_Error == ERROR_ALREADY_EXISTS || k_Error == ERROR_FILE_EXISTS)
    {
        return Published::Lost;
    }
    if (k_Error == ERROR_ACCESS_DENIED || k_Error == ERROR_SHARING_VIOLATION)
    {
        denied = k_Error;
        return Published::Denied;
    }
    return std::unexpected("cannot publish cache key " + target.string() + " (error " + std::to_string(k_Error) + ")");
#else
    denied = 0;
    if (!replace)
    {
        // link() never replaces: EEXIST = a concurrent creator won.
        if (::link(temp.c_str(), target.c_str()) == 0)
        {
            return Published::Done;
        }
        if (errno == EEXIST)
        {
            return Published::Lost;
        }
        // File systems without hard links: fall back to rename (last writer wins;
        // every creator re-reads, so all of them continue with the key on disk).
    }
    if (::rename(temp.c_str(), target.c_str()) != 0)
    {
        return std::unexpected("cannot publish cache key " + target.string() + ": " + std::strerror(errno));
    }
    return Published::Done;
#endif
}

auto TempSuffix() -> std::expected<std::string, std::string>
{
    std::array<unsigned char, 8> nonce{};
    if (auto ok = RandomBytes(nonce.data(), nonce.size()); !ok)
    {
        return std::unexpected(ok.error());
    }
    std::string text = ".tmp-";
#ifdef _WIN32
    text += std::to_string(_getpid());
#else
    text += std::to_string(::getpid());
#endif
    text += '-';
    for (const auto k_Byte : nonce)
    {
        static constexpr char k_Digits[] = "0123456789abcdef";
        text += k_Digits[static_cast<unsigned>(k_Byte) >> 4U];
        text += k_Digits[static_cast<unsigned>(k_Byte) & 15U];
    }
    return text;
}
} // namespace

auto LoadOrCreateCacheSecret() -> std::expected<Digest, std::string>
{
    const auto k_Location = TryLocateCacheKey();
    if (!k_Location)
    {
        return std::unexpected(k_Location.error());
    }
    const auto k_Path = k_Location->m_Base / k_Location->m_Relative;
    // Bounded: each round either returns or publishes / loses to another creator;
    // only a pathological stream of concurrent rewrites exhausts it.
    constexpr int k_Attempts = 16;
    unsigned long denied = 0; // error of the last round's denied replace, 0 = not denied (D62)
    bool busy = false;        // the last round could not open the key (D63)
    for (int attempt = 0; attempt < k_Attempts; ++attempt)
    {
        // Checked every round: a link planted between rounds is refused, not
        // followed.
        if (auto ok = TryRequireNoLinks(k_Location->m_Base, k_Location->m_Relative, "cache key"); !ok)
        {
            return std::unexpected(ok.error());
        }
        Digest key{};
        const auto k_State = ReadKey(k_Path, key);
        if (!k_State)
        {
            return std::unexpected(k_State.error());
        }
        if (*k_State == KeyState::Valid)
        {
            return key;
        }
        busy = *k_State == KeyState::Busy;
        if (busy)
        {
            denied = 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        if (*k_State == KeyState::Missing)
        {
            std::error_code error;
            Fs::create_directories(k_Location->m_Base, error);
            if (error)
            {
                return std::unexpected("cannot create " + k_Location->m_Base.string() + ": " + error.message());
            }
            if (auto ok = CreateOwnerDirectory(k_Path.parent_path()); !ok)
            {
                return std::unexpected(ok.error());
            }
            if (auto ok = TryRequireNoLinks(k_Location->m_Base, k_Location->m_Relative, "cache key"); !ok)
            {
                return std::unexpected(ok.error());
            }
            // An existing directory (mkdir EEXIST) keeps whatever mode it had.
            if (auto ok = CheckKeyDirectory(k_Path.parent_path()); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
        if (auto ok = RandomBytes(key.data(), key.size()); !ok)
        {
            return std::unexpected(ok.error());
        }
        const auto k_Suffix = TempSuffix();
        if (!k_Suffix)
        {
            return std::unexpected(k_Suffix.error());
        }
        auto temp = k_Path;
        temp += *k_Suffix;
        Published result = Published::Lost;
        denied = 0;
        if (auto ok = WriteNewKeyFile(temp, key); !ok)
        {
            std::error_code ignored;
            Fs::remove(temp, ignored);
            return std::unexpected(ok.error());
        }
        const auto k_Published = Publish(temp, k_Path, *k_State == KeyState::WrongSize, denied);
        if (!k_Published)
        {
            std::error_code ignored;
            Fs::remove(temp, ignored);
            return std::unexpected(k_Published.error());
        }
        result = *k_Published;
        std::error_code ignored;
        Fs::remove(temp, ignored); // still there after link() or a lost race
        // D62: a denied replace is a lost race (a reader holds the old key open
        // without FILE_SHARE_DELETE, or another process is publishing): retried
        // like any lost race. Only a denial that lasts to the last round is
        // reported as one (read-only file, ACL).
        if (result != Published::Done)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        // Re-read: the key every process continues with is the one on disk.
    }
    if (busy)
    {
        return std::unexpected("cannot read cache key " + k_Path.string());
    }
    if (denied != 0)
    {
        return std::unexpected("cannot replace cache key " + k_Path.string() + ": access denied (error " +
                               std::to_string(denied) + "); remove it so a new key can be created");
    }
    return std::unexpected("cannot create cache key " + k_Path.string() + ": it keeps changing (concurrent writers?)");
}

} // namespace Agni
