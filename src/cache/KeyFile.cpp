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
#include <optional>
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
#include <cwctype>
#include <memory>
#else
#include <fcntl.h>
#include <sys/file.h>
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
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    const DWORD k_Status =
        GetNamedSecurityInfoW(key.c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                              &owner, nullptr, &dacl, nullptr, &descriptor);
    if (k_Status == ERROR_FILE_NOT_FOUND || k_Status == ERROR_PATH_NOT_FOUND)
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
    const std::unique_ptr<void, decltype(&LocalFree)> k_DescGuard(descriptor, &LocalFree);
    const PSID k_UserSid = UserSid(*user);
    if (k_UserSid == nullptr)
    {
        return std::unexpected("cannot read the user SID of the process token");
    }
    if (owner == nullptr || !EqualSid(owner, k_UserSid))
    {
        return std::unexpected("refusing to use cache key " + key.string() +
                               ": owned by another account; remove it so a new key can be "
                               "created");
    }
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    if (!GetSecurityDescriptorControl(descriptor, &control, &revision) || (control & SE_DACL_PROTECTED) == 0)
    {
        return std::unexpected("refusing to use cache key " + key.string() +
                               ": DACL is not protected against inheritance; remove it so a new key can be created");
    }
    BOOL daclPresent = FALSE;
    PACL daclPtr = nullptr;
    BOOL daclDefaulted = FALSE;
    if (!GetSecurityDescriptorDacl(descriptor, &daclPresent, &daclPtr, &daclDefaulted) || !daclPresent ||
        daclPtr == nullptr)
    {
        return std::unexpected("refusing to use cache key " + key.string() +
                               ": missing or null DACL; remove it so a new key can be created");
    }
    ACL_SIZE_INFORMATION sizeInfo{};
    if (!GetAclInformation(daclPtr, &sizeInfo, sizeof(sizeInfo), AclSizeInformation))
    {
        return std::unexpected("refusing to use cache key " + key.string() +
                               ": cannot inspect DACL; remove it so a new key can be created");
    }
    for (DWORD i = 0; i < sizeInfo.AceCount; ++i)
    {
        LPVOID rawAce = nullptr;
        if (!GetAce(daclPtr, i, &rawAce) || rawAce == nullptr)
        {
            return std::unexpected("refusing to use cache key " + key.string() +
                                   ": cannot inspect access-control entry; remove it so a new key can be created");
        }
        const auto* header = static_cast<const ACE_HEADER*>(rawAce);
        if (header->AceSize < sizeof(ACE_HEADER))
        {
            return std::unexpected("refusing to use cache key " + key.string() +
                                   ": malformed access-control entry; remove it so a new key can be created");
        }
        if (header->AceType == ACCESS_DENIED_ACE_TYPE)
        {
            if (header->AceSize < sizeof(ACCESS_DENIED_ACE))
            {
                return std::unexpected("refusing to use cache key " + key.string() +
                                       ": malformed access-control entry; remove it so a new key can be created");
            }
            continue;
        }
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE || header->AceSize < sizeof(ACCESS_ALLOWED_ACE))
        {
            return std::unexpected("refusing to use cache key " + key.string() +
                                   ": unsupported or malformed access-control entry; remove it so a new key can be "
                                   "created");
        }
        const auto* allowed = static_cast<const ACCESS_ALLOWED_ACE*>(rawAce);
        constexpr size_t k_SidOffset = offsetof(ACCESS_ALLOWED_ACE, SidStart);
        const auto k_AceSize = static_cast<size_t>(header->AceSize);
        if (k_AceSize < k_SidOffset)
        {
            return std::unexpected("refusing to use cache key " + key.string() +
                                   ": malformed access-control entry; remove it so a new key can be created");
        }
        const size_t k_SidSize = k_AceSize - k_SidOffset;
        BYTE sidCopy[SECURITY_MAX_SID_SIZE]{};
        if (k_SidSize == 0 || k_SidSize > sizeof(sidCopy))
        {
            return std::unexpected("refusing to use cache key " + key.string() +
                                   ": malformed access-control entry; remove it so a new key can be created");
        }
        std::memcpy(sidCopy, &allowed->SidStart, k_SidSize);
        if (!IsValidSid(sidCopy) || GetLengthSid(sidCopy) > k_SidSize)
        {
            return std::unexpected("refusing to use cache key " + key.string() +
                                   ": malformed access-control entry; remove it so a new key can be created");
        }
        if (!EqualSid(sidCopy, k_UserSid))
        {
            return std::unexpected("refusing to use cache key " + key.string() +
                                   ": accessible to another account or group; remove it so a new key can be created");
        }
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

#ifdef _WIN32
void AppendBytes(std::vector<unsigned char>& out, const void* data, size_t size)
{
    const size_t k_Old = out.size();
    out.resize(k_Old + size);
    if (size > 0)
    {
        std::memcpy(out.data() + k_Old, data, size);
    }
}

void AppendLowerWide(std::vector<unsigned char>& out, const std::wstring& text)
{
    for (const wchar_t k_Ch : text)
    {
        const auto k_Lower = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(k_Ch)));
        AppendBytes(out, &k_Lower, sizeof(k_Lower));
    }
}

auto MutexNameForKey(const Fs::path& keyPath) -> std::expected<std::wstring, std::string>
{
    std::vector<unsigned char> material;
    if (const auto k_DirId = GetFileIdentity(keyPath.parent_path()))
    {
        AppendBytes(material, &k_DirId->m_Volume, sizeof(k_DirId->m_Volume));
        AppendBytes(material, k_DirId->m_Id.data(), k_DirId->m_Id.size());
    }
    else
    {
        std::error_code ec;
        const Fs::path k_Norm = Fs::weakly_canonical(keyPath.parent_path(), ec);
        AppendLowerWide(material, (ec ? keyPath.parent_path() : k_Norm).wstring());
    }
    material.push_back(0);
    AppendLowerWide(material, keyPath.filename().wstring());
    if (material.size() > ULONG_MAX)
    {
        return std::unexpected("cache key path exceeds supported length");
    }

    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
    {
        return std::unexpected("cannot open SHA-256 provider for cache key lock");
    }
    struct AlgGuard
    {
        BCRYPT_ALG_HANDLE m_Alg;
        ~AlgGuard()
        {
            BCryptCloseAlgorithmProvider(m_Alg, 0);
        }
    } const k_AlgGuard{alg};

    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) != 0)
    {
        return std::unexpected("cannot create SHA-256 hash for cache key lock");
    }
    struct HashGuard
    {
        BCRYPT_HASH_HANDLE m_Hash;
        ~HashGuard()
        {
            BCryptDestroyHash(m_Hash);
        }
    } const k_HashGuard{hash};

    std::array<unsigned char, 32> digest{};
    if (BCryptHashData(hash, material.data(), static_cast<ULONG>(material.size()), 0) != 0 ||
        BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) != 0)
    {
        return std::unexpected("cannot hash cache key path for lock");
    }
    std::wstring lockName = L"Local\\agni-cache-key-";
    static constexpr wchar_t k_Digits[] = L"0123456789abcdef";
    for (const unsigned char k_Byte : digest)
    {
        lockName.push_back(k_Digits[static_cast<unsigned>(k_Byte) >> 4U]);
        lockName.push_back(k_Digits[static_cast<unsigned>(k_Byte) & 15U]);
    }
    return lockName;
}
#endif

// Cross-process / cross-thread serialization for cache key creation and repair
// without leaving an extra lock file beside the key.
// Windows: owner-only named mutex keyed by directory FileIdentity + filename.
// POSIX: advisory flock() on the validated key directory descriptor.
class KeyPublishLock
{
public:
    [[nodiscard]]
    static auto TryAcquire(const Fs::path& keyPath) -> std::expected<std::optional<KeyPublishLock>, std::string>
    {
        const Fs::path k_Dir = keyPath.parent_path();
        if (k_Dir.empty())
        {
            return std::unexpected("cannot lock cache key without parent directory: " + keyPath.string());
        }
#ifdef _WIN32
        const auto k_Name = MutexNameForKey(keyPath);
        if (!k_Name)
        {
            return std::unexpected(k_Name.error());
        }
        const auto k_Sddl = KeyFileSddl();
        if (!k_Sddl)
        {
            return std::unexpected(k_Sddl.error());
        }
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(k_Sddl->c_str(), SDDL_REVISION_1, &descriptor,
                                                                  nullptr))
        {
            return std::unexpected("cannot build the cache key lock security descriptor");
        }
        const std::unique_ptr<void, decltype(&LocalFree)> k_DescGuard(descriptor, &LocalFree);
        SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
        HANDLE mutex = CreateMutexW(&attributes, FALSE, k_Name->c_str());
        if (mutex == nullptr)
        {
            const DWORD k_Err = GetLastError();
            return std::unexpected("cannot create lock for cache key " + keyPath.string() + " (error " +
                                   std::to_string(k_Err) + ")");
        }
        DWORD wait = WaitForSingleObject(mutex, 2000);
        if (wait == WAIT_TIMEOUT)
        {
            std::fprintf(stderr, "waiting for lock %s\n", keyPath.string().c_str());
            std::fflush(stderr);
            wait = WaitForSingleObject(mutex, INFINITE);
        }
        if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED)
        {
            CloseHandle(mutex);
            return std::unexpected("cannot lock cache key " + keyPath.string());
        }
        return std::optional<KeyPublishLock>(KeyPublishLock(mutex));
#else
        int dirFd = -1;
        do
        {
            dirFd = ::open(k_Dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        } while (dirFd < 0 && errno == EINTR);
        if (dirFd < 0)
        {
            if (errno == ENOENT)
            {
                return std::optional<KeyPublishLock>(std::nullopt);
            }
            return std::unexpected("cannot open cache key directory " + k_Dir.string() + ": " + std::strerror(errno));
        }
        struct stat info{};
        if (::fstat(dirFd, &info) != 0)
        {
            const int k_Err = errno;
            ::close(dirFd);
            return std::unexpected("cannot inspect cache key directory " + k_Dir.string() + ": " +
                                   std::strerror(k_Err));
        }
        if (info.st_uid != ::geteuid())
        {
            ::close(dirFd);
            return std::unexpected("refusing to use cache key directory " + k_Dir.string() + ": owned by another user" +
                                   ForeignOwnerFix("directory"));
        }
        if ((static_cast<unsigned>(info.st_mode) & 022U) != 0)
        {
            ::close(dirFd);
            return std::unexpected("refusing to use cache key directory " + k_Dir.string() +
                                   ": writable by other users (mode " + OctalMode(info.st_mode) +
                                   "); make it owner-only (chmod 700) or remove it");
        }
        const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (true)
        {
            int status = 0;
            do
            {
                status = ::flock(dirFd, LOCK_EX | LOCK_NB);
            } while (status != 0 && errno == EINTR);
            if (status == 0)
            {
                break;
            }
            if (errno != EWOULDBLOCK)
            {
                const int k_Err = errno;
                ::close(dirFd);
                return std::unexpected("cannot lock cache key directory " + k_Dir.string() + ": " +
                                       std::strerror(k_Err));
            }
            if (std::chrono::steady_clock::now() >= k_Deadline)
            {
                std::fprintf(stderr, "waiting for lock %s\n", k_Dir.string().c_str());
                std::fflush(stderr);
                do
                {
                    status = ::flock(dirFd, LOCK_EX);
                } while (status != 0 && errno == EINTR);
                if (status != 0)
                {
                    const int k_Err = errno;
                    ::close(dirFd);
                    return std::unexpected("cannot lock cache key directory " + k_Dir.string() + ": " +
                                           std::strerror(k_Err));
                }
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return std::optional<KeyPublishLock>(KeyPublishLock(dirFd));
#endif
    }

    KeyPublishLock(const KeyPublishLock&) = delete;
    auto operator=(const KeyPublishLock&) -> KeyPublishLock& = delete;

    KeyPublishLock(KeyPublishLock&& other) noexcept : m_Handle(other.m_Handle)
    {
#ifdef _WIN32
        other.m_Handle = nullptr;
#else
        other.m_Handle = -1;
#endif
    }

    auto operator=(KeyPublishLock&& other) noexcept -> KeyPublishLock&
    {
        if (this == &other)
        {
            return *this;
        }
        Release();
        m_Handle = other.m_Handle;
#ifdef _WIN32
        other.m_Handle = nullptr;
#else
        other.m_Handle = -1;
#endif
        return *this;
    }

    ~KeyPublishLock()
    {
        Release();
    }

private:
#ifdef _WIN32
    explicit KeyPublishLock(HANDLE handle) noexcept : m_Handle(handle)
    {
    }
    void Release() noexcept
    {
        if (m_Handle != nullptr)
        {
            ReleaseMutex(m_Handle);
            CloseHandle(m_Handle);
            m_Handle = nullptr;
        }
    }
    HANDLE m_Handle = nullptr;
#else
    explicit KeyPublishLock(int handle) noexcept : m_Handle(handle)
    {
    }
    void Release() noexcept
    {
        if (m_Handle >= 0)
        {
            ::flock(m_Handle, LOCK_UN);
            ::close(m_Handle);
            m_Handle = -1;
        }
    }
    int m_Handle = -1;
#endif
};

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
        if (errno != EOPNOTSUPP && errno != ENOTSUP && errno != ENOSYS && errno != EPERM && errno != EMLINK &&
            errno != EXDEV && errno != EINVAL)
        {
            return std::unexpected("cannot publish cache key " + target.string() + ": " + std::strerror(errno));
        }
        // File systems without hard links: caller holds KeyPublishLock so
        // checking absence before rename preserves single-winner semantics.
        struct stat existing{};
        if (::lstat(target.c_str(), &existing) == 0)
        {
            return Published::Lost;
        }
        if (errno != ENOENT)
        {
            return std::unexpected("cannot inspect cache key " + target.string() + ": " + std::strerror(errno));
        }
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
        auto lockRes = KeyPublishLock::TryAcquire(k_Path);
        if (!lockRes)
        {
            return std::unexpected(lockRes.error());
        }
        if (!*lockRes)
        {
            continue; // directory vanished before locking; retry creation
        }
        // Revalidate under the publication lock so concurrent creation or
        // repair converges on one committed generation.
        if (auto ok = TryRequireNoLinks(k_Location->m_Base, k_Location->m_Relative, "cache key"); !ok)
        {
            return std::unexpected(ok.error());
        }
        const auto k_LockedState = ReadKey(k_Path, key);
        if (!k_LockedState)
        {
            return std::unexpected(k_LockedState.error());
        }
        if (*k_LockedState == KeyState::Valid)
        {
            return key;
        }
        busy = *k_LockedState == KeyState::Busy;
        if (busy)
        {
            denied = 0;
            lockRes->reset();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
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
        const auto k_Published = Publish(temp, k_Path, *k_LockedState == KeyState::WrongSize, denied);
        if (!k_Published)
        {
            std::error_code ignored;
            Fs::remove(temp, ignored);
            return std::unexpected(k_Published.error());
        }
        result = *k_Published;
        std::error_code ignored;
        Fs::remove(temp, ignored); // still there after link() or a lost race
        if (result == Published::Done)
        {
            const auto k_Verify = ReadKey(k_Path, key);
            if (!k_Verify)
            {
                return std::unexpected(k_Verify.error());
            }
            if (*k_Verify == KeyState::Valid)
            {
                return key;
            }
            busy = *k_Verify == KeyState::Busy;
        }
        lockRes->reset();
        // D62: a denied replace is a lost race (a reader holds the old key open
        // without FILE_SHARE_DELETE, or another process is publishing): retried
        // like any lost race. Only a denial that lasts to the last round is
        // reported as one (read-only file, ACL).
        if (result != Published::Done || busy)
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
