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
#include <windows.h>  // IWYU pragma: keep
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

namespace Agni {
namespace fs = std::filesystem;

namespace {
std::expected<void, std::string> RandomBytes(unsigned char* out, size_t size) {
#ifdef _WIN32
  if (size > ULONG_MAX ||
      BCryptGenRandom(nullptr, out, static_cast<ULONG>(size),
                      BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
    return std::unexpected("cannot draw random bytes for the cache key");
  }
#else
  while (size > 0) {
#ifdef __linux__
    const ssize_t got = ::getrandom(out, size, 0);
    if (got < 0) {
      if (errno == EINTR) {
        continue;
      }
      return std::unexpected(
          std::string("cannot draw random bytes for the cache key: ") +
          std::strerror(errno));
    }
    out += got;
    size -= static_cast<size_t>(got);
#else
    const size_t chunk = size < 256 ? size : 256;
    if (::getentropy(out, chunk) != 0) {
      return std::unexpected(
          std::string("cannot draw random bytes for the cache key: ") +
          std::strerror(errno));
    }
    out += chunk;
    size -= chunk;
#endif
  }
#endif
  return {};
}

std::expected<void, std::string> CheckKeyDirectory(const fs::path& directory);
// Missing when the key vanished (replaced concurrently: the caller re-reads);
// Busy when it cannot be inspected right now (Windows: a concurrent replace is
// in flight; retried, D63).
enum class OwnerCheck { kMissing, kBusy, kMine };
std::expected<OwnerCheck, std::string> CheckKeyOwner(const fs::path& key);

// Busy = the key exists but cannot be opened right now (Windows: a concurrent
// replace of it is in flight); the caller retries, and reports it only if it
// lasts (D63).
enum class KeyState { kMissing, kWrongSize, kValid, kBusy };
std::expected<KeyState, std::string> ReadKey(const fs::path& path, Digest& out) {
  if (auto dir_ok = CheckKeyDirectory(path.parent_path()); !dir_ok) {
    return std::unexpected(dir_ok.error());
  }
  std::error_code error;
  const auto status = fs::symlink_status(path, error);
  if (status.type() == fs::file_type::not_found) {
    return KeyState::kMissing;
  }
  if (error) {
    return std::unexpected("cannot inspect cache key " + path.string() + ": " +
                           error.message());
  }
  if (status.type() != fs::file_type::regular) {
    return std::unexpected(
        "refusing to use cache key " + path.string() +
        ": not a regular file; remove it so a new key can be created");
  }
  const auto owner = CheckKeyOwner(path);
  if (!owner) {
    return std::unexpected(owner.error());
  }
  switch (*owner) {
    case OwnerCheck::kMissing:
      return KeyState::kMissing;
    case OwnerCheck::kBusy:
      return KeyState::kBusy;
    case OwnerCheck::kMine:
      break;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    if (fs::symlink_status(path, error).type() == fs::file_type::not_found) {
      return KeyState::kMissing;  // replaced concurrently: retry
    }
    return KeyState::kBusy;
  }
  // One byte past the key size tells an exact key from a longer file.
  constexpr size_t kKeyBytes = Digest{}.size();
  std::array<char, kKeyBytes + 1> buffer{};
  in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
  if (in.bad()) {
    return std::unexpected("cannot read cache key " + path.string());
  }
  if (static_cast<size_t>(in.gcount()) != kKeyBytes) {
    return KeyState::kWrongSize;
  }
  std::memcpy(out.data(), buffer.data(), kKeyBytes);
  return KeyState::kValid;
}

std::expected<void, std::string> CreateOwnerDirectory(const fs::path& path) {
#ifdef _WIN32
  std::error_code error;
  fs::create_directory(path, error);
  if (error) {
    return std::unexpected("cannot create " + path.string() + ": " +
                           error.message());
  }
#else
  // Owner-only: other local users cannot list or plant entries next to the key.
  if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) {
    return std::unexpected("cannot create " + path.string() + ": " +
                           std::strerror(errno));
  }
#endif
  return {};
}

#ifdef _WIN32
// The process token's user: a TOKEN_USER buffer (its SID points into it).
std::expected<std::vector<unsigned char>, std::string> ReadProcessTokenUser() {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    return std::unexpected("cannot open the process token for the cache key");
  }
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  std::vector<unsigned char> buffer(size);
  const bool have_user =
      size != 0 &&
      GetTokenInformation(token, TokenUser, buffer.data(), size, &size);
  CloseHandle(token);
  if (!have_user) {
    return std::unexpected("cannot read the user of the process token");
  }
  return buffer;
}
PSID UserSid(std::vector<unsigned char>& user) {
  return reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
}
#else
std::string OctalMode(mode_t mode) {
  char text[8];
  std::snprintf(text, sizeof(text), "%04o",
                static_cast<unsigned>(mode & 07777));
  return text;
}

// How to recover from a key / key directory another user owns. Root (sudo
// keeping HOME) must not remove or take over the invoking user's cache: it gets
// a cache of its own instead (D62).
std::string ForeignOwnerFix(const char* what) {
  if (::geteuid() == 0) {
    return std::string(
        "; running as root: leave it in place and give root its own cache "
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
std::expected<void, std::string> CheckKeyDirectory(
    [[maybe_unused]] const fs::path& directory) {
#ifndef _WIN32
  struct stat info{};
  if (::lstat(directory.c_str(), &info) != 0) {
    if (errno == ENOENT) {
      return {};  // created owner-only before the key is written
    }
    return std::unexpected("cannot inspect cache key directory " +
                           directory.string() + ": " + std::strerror(errno));
  }
  if (info.st_uid != ::geteuid()) {
    return std::unexpected("refusing to use cache key directory " +
                           directory.string() + ": owned by another user" +
                           ForeignOwnerFix("directory"));
  }
  if ((info.st_mode & 022) != 0) {
    return std::unexpected(
        "refusing to use cache key directory " + directory.string() +
        ": writable by other users (mode " + OctalMode(info.st_mode) +
        "); make it owner-only (chmod 700) or remove it");
  }
#endif
  return {};
}
std::expected<OwnerCheck, std::string> CheckKeyOwner(const fs::path& key) {
#ifdef _WIN32
  auto user = ReadProcessTokenUser();
  if (!user) {
    return std::unexpected(user.error());
  }
  PSID owner = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  const DWORD status = GetNamedSecurityInfoW(
      key.c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr,
      nullptr, nullptr, &descriptor);
  if (status == ERROR_FILE_NOT_FOUND) {
    return OwnerCheck::kMissing;
  }
  // Like the read in read_key: a key being replaced (delete pending, or held
  // without FILE_SHARE_DELETE by the replacing process) cannot be opened for a
  // moment.
  if (status == ERROR_ACCESS_DENIED || status == ERROR_SHARING_VIOLATION) {
    return OwnerCheck::kBusy;
  }
  if (status != ERROR_SUCCESS) {
    return std::unexpected("cannot read the owner of cache key " +
                           key.string() + " (error " + std::to_string(status) +
                           ")");
  }
  const bool mine = owner != nullptr && EqualSid(owner, UserSid(*user));
  LocalFree(descriptor);
  if (!mine) {
    return std::unexpected(
        "refusing to use cache key " + key.string() +
        ": owned by another account; remove it so a new key can be "
        "created");
  }
  return OwnerCheck::kMine;
#else
  struct stat info{};
  if (::lstat(key.c_str(), &info) != 0) {
    if (errno == ENOENT) {
      return OwnerCheck::kMissing;
    }
    return std::unexpected("cannot inspect cache key " + key.string() + ": " +
                           std::strerror(errno));
  }
  if (info.st_uid != ::geteuid()) {
    return std::unexpected("refusing to use cache key " + key.string() +
                           ": owned by another user" + ForeignOwnerFix("key"));
  }
  if ((info.st_mode & 077) != 0) {
    return std::unexpected("refusing to use cache key " + key.string() +
                           ": readable or writable by other users (mode " +
                           OctalMode(info.st_mode) +
                           "); remove it so a new key can be created");
  }
  return OwnerCheck::kMine;
#endif
}

#ifdef _WIN32
// SDDL for the key file: owner = the process token's user, one protected ACE
// (full access) for that user (D58).
std::expected<std::wstring, std::string> KeyFileSddl() {
  auto user = ReadProcessTokenUser();
  if (!user) {
    return std::unexpected(user.error());
  }
  LPWSTR text = nullptr;
  if (!ConvertSidToStringSidW(UserSid(*user), &text)) {
    return std::unexpected("cannot format the user SID for the cache key");
  }
  const std::wstring sid = text;
  LocalFree(text);
  return L"O:" + sid + L"D:P(A;;FA;;;" + sid + L")";
}
#endif

// Writes `key` to a new file at `path` (which must not exist), readable and
// writable by its owner only, flushed to disk before returning.
std::expected<void, std::string> WriteNewKeyFile(const fs::path& path,
                                                 const Digest& key) {
#ifdef _WIN32
  // Protected DACL with one ACE: full access for the current user's SID (POSIX
  // 0600), nothing inherited. Owner and ACE name the token user explicitly:
  // with OWNER RIGHTS (OW) an elevated admin token owns the file as
  // BUILTIN\Administrators, and a later non-elevated run of the same user could
  // not open the key.
  const auto sddl = KeyFileSddl();
  if (!sddl) {
    return std::unexpected(sddl.error());
  }
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          sddl->c_str(), SDDL_REVISION_1, &descriptor, nullptr)) {
    return std::unexpected("cannot build the cache key security descriptor");
  }
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, &attributes,
                            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  LocalFree(descriptor);
  if (file == INVALID_HANDLE_VALUE) {
    return std::unexpected("cannot create " + path.string());
  }
  DWORD written = 0;
  const bool ok = WriteFile(file, key.data(), static_cast<DWORD>(key.size()),
                            &written, nullptr) &&
                  written == key.size() && FlushFileBuffers(file);
  CloseHandle(file);
  if (!ok) {
    return std::unexpected("cannot write " + path.string());
  }
#else
  const int file = ::open(
      path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (file < 0) {
    return std::unexpected("cannot create " + path.string() + ": " +
                           std::strerror(errno));
  }
  size_t done = 0;
  bool ok = true;
  while (ok && done < key.size()) {
    const ssize_t wrote = ::write(file, key.data() + done, key.size() - done);
    if (wrote < 0 && errno == EINTR) {
      continue;
    }
    ok = wrote > 0;
    done += ok ? static_cast<size_t>(wrote) : 0;
  }
  ok = ok && ::fsync(file) == 0;
  ok = ::close(file) == 0 && ok;
  if (!ok) {
    return std::unexpected("cannot write " + path.string());
  }
#endif
  return {};
}

enum class Published { kDone, kLost, kDenied };
// Moves `temp` to `target`. `replace` = overwrite an existing (wrong-size)
// file; otherwise an existing target means another process published first
// (Lost). Windows refuses to replace a file another process has open, but also
// one it may never replace (read-only, denied by its ACL): Denied (error in
// `denied`); the caller re-reads and retries; only a denial that lasts to its
// last round is an error (D62).
std::expected<Published, std::string> Publish(
    const fs::path& temp, const fs::path& target, bool replace,
    [[maybe_unused]] unsigned long& denied) {
#ifdef _WIN32
  const DWORD flags =
      MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
  if (MoveFileExW(temp.c_str(), target.c_str(), flags)) {
    return Published::kDone;
  }
  const DWORD error = GetLastError();
  if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS) {
    return Published::kLost;
  }
  if (error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION) {
    denied = error;
    return Published::kDenied;
  }
  return std::unexpected("cannot publish cache key " + target.string() +
                         " (error " + std::to_string(error) + ")");
#else
  if (!replace) {
    // link() never replaces: EEXIST = a concurrent creator won.
    if (::link(temp.c_str(), target.c_str()) == 0) {
      return Published::kDone;
    }
    if (errno == EEXIST) {
      return Published::kLost;
    }
    // File systems without hard links: fall back to rename (last writer wins;
    // every creator re-reads, so all of them continue with the key on disk).
  }
  if (::rename(temp.c_str(), target.c_str()) != 0) {
    return std::unexpected("cannot publish cache key " + target.string() +
                           ": " + std::strerror(errno));
  }
  return Published::kDone;
#endif
}

std::expected<std::string, std::string> TempSuffix() {
  std::array<unsigned char, 8> nonce{};
  if (auto ok = RandomBytes(nonce.data(), nonce.size()); !ok) {
    return std::unexpected(ok.error());
  }
  std::string text = ".tmp-";
#ifdef _WIN32
  text += std::to_string(_getpid());
#else
  text += std::to_string(::getpid());
#endif
  text += '-';
  for (auto byte : nonce) {
    static constexpr char kDigits[] = "0123456789abcdef";
    text += kDigits[byte >> 4];
    text += kDigits[byte & 15];
  }
  return text;
}
}  // namespace

std::expected<Digest, std::string> LoadOrCreateCacheSecret() {
  const auto location = TryLocateCacheKey();
  if (!location) {
    return std::unexpected(location.error());
  }
  const auto path = location->m_Base / location->m_Relative;
  // Bounded: each round either returns or publishes / loses to another creator;
  // only a pathological stream of concurrent rewrites exhausts it.
  constexpr int kAttempts = 16;
  unsigned long denied =
      0;  // error of the last round's denied replace, 0 = not denied (D62)
  bool busy = false;  // the last round could not open the key (D63)
  for (int attempt = 0; attempt < kAttempts; ++attempt) {
    // Checked every round: a link planted between rounds is refused, not
    // followed.
    if (auto ok =
            TryRequireNoLinks(location->m_Base, location->m_Relative, "cache key");
        !ok) {
      return std::unexpected(ok.error());
    }
    Digest key{};
    const auto state = ReadKey(path, key);
    if (!state) {
      return std::unexpected(state.error());
    }
    if (*state == KeyState::kValid) {
      return key;
    }
    busy = *state == KeyState::kBusy;
    if (busy) {
      denied = 0;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      continue;
    }
    if (*state == KeyState::kMissing) {
      std::error_code error;
      fs::create_directories(location->m_Base, error);
      if (error) {
        return std::unexpected("cannot create " + location->m_Base.string() +
                               ": " + error.message());
      }
      if (auto ok = CreateOwnerDirectory(path.parent_path()); !ok) {
        return std::unexpected(ok.error());
      }
      if (auto ok = TryRequireNoLinks(location->m_Base, location->m_Relative,
                                      "cache key");
          !ok) {
        return std::unexpected(ok.error());
      }
      // An existing directory (mkdir EEXIST) keeps whatever mode it had.
      if (auto ok = CheckKeyDirectory(path.parent_path()); !ok) {
        return std::unexpected(ok.error());
      }
    }
    if (auto ok = RandomBytes(key.data(), key.size()); !ok) {
      return std::unexpected(ok.error());
    }
    const auto suffix = TempSuffix();
    if (!suffix) {
      return std::unexpected(suffix.error());
    }
    auto temp = path;
    temp += *suffix;
    Published result = Published::kLost;
    denied = 0;
    if (auto ok = WriteNewKeyFile(temp, key); !ok) {
      std::error_code ignored;
      fs::remove(temp, ignored);
      return std::unexpected(ok.error());
    }
    const auto published =
        Publish(temp, path, *state == KeyState::kWrongSize, denied);
    if (!published) {
      std::error_code ignored;
      fs::remove(temp, ignored);
      return std::unexpected(published.error());
    }
    result = *published;
    std::error_code ignored;
    fs::remove(temp, ignored);  // still there after link() or a lost race
    // D62: a denied replace is a lost race (a reader holds the old key open
    // without FILE_SHARE_DELETE, or another process is publishing): retried
    // like any lost race. Only a denial that lasts to the last round is
    // reported as one (read-only file, ACL).
    if (result != Published::kDone) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    // Re-read: the key every process continues with is the one on disk.
  }
  if (busy) {
    return std::unexpected("cannot read cache key " + path.string());
  }
  if (denied != 0) {
    return std::unexpected("cannot replace cache key " + path.string() +
                           ": access denied (error " + std::to_string(denied) +
                           "); remove it so a new key can be created");
  }
  return std::unexpected("cannot create cache key " + path.string() +
                         ": it keeps changing (concurrent writers?)");
}

}  // namespace Agni
