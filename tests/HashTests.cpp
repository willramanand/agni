// BLAKE3 + cache secret + deep interface hash checks (fast-builds P1c 14a). Driven by
// tests/test_hash.py, one mode per invocation:
//   vectors <test_vectors.json>   every vendored vector: hash, keyed_hash, derive_key (extended
//                                 output via the C API; 32-byte output via Hasher, one-shot and
//                                 streamed in several chunkings)
//   stream <scratch dir>          streaming == one-shot at 1023 / 1024 / 1025 bytes for every split
//                                 point; file_fingerprint == fingerprint
//   secret <scratch dir>          create / reuse / regenerate / refusals / concurrent creation
//   refused <key file>            LoadOrCreateCacheSecret must refuse the (linked) location
//   deep <entry.agni>               one line per unit: `<module> <deep hash> <import>,...`; then
//                                 index independence + cycle refusal (`ok ...` lines)
//   manifest <scratch dir>        D40 manifest format / bounds / MAC, retention (D60), object
//                                 store get / put guards (P1c 14b)
// Prints "ok ..." and exits 0, or prints the failure and exits 1.
#include "base/Hash.hpp"

#include "base/Digest.hpp"
#include "borrow/Check.hpp"
#include "cache/CguKeys.hpp"
#include "cache/InputManifest.hpp"
#include "cache/Manifest.hpp"
#include "cache/ObjectStore.hpp"
#include "cache/StatIndex.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "cache/Products.hpp"
#include "backend/x64/ObjectFixturesTest.hpp"
#include "link/CoffInspection.hpp"
#include "link/DevDeps.hpp"
#include "link/DevIndex.hpp"
#include "link/DevPartition.hpp"
#include "link/LinkPlan.hpp"
#include "link/StdBundle.hpp"
#include "base/concurrency/Jobserver.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "cache/SummaryReach.hpp"
#include "CompilerIdentity.hpp"
#include "config.hpp"
#include "Daemon.hpp"
#include "daemon/Lru.hpp"
#include "daemon/WarmProgram.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Interface.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/SummaryStale.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "modules/Load.hpp"
#include "Noop.hpp"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "sema/CheckProgram.hpp"
#include "source/FilesystemProbe.hpp"
#include "source/InputProbe.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "Stack.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/References.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/StdlibCache.hpp"
#include "cache/Summary.hpp"
#include "support/Fingerprint.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "Target.hpp"
#include "cache/SummaryFiles.hpp"
#include "cache/SummaryFormat.hpp"
#include "cache/SummaryLimits.hpp"
#include "model/BodySummary.hpp"
#include "cache/StdlibFormat.hpp"
#include "transform/AsyncTransform.hpp"
#include "model/BodySummaries.hpp"
#include "platform/CacheLocation.hpp"
#include "cache/KeyFile.hpp"
#include "driver/ModuleSession.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// windows.h first: these use its types.
#include <aclapi.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <sched.h>
#endif

namespace
{
namespace Fs = std::filesystem;
using namespace Agni;

[[noreturn]]
void Fail(const std::string& message)
{
    std::printf("FAIL: %s\n", message.c_str());
    std::fflush(stdout);
    std::exit(1);
}

void Require(bool condition, const std::string& message)
{
    if (!condition)
    {
        Fail(message);
    }
}

auto DigestToBytes(const Digest& key) -> std::string
{
    std::string out(key.size(), '\0');
    std::memcpy(out.data(), key.data(), key.size());
    return out;
}

auto Pattern(size_t size) -> std::string
{
    std::string out(size, '\0');
    for (size_t i = 0; i < size; ++i)
    {
        out[i] = static_cast<char>(i % 251);
    }
    return out;
}

auto BytesHex(const unsigned char* data, size_t size) -> std::string
{
    static constexpr char k_Digits[] = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < size; ++i)
    {
        out += k_Digits[static_cast<unsigned char>(data[i]) >> 4U];
        out += k_Digits[static_cast<unsigned char>(data[i]) & 15U];
    }
    return out;
}

// Minimal scanner for the fixed upstream test_vectors.json layout: string / integer values by key,
// in document order.
struct Scanner
{
    std::string m_Text;
    size_t m_At = 0;
    auto NextKey(const std::string& key) -> bool
    {
        const auto k_Found = m_Text.find('"' + key + "\":", m_At);
        if (k_Found == std::string::npos)
        {
            return false;
        }
        m_At = k_Found + key.size() + 3;
        return true;
    }
    auto StringValue(const std::string& key) -> std::string
    {
        Require(NextKey(key), "vectors: missing " + key);
        const auto k_Open = m_Text.find('"', m_At);
        const auto k_Close = m_Text.find('"', k_Open + 1);
        Require(k_Open != std::string::npos && k_Close != std::string::npos, "vectors: bad " + key);
        m_At = k_Close + 1;
        return m_Text.substr(k_Open + 1, k_Close - k_Open - 1);
    }
    auto IntegerValue() -> size_t
    {
        while (m_At < m_Text.size() && m_Text[m_At] == ' ')
        {
            ++m_At;
        }
        size_t value = 0;
        size_t digits = 0;
        for (; m_At < m_Text.size() && m_Text[m_At] >= '0' && m_Text[m_At] <= '9'; ++m_At, ++digits)
        {
            value = value * 10 + static_cast<size_t>(m_Text[m_At] - '0');
        }
        Require(digits > 0, "vectors: bad input_len");
        return value;
    }
};

auto Extended(blake3_hasher& hasher, const std::string& input, size_t outSize) -> std::string
{
    blake3_hasher_update(&hasher, input.data(), input.size());
    std::vector<unsigned char> out(outSize);
    blake3_hasher_finalize(&hasher, out.data(), out.size());
    return BytesHex(out.data(), out.size());
}

auto KeyFrom(const std::string& text) -> Digest
{
    Require(text.size() == k_HashSize, "vectors: key must be 32 bytes");
    Digest key{};
    std::memcpy(key.data(), text.data(), key.size());
    return key;
}

auto Vectors(const Fs::path& file) -> int
{
    auto text = TryReadWholeFile(file);
    Require(text.has_value(), "vectors: cannot read " + file.string());
    Scanner scan{std::move(*text), 0};
    const auto k_Key = KeyFrom(scan.StringValue("key"));
    const auto k_Context = scan.StringValue("context_string");
    size_t cases = 0;
    while (scan.NextKey("input_len"))
    {
        const auto k_Length = scan.IntegerValue();
        const auto k_ExpectHash = scan.StringValue("hash");
        const auto k_ExpectKeyed = scan.StringValue("keyed_hash");
        const auto k_ExpectDerive = scan.StringValue("derive_key");
        const auto k_Input = Pattern(k_Length);
        const auto k_Where = " (input_len " + std::to_string(k_Length) + ")";
        blake3_hasher raw;
        blake3_hasher_init(&raw);
        Require(Extended(raw, k_Input, k_ExpectHash.size() / 2) == k_ExpectHash, "hash" + k_Where);
        blake3_hasher_init_keyed(&raw, k_Key.data());
        Require(Extended(raw, k_Input, k_ExpectKeyed.size() / 2) == k_ExpectKeyed, "keyed_hash" + k_Where);
        blake3_hasher_init_derive_key(&raw, k_Context.c_str());
        Require(Extended(raw, k_Input, k_ExpectDerive.size() / 2) == k_ExpectDerive, "derive_key" + k_Where);
        // The 32-byte API: default-length output is the extended output's prefix.
        Require(HashHex(k_Input) == k_ExpectHash.substr(0, 64), "hash_hex" + k_Where);
        Require(ToHex(HashBytes(k_Input)) == k_ExpectHash.substr(0, 64), "hash_bytes" + k_Where);
        Require(Fingerprint(k_Input) == k_ExpectHash.substr(0, 64), "fingerprint" + k_Where);
        Require(ToHex(KeyedHash(k_Key, k_Input)) == k_ExpectKeyed.substr(0, 64), "keyed" + k_Where);
        for (const size_t k_Chunk : {size_t{1}, size_t{7}, size_t{64}, size_t{1023}, size_t{4096}})
        {
            Hasher plain;
            Hasher keyed(k_Key);
            for (size_t at = 0; at < k_Input.size(); at += k_Chunk)
            {
                const auto k_Piece = std::string_view(k_Input).substr(at, k_Chunk);
                plain.Update(k_Piece);
                keyed.Update(k_Piece);
            }
            Require(plain.GetHexDigest() == k_ExpectHash.substr(0, 64), "streamed hash" + k_Where);
            Require(keyed.GetHexDigest() == k_ExpectKeyed.substr(0, 64), "streamed keyed" + k_Where);
        }
        ++cases;
    }
    Require(cases >= 30, "vectors: expected the full upstream case list");
    std::cout << "ok vectors " << cases << " cases (hash, keyed_hash, derive_key)\n";
    return 0;
}

auto Stream(const Fs::path& scratch) -> int
{
    size_t checks = 0;
    const Digest k_Key = HashBytes("stream test key");
    for (const size_t k_Length : {size_t{1023}, size_t{1024}, size_t{1025}})
    {
        const auto k_Input = Pattern(k_Length);
        const auto k_Plain = HashBytes(k_Input);
        const auto k_Keyed = KeyedHash(k_Key, k_Input);
        // Every two-piece split, plus one byte at a time.
        for (size_t split = 0; split <= k_Length; ++split)
        {
            const auto k_View = std::string_view(k_Input);
            Require(Hasher().Update(k_View.substr(0, split)).Update(k_View.substr(split)).GetDigest() == k_Plain,
                    "split " + std::to_string(split) + " of " + std::to_string(k_Length));
            Require(Hasher(k_Key).Update(k_View.substr(0, split)).Update(k_View.substr(split)).GetDigest() == k_Keyed,
                    "keyed split " + std::to_string(split) + " of " + std::to_string(k_Length));
            checks += 2;
        }
        Hasher bytewise;
        for (char c : k_Input)
        {
            bytewise.Update(&c, 1);
        }
        Require(bytewise.GetDigest() == k_Plain, "byte-wise " + std::to_string(k_Length));
        // digest() does not consume: more input continues the same stream.
        Hasher partial;
        partial.Update(std::string_view(k_Input).substr(0, k_Length / 2));
        (void)partial.GetDigest();
        partial.Update(std::string_view(k_Input).substr(k_Length / 2));
        Require(partial.GetDigest() == k_Plain, "digest() must not consume " + std::to_string(k_Length));
        checks += 2;
    }
    // file_fingerprint streams 64 KiB buffers: cross a buffer boundary.
    Fs::create_directories(scratch);
    const auto k_File = scratch / "stream.bin";
    const auto k_Big = Pattern((size_t{1} << 16U) * 2 + 1025);
    {
        std::ofstream out(k_File, std::ios::binary);
        out.write(k_Big.data(), static_cast<std::streamsize>(k_Big.size()));
    }
    const auto k_Fp = TryFileFingerprint(k_File);
    Require(k_Fp.has_value(), "try_file_fingerprint failed");
    Require(*k_Fp == Fingerprint(k_Big), "try_file_fingerprint != fingerprint");
    Require(Fingerprint(k_Big).size() == 64, "fingerprint must be 64 hex digits");
    std::cout << "ok stream " << checks + 2 << " checks\n";
    return 0;
}

void SetSecretFile(const Fs::path& path)
{
#ifdef _WIN32
    Require(_putenv_s("AGNI_INTERNAL_CACHE_SECRET_FILE", path.string().c_str()) == 0, "putenv");
#else
    Require(::setenv("AGNI_INTERNAL_CACHE_SECRET_FILE", path.c_str(), 1) == 0, "setenv");
#endif
}

auto FileBytes(const Fs::path& path) -> std::string
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void WriteBytes(const Fs::path& path, const std::string& bytes)
{
    std::ofstream out(path, static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::binary) |
                                                            static_cast<unsigned>(std::ios::trunc)));
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

auto LoadSecretOrThrow() -> Digest
{
    auto loaded = LoadOrCreateCacheSecret();
    if (!loaded)
    {
        Fail(loaded.error());
    }
    return *loaded;
}

auto Refuses(const std::string& needle) -> bool
{
    const auto k_Loaded = LoadOrCreateCacheSecret();
    if (!k_Loaded)
    {
        if (k_Loaded.error().find(needle) != std::string::npos)
        {
            return true;
        }
        std::cout << "unexpected error: " << k_Loaded.error() << '\n';
    }
    return false;
}

auto AsBytes(const Digest& key) -> std::string
{
    return DigestToBytes(key);
}

#ifdef _WIN32
// D58 on Windows: the key file is owned by the current user and its DACL is protected (nothing
// inherited) with exactly one allowed ACE, for that user, granting full access.
void RequireOwnerOnly(const Fs::path& path, const std::string& what)
{
    HANDLE token = nullptr;
    Require(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) != 0, "open token");
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<unsigned char> buffer(size);
    const bool k_HaveUser = size != 0 && GetTokenInformation(token, TokenUser, buffer.data(), size, &size);
    CloseHandle(token);
    Require(k_HaveUser, "read token user");
    TOKEN_USER tokenUser{};
    Require(sizeof(tokenUser) <= buffer.size(), "token user buffer size");
    std::memcpy(&tokenUser, buffer.data(), sizeof(tokenUser));
    PSID user = tokenUser.User.Sid;

    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    Require(GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                  &owner, nullptr, &dacl, nullptr, &descriptor) == ERROR_SUCCESS,
            what + ": cannot read the security descriptor");
    const std::unique_ptr<void, decltype(&LocalFree)> k_Guard(descriptor, &LocalFree);
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    Require(GetSecurityDescriptorControl(descriptor, &control, &revision) != 0,
            what + ": cannot read the descriptor control");
    Require((control & SE_DACL_PROTECTED) != 0, what + ": DACL must be protected (no inheritance)");
    Require(owner != nullptr && EqualSid(owner, user), what + ": owner must be the current user");
    Require(dacl != nullptr && dacl->AceCount == 1, what + ": DACL must hold exactly one ACE");
    void* rawAce = nullptr;
    Require(GetAce(dacl, 0, &rawAce) != 0, what + ": cannot read the ACE");
    const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(rawAce);
    Require(ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE, what + ": ACE must be an allow ACE");
    Require((ace->Header.AceFlags & INHERITED_ACE) == 0, what + ": ACE must not be inherited");
    BYTE sidCopy[SECURITY_MAX_SID_SIZE]{};
    constexpr size_t k_SidOffset = offsetof(ACCESS_ALLOWED_ACE, SidStart);
    const auto k_AceSize = static_cast<size_t>(ace->Header.AceSize);
    Require(k_AceSize >= k_SidOffset, what + ": ACE smaller than SidStart offset");
    const size_t k_SidSize = k_AceSize - k_SidOffset;
    Require(k_SidSize <= sizeof(sidCopy), what + ": ACE SID too large");
    std::memcpy(sidCopy, &ace->SidStart, k_SidSize);
    Require(EqualSid(sidCopy, user), what + ": ACE must be for the current user");
    Require((ace->Mask & FILE_ALL_ACCESS) == FILE_ALL_ACCESS, what + ": ACE must grant full access");
}
#endif

// D62: a key (or POSIX key directory) another account owns or may read / write is refused, never
// used; on Windows a replace that stays denied (read-only key) is an error, not 16 retries.
auto SecretReuseChecks(const Fs::path& scratch) -> int
{
    const auto k_Dir = scratch / "reuse";
    const auto k_KeyFile = k_Dir / "cache-key";
    SetSecretFile(k_KeyFile);
    const auto k_Key = LoadSecretOrThrow();
    size_t checks = 0;
#ifndef _WIN32
    for (const mode_t k_Mode : std::initializer_list<mode_t>{0644U, 0640U, 0604U, 0620U, 0602U})
    {
        Require(::chmod(k_KeyFile.c_str(), k_Mode) == 0, "chmod key");
        Require(Refuses("readable or writable by other users"),
                "key mode " + std::to_string(k_Mode) + " must be refused");
        Require(FileBytes(k_KeyFile) == AsBytes(k_Key), "a refused key is left in place");
        ++checks;
    }
    Require(::chmod(k_KeyFile.c_str(), 0600U) == 0 && LoadSecretOrThrow() == k_Key, "0600 key reused");
    for (const mode_t k_Mode : std::initializer_list<mode_t>{0770U, 0707U, 0730U})
    {
        Require(::chmod(k_Dir.c_str(), k_Mode) == 0, "chmod dir");
        Require(Refuses("writable by other users"), "directory mode " + std::to_string(k_Mode) + " must be refused");
        ++checks;
    }
    // Read-only for others is fine: they cannot swap the key (it stays 0600).
    Require(::chmod(k_Dir.c_str(), 0755U) == 0 && LoadSecretOrThrow() == k_Key, "0755 directory reused");
    Require(::chmod(k_Dir.c_str(), 0700U) == 0, "chmod dir back");
    // A pre-existing group-writable directory is refused before a key is created in it.
    const auto k_Shared = scratch / "shared";
    Fs::create_directories(k_Shared);
    Require(::chmod(k_Shared.c_str(), 0775U) == 0, "chmod shared");
    SetSecretFile(k_Shared / "cache-key");
    Require(Refuses("writable by other users") && !Fs::exists(k_Shared / "cache-key"),
            "no key is created in a group-writable directory");
    ++checks;
    if (::geteuid() == 0)
    {
        // Root can plant another user's key: refused by owner.
        SetSecretFile(k_KeyFile);
        Require(::chown(k_KeyFile.c_str(), 1, 1) == 0, "chown key");
        Require(Refuses("owned by another user"), "a key owned by another user must be refused");
        // sudo keeping HOME: root must not be told to remove the user's key (D62).
        const auto k_Loaded = LoadOrCreateCacheSecret();
        const std::string k_Message = k_Loaded ? std::string{} : k_Loaded.error();
        Require(k_Message.find("XDG_CACHE_HOME") != std::string::npos &&
                    k_Message.find("remove it") == std::string::npos,
                "root is pointed at a cache of its own, not at removing the key: " + k_Message);
        Require(::chown(k_KeyFile.c_str(), 0, 0) == 0, "chown key back");
        ++checks;
    }
#else
    // Lasting denial: a wrong-size key that may not be replaced (read-only).
    const auto k_Locked = scratch / "locked" / "cache-key";
    SetSecretFile(k_Locked);
    (void)LoadSecretOrThrow(); // creates the owner-only directory and protected DACL
    WriteBytes(k_Locked, "short");
    Require(SetFileAttributesW(k_Locked.c_str(), FILE_ATTRIBUTE_READONLY) != 0, "set read-only");
    const auto k_Started = std::chrono::steady_clock::now();
    const bool k_Denied = Refuses("access denied");
    const auto k_Elapsed = std::chrono::steady_clock::now() - k_Started;
    Require(SetFileAttributesW(k_Locked.c_str(), FILE_ATTRIBUTE_NORMAL) != 0, "clear read-only");
    Require(k_Denied, "a read-only wrong-size key must fail with access denied");
    Require(k_Elapsed < std::chrono::seconds(5), "a lasting denial must not be retried for long");
    Require(FileBytes(k_Locked) == "short", "the denied key is left in place");
    ++checks;
    // Owner: hand the key to BUILTIN\Administrators. Only an elevated token may (SE_GROUP_OWNER);
    // otherwise this check is reported as skipped.
    BYTE admins[SECURITY_MAX_SID_SIZE];
    DWORD adminsSize = sizeof(admins);
    Require(CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admins, &adminsSize) != 0, "administrators SID");
    std::wstring wide = k_KeyFile.wstring();
    if (SetNamedSecurityInfoW(wide.data(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, admins, nullptr, nullptr,
                              nullptr) == ERROR_SUCCESS)
    {
        SetSecretFile(k_KeyFile);
        Require(Refuses("owned by another account"), "a key owned by another account");
        Require(FileBytes(k_KeyFile) == AsBytes(k_Key), "a refused key is left in place");
        ++checks;
    }
    else
    {
        std::cout << "skip secret owner (not elevated: cannot plant another owner)\n";
    }
#endif
    std::cout << "ok secret reuse checks " << checks << '\n';
    return 0;
}

auto Secret(const Fs::path& scratch) -> int
{
    Fs::remove_all(scratch);
    Fs::create_directories(scratch);
    // Create: neither the key nor its directory exists.
    const auto k_Dir = scratch / "cache";
    const auto k_KeyFile = k_Dir / "cache-key";
    SetSecretFile(k_KeyFile);
    const auto k_SecretPath = TryCacheSecretPath();
    Require(k_SecretPath && *k_SecretPath == k_KeyFile, "cache_secret_path must honour the override");
    const auto k_Created = LoadSecretOrThrow();
    Require(FileBytes(k_KeyFile) == AsBytes(k_Created), "create: file must hold the returned key");
    Require(k_Created != Digest{}, "create: key must not be all zero");
#ifndef _WIN32
    struct stat info{};
    Require(::stat(k_KeyFile.c_str(), &info) == 0 && (static_cast<unsigned>(info.st_mode) & 0777U) == 0600U,
            "create: key file mode must be 0600");
    Require(::stat(k_Dir.c_str(), &info) == 0 && (static_cast<unsigned>(info.st_mode) & 0777U) == 0700U,
            "create: key directory mode must be 0700");
#else
    RequireOwnerOnly(k_KeyFile, "create");
#endif
    // Reuse: same key, file untouched.
    const auto k_Mtime = Fs::last_write_time(k_KeyFile);
    Require(LoadSecretOrThrow() == k_Created, "reuse: key must be read back");
    Require(Fs::last_write_time(k_KeyFile) == k_Mtime, "reuse: key file must not be rewritten");
    // Regenerate: any size other than 32 bytes is replaced by a fresh key.
    for (const size_t k_Size : {size_t{0}, size_t{31}, size_t{33}, size_t{4096}})
    {
        const std::string k_Wrong(k_Size, 'x');
        WriteBytes(k_KeyFile, k_Wrong);
        const auto k_Fresh = LoadSecretOrThrow();
        Require(FileBytes(k_KeyFile) == AsBytes(k_Fresh),
                "regenerate: file must hold the new key (size " + std::to_string(k_Size) + ")");
        Require(k_Fresh != k_Created, "regenerate: wrong-size file must yield a new key");
#ifdef _WIN32
        RequireOwnerOnly(k_KeyFile, "regenerate");
#endif
    }
    // No temp files left behind.
    size_t entries = 0;
    for (const auto& entry : Fs::directory_iterator(k_Dir))
    {
        (void)entry;
        ++entries;
    }
    Require(entries == 1, "temp files must not be left next to the key");
    // A directory at the key path is refused, not replaced.
    const auto k_Odd = scratch / "odd" / "cache-key";
    Fs::create_directories(k_Odd);
    SetSecretFile(k_Odd);
    Require(Refuses("not a regular file"), "a directory at the key path must be refused");
    // The override must be absolute.
    SetSecretFile("relative/cache-key");
    Require(Refuses("absolute"), "a relative override must be refused");
    // 8 threads racing for the key; returns each thread's key.
    const auto k_RunRace = [](const Fs::path& race, const std::string& label)
    {
        SetSecretFile(race);
        std::vector<Digest> results(8);
        std::vector<std::string> errors(results.size());
        {
            std::vector<std::thread> threads;
            threads.reserve(results.size());
            for (size_t i = 0; i < results.size(); ++i)
            {
                threads.emplace_back(
                    [&, i]
                    {
                        const auto k_Loaded = LoadOrCreateCacheSecret();
                        if (k_Loaded)
                        {
                            results[i] = *k_Loaded;
                        }
                        else
                        {
                            errors[i] = k_Loaded.error();
                        }
                    });
            }
            for (auto& thread : threads)
            {
                thread.join();
            }
        }
        for (const auto& error : errors)
        {
            Require(error.empty(), std::string(label).append(": ").append(error));
        }
        return results;
    };
    // Missing key: creation is create-new (first publisher wins), so every creator returns the
    // key on disk.
    const auto k_Race = scratch / "race" / "cache-key";
    for (const auto& result : k_RunRace(k_Race, "race"))
    {
        Require(AsBytes(result) == FileBytes(k_Race), "race: every creator returns the key on disk");
    }
    // Wrong-size key: a replace is not compare-and-swap (D63), so racers may return different
    // keys (a divergent one costs one rebuild: its MACs fail later). Concurrent readers can also
    // make a Windows replace fail for a moment: a lost race, never "access denied" (D62).
    const auto k_WrongRace = scratch / "race-wrong" / "cache-key";
    SetSecretFile(k_WrongRace);
    (void)LoadSecretOrThrow(); // creates the owner-only directory and a key
    WriteBytes(k_WrongRace, "short");
    const auto k_Results = k_RunRace(k_WrongRace, "race from a wrong-size key");
    const auto k_OnDisk = FileBytes(k_WrongRace);
    Require(k_OnDisk.size() == 32, "race from a wrong-size key: a 32-byte key on disk");
    bool returned = false;
    for (const auto& result : k_Results)
    {
        // Digest is a fixed-size array: what can go wrong is a racer returning the zero digest
        // its slot starts with (no key read or generated), never a short key.
        Require(result != Digest{}, "race from a wrong-size key: every racer returns a key");
        returned = returned || AsBytes(result) == k_OnDisk;
    }
    Require(returned, "race from a wrong-size key: the key on disk is one a racer returned");
    Require(AsBytes(LoadSecretOrThrow()) == k_OnDisk && AsBytes(LoadSecretOrThrow()) == k_OnDisk,
            "race from a wrong-size key: later calls return the key on disk");
    std::cout << "ok secret create/reuse/regenerate/refuse/race\n";
    return SecretReuseChecks(scratch);
}

auto Refused(const Fs::path& keyFile) -> int
{
    SetSecretFile(keyFile);
    Require(Refuses("symbolic link or junction"), "a linked key location must be refused");
    std::cout << "ok refused\n";
    return 0;
}

auto DeepByName(const Program& program) -> std::map<std::string, std::string>
{
    program.m_DeepInterfaceHashes.reset();
    std::map<std::string, std::string> hashes;
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        const auto k_Hashed = DeepInterfaceHash(program, i);
        Require(k_Hashed.has_value(), "deep_interface_hash failed");
        hashes[program.m_Units[i]->m_Module.m_Name] = k_Hashed->get();
    }
    return hashes;
}
// Unit indices are load order: adding or removing an unrelated module shifts them. Swapping two
// imports of one unit (indices remapped everywhere) must keep every deep hash (P1c 14b: imports
// fold in module order, not index order).
void IndexIndependent(Program& program)
{
    const auto k_Before = DeepByName(program);
    size_t importer = program.m_Units.size();
    for (size_t i = 0; i < program.m_Units.size() && importer == program.m_Units.size(); ++i)
    {
        const auto k_Order = DeepImportOrder(program, i);
        Require(k_Order.has_value(), "deep_import_order failed");
        if (k_Order->size() >= 2)
        {
            importer = i;
        }
    }
    Require(importer < program.m_Units.size(), "index: no unit with two imports");
    const auto k_ImportsRes = DeepImportOrder(program, importer);
    Require(k_ImportsRes.has_value(), "deep_import_order failed");
    const auto& imports = *k_ImportsRes;
    const size_t k_A = std::min(imports[0], imports[1]);
    const size_t k_B = std::max(imports[0], imports[1]);
    std::swap(program.m_Units[k_A], program.m_Units[k_B]);
    const auto k_Remap = [&](size_t index)
    {
        return index == k_A ? k_B : index == k_B ? k_A : index;
    };
    for (const auto& unit : program.m_Units)
    {
        for (auto& [k_Name, index] : unit->m_Imports)
        {
            (void)k_Name;
            index = k_Remap(index);
        }
        for (auto& [k_Name, index] : unit->m_ImportPaths)
        {
            (void)k_Name;
            index = k_Remap(index);
        }
    }
    Require(DeepByName(program) == k_Before, "deep hashes must not depend on unit indices");
    std::cout << "ok deep index: swapped units " << k_A << " / " << k_B << ", " << k_Before.size() << " hashes kept\n";
}
// A cycle (LoadProgram rejects them before any hash) throws instead of looping forever.
void CycleRefused(Program& program)
{
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        const auto k_ImportsRes = DeepImportOrder(program, i);
        Require(k_ImportsRes.has_value(), "deep_import_order failed");
        const auto& imports = *k_ImportsRes;
        if (imports.empty())
        {
            continue;
        }
        program.m_Units[imports[0]]->m_Imports["crux_cycle_test"] = i;
        program.m_DeepInterfaceHashes.reset();
        const auto k_CycleRes = DeepInterfaceHash(program, i);
        const bool k_Refused = !k_CycleRes.has_value() && k_CycleRes.error().find("import cycle") != std::string::npos;
        Require(k_Refused, "an import cycle must return an error");
        program.m_Units[imports[0]]->m_Imports.erase("crux_cycle_test");
        program.m_DeepInterfaceHashes.reset();
        std::cout << "ok deep cycle refused\n";
        return;
    }
    Require(false, "cycle: no unit with an import");
}

// D40 manifest + object store (P1c 14b). 14c widens these into the audit's per-row tests.
auto TestKey(unsigned char seed) -> Digest
{
    Digest key{};
    for (size_t i = 0; i < key.size(); ++i)
    {
        key[i] = static_cast<unsigned char>(seed + i * 7);
    }
    return key;
}
// A body MAC'd under `secret` exactly as format_manifest does, so grammar checks run past the MAC.
auto SignedManifest(const Digest& secret, const std::string& body) -> std::string
{
    Hasher mac(secret);
    mac.Update("agni-cgu-manifest-mac-1\n").Update(body);
    return "agni-cgu-manifest 4\nmac " + mac.GetHexDigest() + '\n' + body;
}
void ManifestFormat(const Digest& secret)
{
    Manifest written;
    for (unsigned char i = 0; i < 3; ++i)
    {
        written.m_Cgus.push_back({TestKey(i), TestKey(static_cast<unsigned char>(100 + i)), uint64_t{1000} + i});
    }
    written.m_Cgus.push_back({TestKey(50), TestKey(51), k_ObjectSizeLimit});
    written.m_Cgus.push_back({TestKey(60), TestKey(61), 0});
    written.m_Executable = TestKey(200);
    const auto k_TextOpt = FormatManifest(secret, written);
    if (!k_TextOpt)
    {
        Fail("format manifest failed");
    }
    const auto& text = *k_TextOpt;
    const auto k_ReadOpt = ParseManifest(secret, text);
    if (!k_ReadOpt)
    {
        Fail("manifest round trip");
    }
    const auto& read = *k_ReadOpt;
    Require(read.m_Cgus.size() == written.m_Cgus.size(), "manifest round trip");
    for (size_t i = 0; i < written.m_Cgus.size(); ++i)
    {
        Require(read.m_Cgus[i].m_Key == written.m_Cgus[i].m_Key &&
                    read.m_Cgus[i].m_Digest == written.m_Cgus[i].m_Digest &&
                    read.m_Cgus[i].m_Size == written.m_Cgus[i].m_Size,
                "manifest entry round trip");
    }
    Require(read.m_Executable == written.m_Executable, "manifest exe round trip");
    Require(ParseManifest(secret, SignedManifest(secret, "exe " + ToHex(TestKey(9)) + "\n")).has_value(),
            "a manifest without CGUs is valid");
    Require(!ParseManifest(TestKey(77), text), "another secret's manifest must be refused");
    // Every single-byte change (MAC, header or body) is refused.
    for (size_t at = 0; at < text.size(); ++at)
    {
        auto damaged = text;
        damaged[at] = static_cast<char>(static_cast<unsigned char>(damaged[at]) ^ 0x01U);
        Require(!ParseManifest(secret, damaged), "flipped byte " + std::to_string(at));
    }
    Require(!ParseManifest(secret, text + "x"), "trailing byte");
    Require(!ParseManifest(secret, text.substr(0, text.size() - 1)), "truncated");
    Require(!ParseManifest(secret, ""), "empty");
    const auto k_Key = ToHex(TestKey(1));
    const auto k_Digest = ToHex(TestKey(2));
    const auto k_Exe = "exe " + ToHex(TestKey(3)) + "\n";
    const auto k_Line = [&](const std::string& k, const std::string& d, const std::string& size)
    {
        return "cgu " + k + ' ' + d + ' ' + size + '\n';
    };
    std::string upper = k_Key;
    upper[0] = 'A';
    // Correctly MAC'd, grammatically wrong: refused after authentication.
    const std::vector<std::pair<std::string, std::string>> k_Grammar{
        {"upper-case hex", k_Line(upper, k_Digest, "1") + k_Exe},
        {"short key", k_Line(k_Key.substr(1), k_Digest, "1") + k_Exe},
        {"leading zero", k_Line(k_Key, k_Digest, "01") + k_Exe},
        {"size over 2^40", k_Line(k_Key, k_Digest, std::to_string(k_ObjectSizeLimit + 1)) + k_Exe},
        {"negative size", k_Line(k_Key, k_Digest, "-1") + k_Exe},
        {"empty size", k_Line(k_Key, k_Digest, "") + k_Exe},
        {"duplicate key", k_Line(k_Key, k_Digest, "1") + k_Line(k_Key, ToHex(TestKey(4)), "2") + k_Exe},
        {"missing exe", k_Line(k_Key, k_Digest, "1")},
        {"cgu after exe", k_Exe + k_Line(k_Key, k_Digest, "1")},
        {"path in a field", k_Line("../" + k_Key.substr(3), k_Digest, "1") + k_Exe},
        {"blank line", k_Line(k_Key, k_Digest, "1") + "\n" + k_Exe},
        {"carriage return", "cgu " + k_Key + ' ' + k_Digest + " 1\r\n" + k_Exe},
        {"unknown record", "obj " + k_Key + "\n" + k_Exe},
        {"no final newline", k_Exe.substr(0, k_Exe.size() - 1)},
    };
    for (const auto& [k_Name, k_Body] : k_Grammar)
    {
        Require(!ParseManifest(secret, SignedManifest(secret, k_Body)), "grammar: " + k_Name);
    }
    // Over the read bound: refused before the MAC is computed.
    std::string padded = text;
    padded.resize(ManifestSizeBound(k_ManifestEntryLimit) + 1, 'x');
    Require(!ParseManifest(secret, padded), "oversized manifest");
    // D61: the byte bound follows the entry bound the reader passes.
    Require(ParseManifest(secret, text, 5) && !ParseManifest(secret, text, 4),
            "entry bound: 5 entries read with a bound of 5, refused with 4");
    padded = text;
    padded.resize(ManifestSizeBound(5) + 1, 'x');
    Require(!ParseManifest(secret, padded, 5), "oversized for its entry bound");
    // 13 shortest entries fit the byte bound of 12: the entry count alone refuses them.
    std::string thirteen;
    for (unsigned char i = 0; i < 13; ++i)
    {
        thirteen += k_Line(ToHex(TestKey(static_cast<unsigned char>(120 + i))), k_Digest, "1");
    }
    const auto k_Counted = SignedManifest(secret, thirteen + k_Exe);
    Require(k_Counted.size() <= ManifestSizeBound(12), "13 short entries fit 12 entries' bytes");
    Require(ParseManifest(secret, k_Counted, 13) && !ParseManifest(secret, k_Counted, 12),
            "entry bound: 13 entries refused with a bound of 12");
    Require(ManifestReadEntries(0) == k_ManifestRetentionCeiling && ManifestReadEntries(60000) == 120000 &&
                ManifestReadEntries(k_ManifestEntryLimit / 2) == k_ManifestEntryLimit &&
                ManifestReadEntries(k_ManifestEntryLimit + 5) == k_ManifestEntryLimit,
            "read entries: max(2 x CGUs, ceiling), at most the entry limit");
    Require(ManifestSizeBound(ManifestReadEntries(1)) <= size_t{16} << 20U,
            "a small program reads at most 16 MiB of manifest");
    // Over the entry limit nothing is formatted (the parser would refuse it).
    Manifest huge;
    huge.m_Cgus.resize(k_ManifestEntryLimit + 1);
    Require(!FormatManifest(secret, huge), "a manifest over the entry limit is not written");
    std::cout << "ok manifest format: " << text.size() << " bytes, " << k_Grammar.size() << " grammar cases\n";
}
// A copies body MAC'd under `secret` exactly as format_copies does.
auto SignedCopies(const Digest& secret, const std::string& body) -> std::string
{
    Hasher mac(secret);
    mac.Update("agni-cgu-copies-mac-1\n").Update(body);
    return "agni-cgu-copies 1\nmac " + mac.GetHexDigest() + '\n' + body;
}
// P2 a4 (D-P2.31): copy records only steer which key a build tries; still MAC'd + bounded.
void CopiesFormat(const Digest& secret, const Fs::path& directory)
{
    const std::vector<CopyRecord> k_Written{
        {TestKey(1), {"engine.big", "engine.small"}}, {TestKey(2), {}}, {TestKey(3), {"x"}}};
    const auto k_Text = FormatCopies(secret, k_Written);
    const auto k_Bound = CopiesSizeBound(3);
    const auto k_ReadOpt = ParseCopies(secret, k_Text, k_Bound);
    if (!k_ReadOpt)
    {
        Fail("copies round trip");
    }
    const auto& read = *k_ReadOpt;
    Require(read.size() == k_Written.size(), "copies round trip");
    for (size_t i = 0; i < k_Written.size(); ++i)
    {
        Require(read[i].m_Base == k_Written[i].m_Base && read[i].m_Callees == k_Written[i].m_Callees,
                "copies record round trip");
    }
    Require(ParseCopies(secret, SignedCopies(secret, ""), k_Bound).has_value(), "no records is valid");
    Require(!ParseCopies(TestKey(77), k_Text, k_Bound), "another secret's copies must be refused");
    for (size_t at = 0; at < k_Text.size(); ++at)
    {
        auto damaged = k_Text;
        damaged[at] = static_cast<char>(static_cast<unsigned char>(damaged[at]) ^ 0x01U);
        Require(!ParseCopies(secret, damaged, k_Bound), "copies flipped byte " + std::to_string(at));
    }
    Require(!ParseCopies(secret, k_Text + "x", k_Bound), "copies trailing byte");
    Require(!ParseCopies(secret, k_Text.substr(0, k_Text.size() - 1), k_Bound), "copies truncated");
    Require(!ParseCopies(secret, "", k_Bound), "copies empty");
    Require(!ParseCopies(secret, k_Text, k_Text.size() - 1), "copies over the read bound");
    const auto k_Base = [](unsigned char seed, const std::string& count)
    {
        return "base " + ToHex(TestKey(seed)) + ' ' + count + '\n';
    };
    std::string upper = k_Base(1, "0");
    upper[5] = 'A';
    const std::vector<std::pair<std::string, std::string>> k_Grammar{
        {"duplicate base", k_Base(1, "0") + k_Base(1, "0")},
        {"unsorted names", k_Base(1, "2") + "fn b\nfn a\n"},
        {"repeated name", k_Base(1, "2") + "fn a\nfn a\n"},
        {"empty name", k_Base(1, "1") + "fn \n"},
        {"count past the file", k_Base(1, "3") + "fn a\n"},
        {"huge count", k_Base(1, "18446744073709551615") + "fn a\n"},
        {"leading zero", k_Base(1, "01") + "fn a\n"},
        {"empty count", k_Base(1, "")},
        {"upper-case hex", upper},
        {"short base", "base " + ToHex(TestKey(1)).substr(1) + " 0\n"},
        {"unknown record", "obj " + ToHex(TestKey(1)) + " 0\n"},
        {"fn outside a record", "fn a\n"},
        {"no final newline", k_Base(1, "1") + "fn a"},
        {"carriage return", k_Base(1, "1\r") + "fn a\n"},
    };
    for (const auto& [k_Name, k_Body] : k_Grammar)
    {
        Require(!ParseCopies(secret, SignedCopies(secret, k_Body), k_Bound), "copies grammar: " + k_Name);
    }
    Require(CopiesSizeBound(0) == size_t{16} << 20U && CopiesSizeBound(1000) == size_t{1000} << 16U &&
                CopiesSizeBound(std::numeric_limits<size_t>::max()) > (size_t{16} << 20U),
            "copies bound: max(16 MiB, 64 KiB x CGUs), no overflow");
    // The writer keeps current records first, skips ones the grammar cannot hold, and retains
    // previous records of other bases only.
    const std::vector<CopyRecord> k_Current{{TestKey(1), {"a"}},
                                            {TestKey(2), {"b", "a"}}, // unsorted: dropped
                                            {TestKey(1), {"c"}}};     // repeated base: dropped
    const std::vector<CopyRecord> k_Previous{{TestKey(1), {"old"}}, {TestKey(4), {"kept"}}};
    const auto k_NextOpt = NextCopies(k_Current, &k_Previous, 3);
    if (!k_NextOpt)
    {
        Fail("next copies failed");
    }
    const auto& next = *k_NextOpt;
    Require(next.size() == 2 && next[0].m_Base == TestKey(1) && next[0].m_Callees[0] == "a" &&
                next[1].m_Base == TestKey(4),
            "next copies: current first, malformed dropped, previous of other bases kept");
    const std::vector<CopyRecord> k_Oversized{{TestKey(1), {std::string(size_t{17} << 20U, 'n')}}};
    Require(!NextCopies(k_Oversized, nullptr, 1), "copies over the bound are not written");
    // read_copies: a file round trips; missing, directory and oversized files are nothing.
    Fs::create_directories(directory);
    const auto k_File = directory / "copies";
    WriteBytes(k_File, k_Text);
    Require(ReadCopies(secret, k_File, k_Bound).has_value(), "copies file round trip");
    Require(!ReadCopies(secret, k_File, k_Text.size() - 1), "copies file over the bound");
    Require(!ReadCopies(secret, directory / "missing", k_Bound), "missing copies file");
    Require(!ReadCopies(secret, directory, k_Bound), "copies path is a directory");
    std::cout << "ok copies format: " << k_Text.size() << " bytes, " << k_Grammar.size() << " grammar cases\n";
}
void ManifestRetentionOrder()
{
    Manifest previous;
    for (unsigned char i = 0; i < 6; ++i)
    {
        previous.m_Cgus.push_back({TestKey(i), TestKey(i), i});
    }
    // Current: key 3 (also in previous) and a new key 9.
    const std::vector<ManifestEntry> k_Current{{TestKey(3), TestKey(33), 3}, {TestKey(9), {}, 9}};
    const auto k_Next = NextManifest(k_Current, TestKey(99), &previous);
    std::vector<Digest> order;
    order.reserve(k_Next.m_Cgus.size());
    for (const auto& entry : k_Next.m_Cgus)
    {
        order.push_back(entry.m_Key);
    }
    const std::vector<Digest> k_Expected{TestKey(3), TestKey(9), TestKey(0), TestKey(1),
                                         TestKey(2), TestKey(4), TestKey(5)};
    Require(order == k_Expected, "retention: current first, then earlier entries in order");
    Require(k_Next.m_Cgus[0].m_Digest == TestKey(33), "retention: the current entry wins");
    Manifest many;
    for (size_t i = 0; i < 10000; ++i)
    {
        Digest k{};
        k[0] = static_cast<unsigned char>(static_cast<unsigned>(i) & 0xffU);
        k[1] = static_cast<unsigned char>(static_cast<unsigned>(i) >> 8U);
        k[2] = 1;
        many.m_Cgus.push_back({k, k, 1});
    }
    const auto k_Capped = NextManifest(k_Current, TestKey(99), &many);
    Require(k_Capped.m_Cgus.size() == ManifestRetention(2) && ManifestRetention(2) == 4096,
            "retention: capped at 4096 for a small build");
    Require(ManifestRetention(30000) == 100000 && ManifestRetention(size_t{1} << 40U) == 100000, "retention ceiling");
    Require(NextManifest({{TestKey(1), {}, 1}, {TestKey(1), {}, 2}}, {}, nullptr).m_Cgus.size() == 1,
            "retention: a repeated current key is written once");
    std::cout << "ok manifest retention\n";
}
void ObjectStore(const Fs::path& directory, const Digest& secret)
{
    Fs::remove_all(directory);
    Fs::create_directories(directory / "objects");
    Fs::create_directories(directory / "staging");
    const class ObjectStore k_Store(directory / "objects", secret);
    const std::string k_Object(5000, 'o');
    const auto k_Digest = ProductDigest(secret, k_Object);
    const auto k_Key = TestKey(42);
    const auto k_Staged = directory / "staging" / "cgu-0.o";
    WriteBytes(k_Staged, k_Object);
    Require(!k_Store.Get(k_Key, k_Digest, k_Object.size()), "store: empty store misses");
    Require(k_Store.Put(k_Key, k_Staged, k_Digest, k_Object.size()) == k_Store.ObjectPath(k_Key) &&
                !Fs::exists(k_Staged),
            "store: put renames the staged object into the store");
    Require(k_Store.Get(k_Key, k_Digest, k_Object.size()), "store: get after put");
    Require(k_Store.ObjectPath(k_Key).filename() == ToHex(k_Key) + ".o", "store: name = key hex");
    // Size guard: a grown or truncated object is refused, even when its first `size` bytes are
    // intact (an appended tail would otherwise be linked).
    WriteBytes(k_Store.ObjectPath(k_Key), k_Object + "tail");
    Require(!k_Store.Get(k_Key, k_Digest, k_Object.size()), "store: appended bytes must be refused");
    WriteBytes(k_Store.ObjectPath(k_Key), k_Object.substr(0, k_Object.size() - 1));
    ObjectReads reads;
    Require(!k_Store.Get(k_Key, k_Digest, k_Object.size(), nullptr, &reads), "store: truncated object must be refused");
    Require(!reads.m_DigestHit && reads.m_BytesStreamed == k_Object.size() - 1,
            "store: count the truncated payload, not the expected size");
    // Digest guard: same size, one byte changed.
    auto flipped = k_Object;
    flipped[2500] = 'x';
    WriteBytes(k_Store.ObjectPath(k_Key), flipped);
    Require(!k_Store.Get(k_Key, k_Digest, k_Object.size()), "store: changed content must be refused");
    Require(!k_Store.Get(k_Key, k_Digest, k_Object.size() + 1), "store: wrong recorded size");
    // A damaged entry is replaced by put; a verified one is kept (staged stays in place).
    WriteBytes(k_Staged, k_Object);
    Require(k_Store.Put(k_Key, k_Staged, k_Digest, k_Object.size()) == k_Store.ObjectPath(k_Key),
            "store: put replaces a damaged entry");
    Require(k_Store.Get(k_Key, k_Digest, k_Object.size()), "store: replaced entry verifies");
    WriteBytes(k_Staged, k_Object);
    Require(k_Store.Put(k_Key, k_Staged, k_Digest, k_Object.size()) == k_Staged && Fs::exists(k_Staged),
            "store: put keeps a verified entry");
    // A link at the name is a miss even when its target is the right object (symlink_status):
    // a planted link could later be pointed anywhere between verify and link.
    const auto k_Elsewhere = directory / "elsewhere.o";
    WriteBytes(k_Elsewhere, k_Object);
    Fs::remove(k_Store.ObjectPath(k_Key));
    std::error_code linkError;
    Fs::create_symlink(k_Elsewhere, k_Store.ObjectPath(k_Key), linkError);
    if (!linkError)
    {
        Require(!k_Store.Get(k_Key, k_Digest, k_Object.size()), "store: a symlink at the name misses");
        Fs::remove(k_Store.ObjectPath(k_Key));
    }
    else
    {
        std::cout << "skip store symlink (" << linkError.message() << ")\n";
    }
    // Not a regular file at the name: a miss, never read through.
    Fs::remove(k_Store.ObjectPath(k_Key));
    Fs::create_directories(k_Store.ObjectPath(k_Key));
    Require(!k_Store.Get(k_Key, k_Digest, k_Object.size()), "store: a directory at the name misses");
    Require(k_Store.Put(k_Key, k_Staged, k_Digest, k_Object.size()) == k_Staged,
            "store: put over a directory leaves the object staged");
    Fs::remove_all(directory);
    std::cout << "ok object store\n";
}
// P1c 15: the input manifest MAC'd under `secret` exactly as format_input_manifest does.
auto SignedInput(const Digest& secret, const std::string& body) -> std::string
{
    Hasher mac(secret);
    mac.Update("agni-input-manifest-mac-1\n").Update(body);
    return "agni-input-manifest 1\nmac " + mac.GetHexDigest() + '\n' + body;
}
auto SampleInput() -> InputManifest
{
    InputManifest m;
    m.m_Context = TestKey(1);
    m.m_Output = "C:/out dir/app.exe";
    m.m_CguManifest = TestKey(2);
    m.m_CguCount = 7;
    m.m_Executable = TestKey(3);
    m.m_Files.push_back({"main.agni", 120, TestKey(4)});
    m.m_Files.push_back({std::string("dir/with\nnewline 3:x.agni"), 0, TestKey(5)});
    m.m_Files.push_back({"big.agni", k_ObjectSizeLimit, TestKey(6)});
    m.m_Probes.push_back({InputProbe::Kind::Exists, "dep.crn", "", "0"});
    m.m_Probes.push_back({InputProbe::Kind::Canonical, "a/../b.agni", "", "C:/b.agni"});
    m.m_Probes.push_back({InputProbe::Kind::Equivalent, "x", "y", "1"});
    m.m_Probes.push_back({InputProbe::Kind::WeaklyCanonical, "", "", "!"});
    return m;
}
void InputManifestFormat(const Digest& secret, const Fs::path& directory)
{
    const auto k_Written = SampleInput();
    const auto k_Bound = InputManifestSizeBound();
    const auto k_TextOpt = FormatInputManifest(secret, k_Written, k_Bound);
    if (!k_TextOpt)
    {
        Fail("format input manifest failed");
    }
    const auto& text = *k_TextOpt;
    const auto k_ReadOpt = ParseInputManifest(secret, text, k_Bound);
    if (!k_ReadOpt)
    {
        Fail("input manifest header round trip");
    }
    const auto& read = *k_ReadOpt;
    Require(read.m_Context == k_Written.m_Context && read.m_Output == k_Written.m_Output &&
                read.m_CguManifest == k_Written.m_CguManifest && read.m_CguCount == k_Written.m_CguCount &&
                read.m_Executable == k_Written.m_Executable,
            "input manifest header round trip");
    Require(read.m_Files.size() == k_Written.m_Files.size() && read.m_Probes == k_Written.m_Probes,
            "input manifest records round trip");
    for (size_t i = 0; i < k_Written.m_Files.size(); ++i)
    {
        Require(read.m_Files[i].m_Path == k_Written.m_Files[i].m_Path &&
                    read.m_Files[i].m_Size == k_Written.m_Files[i].m_Size &&
                    read.m_Files[i].m_Digest == k_Written.m_Files[i].m_Digest,
                "input file round trip (length-prefixed paths carry any byte)");
    }
    Require(!ParseInputManifest(TestKey(77), text, k_Bound), "another secret's input manifest must be refused");
    for (size_t at = 0; at < text.size(); ++at)
    {
        auto damaged = text;
        damaged[at] = static_cast<char>(static_cast<unsigned char>(damaged[at]) ^ 0x01U);
        Require(!ParseInputManifest(secret, damaged, k_Bound), "input manifest flipped byte " + std::to_string(at));
    }
    Require(!ParseInputManifest(secret, text + "x", k_Bound), "input: trailing byte");
    Require(!ParseInputManifest(secret, text.substr(0, text.size() - 1), k_Bound), "input: truncated");
    Require(!ParseInputManifest(secret, "", k_Bound), "input: empty");
    // The CGU manifest's MAC domain must not authenticate an input manifest body.
    const auto k_Body = text.substr(text.find('\n', 22) + 1);
    {
        Hasher mac(secret);
        mac.Update("agni-cgu-manifest-mac-1\n").Update(k_Body);
        Require(
            !ParseInputManifest(secret, "agni-input-manifest 1\nmac " + mac.GetHexDigest() + '\n' + k_Body, k_Bound),
            "input: a CGU-manifest MAC does not authenticate an input manifest");
    }
    // Correctly MAC'd, grammatically wrong.
    const auto k_Hex = [](unsigned char i)
    {
        return ToHex(TestKey(i));
    };
    const std::string k_Head =
        "context " + k_Hex(1) + "\noutput 3:abc\ncgus " + k_Hex(2) + " 1\nexe " + k_Hex(3) + '\n';
    const std::string k_File = "file " + k_Hex(4) + " 5 9:main.agni\n";
    std::string upper = k_Hex(4);
    upper[0] = 'A';
    const std::vector<std::pair<std::string, std::string>> k_Grammar{
        {"no files", k_Head + "end\n"},
        {"no end", k_Head + k_File},
        {"end twice", k_Head + k_File + "end\nend\n"},
        {"field longer than the rest", k_Head + "file " + k_Hex(4) + " 5 999:main.agni\nend\n"},
        {"field shorter than its bytes", k_Head + "file " + k_Hex(4) + " 5 6:main.agni\nend\n"},
        {"leading zero size", k_Head + "file " + k_Hex(4) + " 05 9:main.agni\nend\n"},
        {"negative size", k_Head + "file " + k_Hex(4) + " -5 9:main.agni\nend\n"},
        {"size over 2^40",
         k_Head + "file " + k_Hex(4) + ' ' + std::to_string(k_ObjectSizeLimit + 1) + " 9:main.agni\nend\n"},
        {"field length over 2^40",
         k_Head + "file " + k_Hex(4) + " 5 " + std::to_string(k_ObjectSizeLimit + 1) + ":x\nend\n"},
        {"upper-case hex", k_Head + "file " + upper + " 5 9:main.agni\nend\n"},
        {"cgu count over the entry limit", "context " + k_Hex(1) + "\noutput 0:\ncgus " + k_Hex(2) + ' ' +
                                               std::to_string(k_ManifestEntryLimit + 1) + "\nexe " + k_Hex(3) + '\n' +
                                               k_File + "end\n"},
        {"probe before file", k_Head + "probe e 1:a 0: 1:0\n" + k_File + "end\n"},
        {"file after probe", k_Head + k_File + "probe e 1:a 0: 1:0\n" + k_File + "end\n"},
        {"unknown probe kind", k_Head + k_File + "probe z 1:a 0: 1:0\nend\n"},
        {"probe missing field", k_Head + k_File + "probe e 1:a 0:\nend\n"},
        {"carriage return", k_Head + "file " + k_Hex(4) + " 5 9:main.agni\r\nend\n"},
        {"unknown record", k_Head + k_File + "obj 1:a\nend\n"},
        {"missing exe", "context " + k_Hex(1) + "\noutput 0:\ncgus " + k_Hex(2) + " 1\n" + k_File + "end\n"},
        {"output unprefixed",
         "context " + k_Hex(1) + "\noutput abc\ncgus " + k_Hex(2) + " 1\nexe " + k_Hex(3) + '\n' + k_File + "end\n"},
    };
    Require(ParseInputManifest(secret, SignedInput(secret, k_Head + k_File + "end\n"), k_Bound).has_value(),
            "the grammar baseline parses");
    for (const auto& [k_Name, k_CaseBody] : k_Grammar)
    {
        Require(!ParseInputManifest(secret, SignedInput(secret, k_CaseBody), k_Bound), "input grammar: " + k_Name);
    }
    // Bounds: refused before the MAC over max_bytes; nothing over the bound is written.
    Require(!ParseInputManifest(secret, text, text.size() - 1) && ParseInputManifest(secret, text, text.size()),
            "input: the byte bound is exact");
    Require(!FormatInputManifest(secret, k_Written, text.size() - 1) &&
                FormatInputManifest(secret, k_Written, text.size()),
            "input: nothing over the bound is formatted");
    auto unwritable = k_Written;
    unwritable.m_Files.clear();
    Require(!FormatInputManifest(secret, unwritable, k_Bound), "input: no files, not written");
    unwritable = k_Written;
    unwritable.m_Files[0].m_Size = k_ObjectSizeLimit + 1;
    Require(!FormatInputManifest(secret, unwritable, k_Bound), "input: file over 2^40, not written");
    unwritable = k_Written;
    unwritable.m_CguCount = k_ManifestEntryLimit + 1;
    Require(!FormatInputManifest(secret, unwritable, k_Bound), "input: CGU count over the entry limit, not written");
    // read_input_manifest: bounded, regular files only, never throws.
    Fs::remove_all(directory);
    Fs::create_directories(directory / "dir");
    const auto k_FilePath = directory / "input-manifest";
    WriteBytes(k_FilePath, text);
    Require(ReadInputManifest(secret, k_FilePath, k_Bound).has_value(), "input: read back");
    Require(!ReadInputManifest(secret, k_FilePath, text.size() - 1), "input: read over bound");
    Require(!ReadInputManifest(secret, directory / "dir", k_Bound), "input: directory refused");
    Require(!ReadInputManifest(secret, directory / "missing", k_Bound), "input: missing");
    // Probe replay answers what the loader recorded.
    WriteBytes(directory / "a.agni", "x");
    const auto k_Bytes = [](const Fs::path& p)
    {
        return ProbePathBytes(p);
    };
    Require(EvaluateProbe({InputProbe::Kind::Exists, k_Bytes(directory / "a.agni"), "", ""}) == "1" &&
                EvaluateProbe({InputProbe::Kind::Exists, k_Bytes(directory / "b.agni"), "", ""}) == "0" &&
                EvaluateProbe({InputProbe::Kind::Regular, k_Bytes(directory / "dir"), "", ""}) == "0" &&
                EvaluateProbe({InputProbe::Kind::Directory, k_Bytes(directory / "dir"), "", ""}) == "1" &&
                EvaluateProbe({InputProbe::Kind::Equivalent, k_Bytes(directory / "a.agni"),
                               k_Bytes(directory / "dir/../a.agni"), ""}) == "1" &&
                EvaluateProbe({InputProbe::Kind::Canonical, k_Bytes(directory / "dir/../a.agni"), "", ""}) ==
                    k_Bytes(Fs::canonical(directory / "a.agni")) &&
                EvaluateProbe({InputProbe::Kind::Canonical, k_Bytes(directory / "b.agni"), "", ""}) == "!",
            "probe replay");
    Fs::remove_all(directory);
    std::cout << "ok input manifest format: " << text.size() << " bytes, " << k_Grammar.size() << " grammar cases\n";
}
auto SignedSummary(const Digest& secret, const std::string& body) -> std::string
{
    Hasher mac(secret);
    mac.Update("agni-summary-mac-3\n").Update(body);
    return "agni-summary-3\nmac " + mac.GetHexDigest() + '\n' + body;
}
auto SignedSummaryV4(const Digest& secret, const std::string& body) -> std::string
{
    Hasher mac(secret);
    mac.Update("agni-summary-mac-4\n").Update(body);
    return "agni-summary-4\nmac " + mac.GetHexDigest() + '\n' + body;
}
auto SignedSummaryV5(const Digest& secret, const std::string& body) -> std::string
{
    Hasher mac(secret);
    mac.Update("agni-summary-mac-5\n").Update(body);
    return "agni-summary-5\nmac " + mac.GetHexDigest() + '\n' + body;
}

// P2 b4 slice 2: the size sidecar bounds the pre-load read; it is MAC'd like the file.
void SummarySizeFormat(const Digest& secret, const Fs::path& directory)
{
    const auto k_Text = FormatSummarySize(secret, 12345);
    Require(ParseSummarySize(secret, k_Text) == uint64_t{12345}, "size round trip");
    Require(!ParseSummarySize(TestKey(77), k_Text), "foreign secret's size refused");
    for (size_t at = 0; at < k_Text.size(); ++at)
    {
        auto damaged = k_Text;
        damaged[at] = static_cast<char>(static_cast<unsigned char>(damaged[at]) ^ 0x01U);
        Require(!ParseSummarySize(secret, damaged), "forged size byte " + std::to_string(at));
    }
    for (size_t keep = 0; keep < k_Text.size(); ++keep)
    {
        Require(!ParseSummarySize(secret, k_Text.substr(0, keep)), "size truncated to " + std::to_string(keep));
    }
    Require(!ParseSummarySize(secret, FormatSummarySize(secret, 0) + "x"), "trailing byte");
    // The file read must be exactly the recorded size (a grown or shrunk file is refused).
    Fs::remove_all(directory);
    Fs::create_directories(directory);
    SummaryFile one;
    one.m_Units.push_back({TestKey(1), TestKey(2), TestKey(3), {}, {}, {}, {}, {}});
    const auto k_Body = FormatSummaries(secret, one);
    const auto k_Write = [&](const Fs::path& path, const std::string& bytes)
    {
        std::ofstream(path, std::ios::binary) << bytes;
    };
    k_Write(directory / "s", k_Body);
    k_Write(directory / "s.size", FormatSummarySize(secret, k_Body.size()));
    Require(ReadSummaries(secret, directory / "s", directory / "s.size").has_value(), "sized read");
    k_Write(directory / "s.size", FormatSummarySize(secret, k_Body.size() - 1));
    Require(!ReadSummaries(secret, directory / "s", directory / "s.size"), "file over size");
    k_Write(directory / "s.size", FormatSummarySize(secret, k_Body.size() + 1));
    Require(!ReadSummaries(secret, directory / "s", directory / "s.size"), "file under size");
    Fs::remove(directory / "s.size");
    Require(!ReadSummaries(secret, directory / "s", directory / "s.size"), "no sidecar");
    Fs::remove_all(directory);
}

// P2 b4: the module summary file is untrusted input (security review points b4).
void SummaryFormat(const Digest& secret)
{
    SummaryFile written;
    SummaryFunction lazy{3, "b c:d", {true, false}};
    lazy.m_BodyStart = 7;
    lazy.m_BodyEnd = 19;
    written.m_Units.push_back({TestKey(1), TestKey(2), TestKey(8), {{0, "a", {}}, lazy}, {}, {}, {}, {}});
    written.m_Units.push_back({TestKey(3), TestKey(4), TestKey(9), {}, {TestKey(1), TestKey(5)}, {}, {}, {}});
    const auto k_Text = FormatSummaries(secret, written);
    const auto k_Read = ParseSummaries(secret, k_Text, k_Text.size());
    Require(k_Read && k_Read->m_Units.size() == 2 && k_Read->m_Units[0].m_Predict == TestKey(1) &&
                k_Read->m_Units[0].m_Input == TestKey(2) && k_Read->m_Units[0].m_Source == TestKey(8) &&
                k_Read->m_Units[0].m_Functions.size() == 2 && k_Read->m_Units[0].m_Functions[0].m_BodyEnd == 0 &&
                k_Read->m_Units[0].m_Functions[1].m_Index == 3 && k_Read->m_Units[0].m_Functions[1].m_Name == "b c:d" &&
                k_Read->m_Units[0].m_Functions[1].m_Replaces == std::vector<bool>{true, false} &&
                k_Read->m_Units[0].m_Functions[1].m_BodyStart == 7 &&
                k_Read->m_Units[0].m_Functions[1].m_BodyEnd == 19 && k_Read->m_Units[1].m_Functions.empty() &&
                k_Read->m_Units[0].m_Deps.empty() &&
                k_Read->m_Units[1].m_Deps == std::vector<Digest>{TestKey(1), TestKey(5)},
            "summary round trip");
    Require(!ParseSummaries(TestKey(77), k_Text, k_Text.size()), "foreign secret's summary refused");
    for (size_t at = 0; at < k_Text.size(); ++at)
    {
        auto damaged = k_Text;
        damaged[at] = static_cast<char>(static_cast<unsigned char>(damaged[at]) ^ 0x01U);
        Require(!ParseSummaries(secret, damaged, k_Text.size()), "forged byte " + std::to_string(at));
    }
    for (size_t keep = 0; keep < k_Text.size(); ++keep)
    {
        Require(!ParseSummaries(secret, k_Text.substr(0, keep), k_Text.size()), "truncated to " + std::to_string(keep));
    }
    Require(!ParseSummaries(secret, k_Text, k_Text.size() - 1), "over the read bound");
    Require(ParseSummaries(secret, SignedSummary(secret, ""), 1024).has_value(), "empty body is valid");
    // Authenticated but malformed: the grammar is strict even under a valid MAC.
    const auto k_P = ToHex(TestKey(5));
    const auto k_I = ToHex(TestKey(6)) + ' ' + ToHex(TestKey(7));
    const auto k_Q = ToHex(TestKey(10));
    const auto k_J = ToHex(TestKey(6)) + ' ' + ToHex(TestKey(12));
    Require(ParseSummaries(secret,
                           SignedSummary(secret, "unit " + k_P + ' ' + k_I + " 1\nfn 0 - 0:4294967295 1:a\nunit " +
                                                     k_Q + ' ' + k_J + " 0\n"),
                           1U << 20U)
                .has_value(),
            "span at the offset limit, shared input digest");
    const std::map<std::string, std::string> k_Bad = {
        {"unknown line", "junk\n"},
        {"missing newline", "unit " + k_P + ' ' + k_I + " 0"},
        {"count over", "unit " + k_P + ' ' + k_I + " 1\n"},
        {"leading zero", "unit " + k_P + ' ' + k_I + " 01\nfn 0 - - 1:a\n"},
        {"upper hex", "unit " + ToHex(TestKey(5)).replace(0, 1, "A") + ' ' + k_I + " 0\n"},
        {"missing source", "unit " + k_P + ' ' + ToHex(TestKey(6)) + " 0\n"},
        {"duplicate predict", "unit " + k_P + ' ' + k_I + " 0\nunit " + k_P + ' ' + k_J + " 0\n"},
        {"duplicate source", "unit " + k_P + ' ' + k_I + " 0\nunit " + k_Q + ' ' + k_I + " 0\n"},
        {"index order", "unit " + k_P + ' ' + k_I + " 2\nfn 1 - - 1:a\nfn 1 - - 1:b\n"},
        {"bad bit", "unit " + k_P + ' ' + k_I + " 1\nfn 0 012 - 1:a\n"},
        {"name length", "unit " + k_P + ' ' + k_I + " 1\nfn 0 - - 2:a\n"},
        {"missing span", "unit " + k_P + ' ' + k_I + " 1\nfn 0 - 1:a\n"},
        {"empty span", "unit " + k_P + ' ' + k_I + " 1\nfn 0 - 4:4 1:a\n"},
        {"reversed span", "unit " + k_P + ' ' + k_I + " 1\nfn 0 - 5:4 1:a\n"},
        {"span over limit", "unit " + k_P + ' ' + k_I + " 1\nfn 0 - 0:4294967296 1:a\n"},
        {"span leading zero", "unit " + k_P + ' ' + k_I + " 1\nfn 0 - 01:4 1:a\n"},
        {"span no colon", "unit " + k_P + ' ' + k_I + " 1\nfn 0 - 14 1:a\n"},
        {"function count bound", "unit " + k_P + ' ' + k_I + ' ' + std::to_string(k_SummaryFunctionLimit + 1) + "\n"},
        // P2 a4b: copy deps follow the unit's fn lines, strictly ascending, lower-case hex.
        {"dep before fn", "unit " + k_P + ' ' + k_I + " 1\ndep " + k_Q + "\nfn 0 - - 1:a\n"},
        {"dep repeated", "unit " + k_P + ' ' + k_I + " 0\ndep " + k_Q + "\ndep " + k_Q + '\n'},
        // P2 a7: a unit never copies from itself.
        {"dep self", "unit " + k_P + ' ' + k_I + " 0\ndep " + k_P + '\n'},
        {"dep self after another", "unit " + k_Q + ' ' + k_J + " 0\ndep " + k_P + "\ndep " + k_Q + '\n'},
        {"dep descending", "unit " + k_P + ' ' + k_I + " 0\ndep " + k_Q + "\ndep " + k_P + '\n'},
        {"dep short", "unit " + k_P + ' ' + k_I + " 0\ndep " + k_P.substr(1) + '\n'},
        {"dep upper hex", "unit " + k_P + ' ' + k_I + " 0\ndep " + ToHex(TestKey(5)).replace(0, 1, "A") + '\n'},
        {"dep no unit", "dep " + k_P + '\n'},
        {"dep missing newline", "unit " + k_P + ' ' + k_I + " 0\ndep " + k_P},
    };
    Require(ParseSummaries(secret,
                           SignedSummary(secret, "unit " + k_P + ' ' + k_I + " 1\nfn 0 - - 1:a\ndep " + k_Q + "\ndep " +
                                                     ToHex(TestKey(13)) + '\n'),
                           1U << 20U)
                .has_value(),
            "copy deps after the fn lines");
    for (const auto& [k_Name, k_Body] : k_Bad)
    {
        Require(!ParseSummaries(secret, SignedSummary(secret, k_Body), 1U << 20U), "summary grammar: " + k_Name);
    }
    std::printf("ok summary format: %zu bytes, %zu grammar cases\n", k_Text.size(), k_Bad.size());
}

void SummaryFxFormat(const Digest& secret, const Fs::path& directory)
{
    const auto k_ParseChecked = [&](const Digest& k, std::string_view bytes, size_t maxBytes)
    {
        auto res = ParseSummariesChecked(k, bytes, maxBytes);
        if (!res)
        {
            Fail("unexpected SummaryStale in ParseSummariesChecked");
        }
        return *res;
    };
    const auto k_ReadChecked = [&](const Digest& k, const Fs::path& file, const Fs::path& sizeFile)
    {
        auto res = ReadSummariesChecked(k, file, sizeFile);
        if (!res)
        {
            Fail("unexpected SummaryStale in ReadSummariesChecked");
        }
        return *res;
    };
    const auto k_EnterUnitChecked = [&](BodySummaries& bs, Program& prog, size_t idx)
    {
        const auto k_Res = bs.EnterUnit(prog, idx, ParseLazyBody);
        if (!k_Res)
        {
            Fail("unexpected SummaryStale in EnterUnit");
        }
    };
    const auto k_ExpectStale = [&](const std::string& label, auto&& fn)
    {
        Require(!fn(), "expected SummaryStale for " + label);
    };

    SummaryFile written;
    UnitSummary u;
    u.m_Predict = TestKey(21);
    u.m_Input = TestKey(22);
    u.m_Source = TestKey(23);
    u.m_Functions.push_back({0, "mod::plain", {true, false}, 10, 42});
    u.m_Deps.push_back(TestKey(20));
    u.m_Effects = {
        {SummaryEffect::TypeInstance, "std::vec", "Vec", {"Result<ArrayList<Option<i32>>, io::Error>"}},
        {SummaryEffect::Tuple, "", "", {"i32", "fn(i32, &mut StringView) -> bool"}},
        {SummaryEffect::ResultShape, "", "", {"String", "io::Error"}},
        {SummaryEffect::DynamicCall, "pkg::Logger", "log", {"pkg::FileSink"}},
        {SummaryEffect::GenericCall, "mod::helper", "", {"u64", "StringView"}},
        {SummaryEffect::Closure, "mod::caller#0", "cap:a,b", {"i32", "&u8"}},
        {SummaryEffect::AsyncOperation, "mod::fetch", "", {"String"}},
        {SummaryEffect::AsyncPoll, "mod::fetch#op", "", {}},
        {SummaryEffect::OperationPoll, "mod::fetch#poll", "", {}},
        {SummaryEffect::WriteInstance, "std::fmt::write", "", {"pkg::Buf"}},
    };
    written.m_Units.push_back(u);
    const auto k_Text = FormatSummaries(secret, written);
    Require(k_Text.starts_with("agni-summary-4\n"), "v4 header written");

    const auto k_Read = k_ParseChecked(secret, k_Text, k_Text.size());
    Require(k_Read.m_Units.size() == 1 && k_Read.m_Units[0].m_Effects == u.m_Effects, "v4 fx round trip");

    Fs::remove_all(directory);
    Fs::create_directories(directory);
    {
        std::ofstream(directory / "s4", std::ios::binary) << k_Text;
        std::ofstream(directory / "s4.size", std::ios::binary) << FormatSummarySize(secret, k_Text.size());
    }
    const auto k_DiskRead = k_ReadChecked(secret, directory / "s4", directory / "s4.size");
    Require(k_DiskRead.m_Units.size() == 1 && k_DiskRead.m_Units[0].m_Effects == u.m_Effects,
            "v4 fx checked disk read");
    {
        std::ofstream(directory / "s4.size", std::ios::binary) << FormatSummarySize(secret, k_Text.size() - 1);
    }
    k_ExpectStale("oversize disk read",
                  [&]
                  {
                      return ReadSummariesChecked(secret, directory / "s4", directory / "s4.size").has_value();
                  });
    Fs::remove_all(directory);

    // Wrong key, byte-level tamper, truncation, and read bound overflow -> SummaryStale.
    k_ExpectStale("foreign key",
                  [&]
                  {
                      return ParseSummariesChecked(TestKey(77), k_Text, k_Text.size()).has_value();
                  });
    for (size_t at = 0; at < k_Text.size(); ++at)
    {
        auto damaged = k_Text;
        damaged[at] = static_cast<char>(static_cast<unsigned char>(damaged[at]) ^ 0x01U);
        k_ExpectStale("tampered byte " + std::to_string(at),
                      [&]
                      {
                          return ParseSummariesChecked(secret, damaged, k_Text.size()).has_value();
                      });
    }
    for (size_t keep = 0; keep < k_Text.size(); ++keep)
    {
        k_ExpectStale("truncated to " + std::to_string(keep),
                      [&]
                      {
                          return ParseSummariesChecked(secret, k_Text.substr(0, keep), k_Text.size()).has_value();
                      });
    }
    k_ExpectStale("read bound exceeded",
                  [&]
                  {
                      return ParseSummariesChecked(secret, k_Text, k_Text.size() - 1).has_value();
                  });

    // Version compatibility: v3 & v4 read cleanly without sdep; cross-version MAC & unsupported
    // headers fail.
    const auto k_P = ToHex(TestKey(30));
    const auto k_I = ToHex(TestKey(31)) + ' ' + ToHex(TestKey(32));
    const auto k_V3Ok = k_ParseChecked(secret, SignedSummary(secret, "unit " + k_P + ' ' + k_I + " 0\n"), 1U << 20U);
    Require(k_V3Ok.m_Units.size() == 1 && k_V3Ok.m_Units[0].m_Effects.empty(), "v3 compat without fx");
    const auto k_V4Ok = k_ParseChecked(
        secret, SignedSummaryV4(secret, "unit " + k_P + ' ' + k_I + " 0\nfx tuple 0: 0: 0\n"), 1U << 20U);
    Require(k_V4Ok.m_Units.size() == 1 && k_V4Ok.m_Units[0].m_Effects.size() == 1 &&
                k_V4Ok.m_Units[0].m_SurfaceDeps.empty(),
            "v4 compat without sdep");
    k_ExpectStale("v3 with fx rejected",
                  [&]
                  {
                      return ParseSummariesChecked(
                                 secret, SignedSummary(secret, "unit " + k_P + ' ' + k_I + " 0\nfx tuple 0: 0: 0\n"),
                                 1U << 20U)
                          .has_value();
                  });
    k_ExpectStale("v4 with sdep rejected",
                  [&]
                  {
                      const auto k_K = ToHex(TestKey(34));
                      return ParseSummariesChecked(secret,
                                                   SignedSummaryV4(secret, "unit " + k_P + ' ' + k_I + " 0\nsdep " +
                                                                               k_K + " 1 0 " + k_K + ' ' + k_K + ' ' +
                                                                               k_K + ' ' + k_K + '\n'),
                                                   1U << 20U)
                          .has_value();
                  });
    k_ExpectStale("v4 mac on v3 header",
                  [&]
                  {
                      Hasher mac(secret);
                      const std::string k_Body = "unit " + k_P + ' ' + k_I + " 0\n";
                      mac.Update("agni-summary-mac-4\n").Update(k_Body);
                      return ParseSummariesChecked(secret, "agni-summary-3\nmac " + mac.GetHexDigest() + '\n' + k_Body,
                                                   1U << 20U)
                          .has_value();
                  });
    k_ExpectStale("v4 mac on v5 header",
                  [&]
                  {
                      Hasher mac(secret);
                      const std::string k_Body = "unit " + k_P + ' ' + k_I + " 0\n";
                      mac.Update("agni-summary-mac-4\n").Update(k_Body);
                      return ParseSummariesChecked(secret, "agni-summary-5\nmac " + mac.GetHexDigest() + '\n' + k_Body,
                                                   1U << 20U)
                          .has_value();
                  });
    k_ExpectStale("unknown v6 header",
                  [&]
                  {
                      Hasher mac(secret);
                      const std::string k_Body = "unit " + k_P + ' ' + k_I + " 0\n";
                      mac.Update("agni-summary-mac-5\n").Update(k_Body);
                      return ParseSummariesChecked(secret, "agni-summary-6\nmac " + mac.GetHexDigest() + '\n' + k_Body,
                                                   1U << 20U)
                          .has_value();
                  });

    // Authenticated malformed, oversized, unbalanced, and misordered fx lines -> SummaryStale.
    const std::string k_DeepOk(k_SummaryEffectDepthLimit, '<');
    const std::string k_DeepOkClose(k_SummaryEffectDepthLimit, '>');
    Require(ValidateRecordedEffect({SummaryEffect::Tuple, "", "", {k_DeepOk + "T" + k_DeepOkClose}}),
            "depth at exact limit allowed");
    const std::string k_OverDeep =
        std::string(k_SummaryEffectDepthLimit + 1, '<') + "T" + std::string(k_SummaryEffectDepthLimit + 1, '>');
    Require(!ValidateRecordedEffect({SummaryEffect::Tuple, "", "", {k_OverDeep}}), "over-deep nesting rejected");
    Require(!ValidateRecordedEffect({SummaryEffect::Diagnostic, "x", "", {}}), "non-replayable effect rejected");
    const std::string k_OverStr(k_SummaryEffectStrLimit + 1, 'a');
    Require(!ValidateRecordedEffect({SummaryEffect::GenericCall, k_OverStr, "", {}}), "oversized primary rejected");

    const std::string k_BaseU = "unit " + k_P + ' ' + k_I + " 0\n";
    const std::map<std::string, std::string> k_BadFx = {
        {"unknown fx kind", k_BaseU + "fx bogus 0: 0: 0\n"},
        {"non-replayable kind diagnostic", k_BaseU + "fx diagnostic 1:a 0: 0\n"},
        {"missing newline", k_BaseU + "fx tuple 0: 0: 0"},
        {"trailing space", k_BaseU + "fx tuple 0: 0: 0 \n"},
        {"extra arg after zero", k_BaseU + "fx tuple 0: 0: 0 1:a\n"},
        {"arg count mismatch", k_BaseU + "fx tuple 0: 0: 2 1:a\n"},
        {"bad primary len", k_BaseU + "fx tuple 2:a 0: 0\n"},
        {"leading zero arg count", k_BaseU + "fx tuple 0: 0: 01 1:a\n"},
        {"unbalanced angle", k_BaseU + "fx tuple 0: 0: 1 7:Vec<i32\n"},
        {"over-deep nesting",
         k_BaseU + "fx tuple 0: 0: 1 " + std::to_string(k_OverDeep.size()) + ':' + k_OverDeep + '\n'},
        {"oversized string", k_BaseU + "fx tuple " + std::to_string(k_OverStr.size()) + ':' + k_OverStr + " 0: 0\n"},
        {"embedded nul", k_BaseU + "fx tuple 0: 0: 1 3:" + std::string("a\0b", 3) + '\n'},
        {"too many args", k_BaseU + "fx tuple 0: 0: " + std::to_string(k_SummaryEffectArgLimit + 1) + '\n'},
        {"fx before fn", "unit " + k_P + ' ' + k_I + " 1\nfx tuple 0: 0: 0\nfn 0 - - 1:a\n"},
        {"dep after fx", k_BaseU + "fx tuple 0: 0: 0\ndep " + ToHex(TestKey(33)) + '\n'},
        {"fx without unit", "fx tuple 0: 0: 0\n"},
    };
    for (const auto& [k_Name, k_Body] : k_BadFx)
    {
        k_ExpectStale("fx grammar: " + k_Name,
                      [&]
                      {
                          return ParseSummariesChecked(secret, SignedSummaryV4(secret, k_Body), 1U << 20U).has_value();
                      });
    }

    // format_summaries skips the entire unit (never signs a partial fx log) if any effect is
    // invalid/oversized.
    {
        SummaryFile partial;
        UnitSummary badKind = u;
        badKind.m_Predict = TestKey(40);
        badKind.m_Source = TestKey(41);
        badKind.m_Effects.push_back({SummaryEffect::Diagnostic, "x", "", {}});
        UnitSummary badSize = u;
        badSize.m_Predict = TestKey(42);
        badSize.m_Source = TestKey(43);
        badSize.m_Effects = {{SummaryEffect::GenericCall, k_OverStr, "", {}}};
        UnitSummary goodUnit;
        goodUnit.m_Predict = TestKey(44);
        goodUnit.m_Input = TestKey(45);
        goodUnit.m_Source = TestKey(46);
        goodUnit.m_Effects = {{SummaryEffect::Tuple, "", "", {"bool"}}};
        partial.m_Units.push_back(badKind);
        partial.m_Units.push_back(badSize);
        partial.m_Units.push_back(goodUnit);
        const auto k_PartialBytes = FormatSummaries(secret, partial);
        const auto k_PartialParsed = k_ParseChecked(secret, k_PartialBytes, k_PartialBytes.size());
        Require(k_PartialParsed.m_Units.size() == 1 && k_PartialParsed.m_Units[0].m_Predict == goodUnit.m_Predict &&
                    k_PartialParsed.m_Units[0].m_Effects == goodUnit.m_Effects,
                "format_summaries drops whole unit on invalid/oversized effect");
    }

    // BodySummaries::EnterUnit / take_summary throws SummaryStale when effects are non-empty and
    // replay_effect is null (or returns false), and replays all effects when wired.
    {
        Program prog;
        auto unitPtr = std::make_unique<Unit>();
        unitPtr->m_Storage = std::make_unique<Source>(Source{"m.agni", "module m;\n", {}});
        unitPtr->m_Source = unitPtr->m_Storage.get();
        unitPtr->m_Module.m_Name = "m";
        prog.m_Units.push_back(std::move(unitPtr));

        const std::string k_Ctx = "test-ctx";
        const std::string k_Udigest = UnitInputDigest(prog, 0);
        Hasher ph(secret);
        ph.Update("agni-summary-predict-1\n");
        ph.Update(std::to_string(k_Ctx.size()) + "\n").Update(k_Ctx);
        ph.Update(k_Udigest);
        const Digest k_Pred = ph.GetDigest();

        BodySummaries bs;
        bs.m_Secret = secret;
        bs.m_Context = k_Ctx;
        UnitSummary recorded;
        recorded.m_Predict = k_Pred;
        std::copy(k_Udigest.begin(), k_Udigest.end(), recorded.m_Input.begin());
        recorded.m_Source = SummarySourceKey(secret, k_Ctx, *prog.m_Units[0]->m_Source);
        recorded.m_Effects = {{SummaryEffect::Tuple, "", "", {"i32"}}};
        bs.m_Loaded.m_Units.push_back(recorded);
        bs.Index();

        bs.Begin(prog);
        k_ExpectStale("null replay_effect on non-empty effects",
                      [&]
                      {
                          return bs.EnterUnit(prog, 0, ParseLazyBody).has_value();
                      });
        Require(!bs.Skips(0), "null replay_effect must not mark unit skipped");

        bs.m_ReplayEffect = [](const RecordedEffect&)
        {
            return false;
        };
        bs.Begin(prog);
        k_ExpectStale("failing replay_effect",
                      [&]
                      {
                          return bs.EnterUnit(prog, 0, ParseLazyBody).has_value();
                      });
        Require(!bs.Skips(0), "failing replay_effect must not mark unit skipped");

        std::vector<RecordedEffect> replayed;
        bs.m_ReplayEffect = [&](const RecordedEffect& fx)
        {
            replayed.push_back(fx);
            return true;
        };
        bs.Begin(prog);
        k_EnterUnitChecked(bs, prog, 0);
        Require(bs.Skips(0) && replayed == recorded.m_Effects, "valid replay_effect skips & replays");
    }

    std::printf("ok summary fx format: %zu bytes, %zu tamper/grammar cases\n", k_Text.size(), k_BadFx.size());
}

void SummaryReachFormat(const Digest& secret, const Fs::path& directory)
{
    Fs::create_directories(directory);
    const auto k_SignedReach = [&](const std::string& body)
    {
        Hasher hasher(secret);
        hasher.Update("agni-summary-reach-mac-1\n").Update(body);
        return "agni-summary-reach-1\nmac " + ToHex(hasher.GetDigest()) + '\n' + body;
    };
    const auto k_P = ToHex(TestKey(5));
    const std::string k_Valid = k_SignedReach("unit " + k_P + " 1\nfn 3:foo 1 1\nc 3:bar\nt 3:Baz\n");
    const auto k_Parsed = ParseSummaryReach(secret, k_Valid, k_Valid.size());
    const std::string k_Pbytes = DigestToBytes(TestKey(5));
    Require(k_Parsed && k_Parsed->m_Units.size() == 1 &&
                k_Parsed->m_Units.at(k_Pbytes).at("foo").m_Callees == std::vector<std::string>{"bar"} &&
                k_Parsed->m_Units.at(k_Pbytes).at("foo").m_NominalTypes == std::vector<std::string>{"Baz"},
            "summary_reach round trip");
    // 1. Tampered MAC / wrong secret / single flipped byte.
    Require(!ParseSummaryReach(TestKey(77), k_Valid, k_Valid.size()), "foreign secret summary_reach refused");
    for (size_t at = 0; at < k_Valid.size(); ++at)
    {
        auto damaged = k_Valid;
        damaged[at] = static_cast<char>(static_cast<unsigned char>(damaged[at]) ^ 0x01U);
        Require(!ParseSummaryReach(secret, damaged, k_Valid.size()), "forged summary_reach byte " + std::to_string(at));
    }
    // 2. Truncated file / payload.
    for (size_t keep = 0; keep < k_Valid.size(); ++keep)
    {
        Require(!ParseSummaryReach(secret, k_Valid.substr(0, keep), k_Valid.size()),
                "truncated summary_reach to " + std::to_string(keep));
    }
    // 3. Corrupted / oversized counts under a valid MAC (must clamp/reject without huge reserve).
    const std::vector<std::pair<std::string, std::string>> k_BadCounts = {
        {"fn_count exceeds remaining bytes", "unit " + k_P + " 100000\n"},
        {"c_count exceeds remaining bytes", "unit " + k_P + " 1\nfn 1:a 5000000 0\n"},
        {"t_count exceeds remaining bytes", "unit " + k_P + " 1\nfn 1:a 0 5000000\n"},
        {"c_count + t_count exceeds remaining bytes", "unit " + k_P + " 1\nfn 1:a 2 2\nc 1:x\n"},
    };
    for (const auto& [k_Name, k_Body] : k_BadCounts)
    {
        Require(!ParseSummaryReach(secret, k_SignedReach(k_Body), 1U << 20U), "summary_reach bounds: " + k_Name);
    }
    // 4. Oversize payload & file on disk exceeding max_bytes.
    Require(!ParseSummaryReach(secret, k_Valid, k_Valid.size() - 1), "summary_reach over memory bound");
    const auto k_ReachPath = directory / "summaries.reach";
    {
        std::ofstream out(k_ReachPath, std::ios::binary);
        out << k_Valid;
    }
    Require(ReadSummaryReach(secret, k_ReachPath, k_Valid.size()).has_value(), "read_summary_reach valid");
    Require(!ReadSummaryReach(secret, k_ReachPath, k_Valid.size() - 1), "read_summary_reach oversize file refused");
    Fs::remove_all(directory);
    std::printf("ok summary_reach format\n");
}

void SplitSurfaceFormat(const Digest& secret, const Fs::path& directory)
{
    const auto k_ExpectStale = [&](const std::string& label, auto&& fn)
    {
        Require(!fn(), "split-surface expected SummaryStale for " + label);
    };

    const auto k_Base = ComputeSplitSurfaceHash("decl v1", "layout v1", "borrow v1", "inline v1");
    const Digest k_UpstreamKey = TestKey(50);
    const Source k_ImpSrc{"importer.agni", "module importer;\nimport up;\n", {}};

    const uint8_t k_MDecl = SurfaceFacetMask(SurfaceFacet::Decl);
    const uint8_t k_MLayout = SurfaceFacetMask(SurfaceFacet::Layout);
    const uint8_t k_MBorrow = SurfaceFacetMask(SurfaceFacet::BorrowExport);
    const uint8_t k_MInline = SurfaceFacetMask(SurfaceFacet::Inline);

    const auto k_MakeKey = [&](uint8_t mask, bool replaceBit, const SplitSurfaceHash& s)
    {
        const std::vector<SurfaceDependency> k_Deps{{k_UpstreamKey, mask, replaceBit, s}};
        return ComputeImporterSummaryKey(secret, "ctx-l4-4", k_ImpSrc, k_Deps);
    };

    const Digest k_BaseKDecl = k_MakeKey(k_MDecl, false, k_Base);
    const Digest k_BaseKLayout = k_MakeKey(k_MDecl | k_MLayout, false, k_Base);
    const Digest k_BaseKBorrow = k_MakeKey(k_MDecl | k_MBorrow, false, k_Base);
    const Digest k_BaseKInline = k_MakeKey(k_MInline, false, k_Base);
    const Digest k_BaseKBorrowRep = k_MakeKey(k_MDecl | k_MBorrow, true, k_Base);
    Require(k_BaseKBorrowRep != k_BaseKBorrow,
            "replace bit must invalidate even when all 4 surface facets are identical");

    // 1. Flip one facet at a time; ONLY consumers of that facet change key or miss match.
    struct FacetProbe
    {
        std::string m_Name;
        SplitSurfaceHash m_Edited;
        uint8_t m_ExpectedBit;
        bool m_ExpectDecl;
        bool m_ExpectLayout;
        bool m_ExpectBorrow;
        bool m_ExpectInline;
    };
    const std::vector<FacetProbe> k_Probes = {
        {"decl", ComputeSplitSurfaceHash("decl v2", "layout v1", "borrow v1", "inline v1"), k_MDecl, false, false,
         false, true},
        {"layout", ComputeSplitSurfaceHash("decl v1", "layout v2", "borrow v1", "inline v1"), k_MLayout, true, false,
         true, true},
        {"borrow_export", ComputeSplitSurfaceHash("decl v1", "layout v1", "borrow v2", "inline v1"), k_MBorrow, true,
         true, false, true},
        {"inline", ComputeSplitSurfaceHash("decl v1", "layout v1", "borrow v1", "inline v2"), k_MInline, true, true,
         true, false},
    };
    for (const auto& probe : k_Probes)
    {
        Require(SplitSurfaceChangedMask(k_Base, probe.m_Edited) == probe.m_ExpectedBit,
                "changed mask mismatch for " + probe.m_Name);
        Require(SurfaceDependencyMatches({k_UpstreamKey, k_MDecl, false, k_Base}, probe.m_Edited, false) ==
                    probe.m_ExpectDecl,
                "decl cutoff mismatch for " + probe.m_Name);
        Require(SurfaceDependencyMatches({k_UpstreamKey, k_MDecl | k_MLayout, false, k_Base}, probe.m_Edited, false) ==
                    probe.m_ExpectLayout,
                "layout cutoff mismatch for " + probe.m_Name);
        Require(SurfaceDependencyMatches({k_UpstreamKey, k_MDecl | k_MBorrow, false, k_Base}, probe.m_Edited, false) ==
                    probe.m_ExpectBorrow,
                "borrow cutoff mismatch for " + probe.m_Name);
        Require(SurfaceDependencyMatches({k_UpstreamKey, k_MInline, false, k_Base}, probe.m_Edited, false) ==
                    probe.m_ExpectInline,
                "inline cutoff mismatch for " + probe.m_Name);

        Require((k_MakeKey(k_MDecl, false, probe.m_Edited) == k_BaseKDecl) == probe.m_ExpectDecl,
                "decl key cutoff mismatch for " + probe.m_Name);
        Require((k_MakeKey(k_MDecl | k_MLayout, false, probe.m_Edited) == k_BaseKLayout) == probe.m_ExpectLayout,
                "layout key cutoff mismatch for " + probe.m_Name);
        Require((k_MakeKey(k_MDecl | k_MBorrow, false, probe.m_Edited) == k_BaseKBorrow) == probe.m_ExpectBorrow,
                "borrow key cutoff mismatch for " + probe.m_Name);
        Require((k_MakeKey(k_MInline, false, probe.m_Edited) == k_BaseKInline) == probe.m_ExpectInline,
                "inline key cutoff mismatch for " + probe.m_Name);
    }

    // Replace bit flip with identical surface digests must immediately mismatch.
    Require(!SurfaceDependencyMatches({k_UpstreamKey, k_MBorrow, false, k_Base}, k_Base, true),
            "replace bit flip false->true must invalidate");
    Require(!SurfaceDependencyMatches({k_UpstreamKey, k_MBorrow, true, k_Base}, k_Base, false),
            "replace bit flip true->false must invalidate");

    // 2. agni-summary-5 sdep round-trip, tamper/bounded rejection -> SummaryStale.
    SummaryFile sf;
    UnitSummary u;
    u.m_Predict = TestKey(60);
    u.m_Input = TestKey(61);
    u.m_Source = TestKey(62);
    u.m_Functions.push_back({0, "importer::use_up", {false, true}, 0, 0});
    u.m_SurfaceDeps = {
        {TestKey(63), static_cast<uint8_t>(k_MDecl | k_MLayout), false, k_Base},
        {TestKey(64), static_cast<uint8_t>(k_MBorrow | k_MInline), true, k_Probes[2].m_Edited},
    };
    sf.m_Units.push_back(u);
    const std::string k_S5 = FormatSummaries(secret, sf);
    Require(k_S5.starts_with("agni-summary-5\n"), "format_summaries emits v5");
    const auto k_S5Parsed = ParseSummariesChecked(secret, k_S5, k_S5.size());
    Require(k_S5Parsed && k_S5Parsed->m_Units.size() == 1 && k_S5Parsed->m_Units[0].m_SurfaceDeps == u.m_SurfaceDeps,
            "sdep round trip");

    Fs::remove_all(directory);
    Fs::create_directories(directory);
    {
        std::ofstream(directory / "s5", std::ios::binary) << k_S5;
        std::ofstream(directory / "s5.size", std::ios::binary) << FormatSummarySize(secret, k_S5.size());
    }
    const auto k_S5Disk = ReadSummariesChecked(secret, directory / "s5", directory / "s5.size");
    Require(k_S5Disk && k_S5Disk->m_Units.size() == 1 && k_S5Disk->m_Units[0].m_SurfaceDeps == u.m_SurfaceDeps,
            "v5 checked disk read");
    k_ExpectStale("v5 wrong secret",
                  [&]
                  {
                      return ParseSummariesChecked(TestKey(77), k_S5, k_S5.size()).has_value();
                  });
    k_ExpectStale("v5 trailing garbage",
                  [&]
                  {
                      return ParseSummariesChecked(secret, k_S5 + "junk\n", k_S5.size() + 5).has_value();
                  });
    k_ExpectStale("v5 max_bytes exceeded",
                  [&]
                  {
                      return ParseSummariesChecked(secret, k_S5, k_S5.size() - 1).has_value();
                  });
    for (size_t at = 0; at < k_S5.size(); at += std::max<size_t>(1, k_S5.size() / 40))
    {
        auto damaged = k_S5;
        damaged[at] = static_cast<char>(static_cast<unsigned char>(damaged[at]) ^ 0x01U);
        k_ExpectStale("v5 tamper @" + std::to_string(at),
                      [&]
                      {
                          return ParseSummariesChecked(secret, damaged, k_S5.size()).has_value();
                      });
    }
    for (size_t keep = 0; keep < k_S5.size(); keep += std::max<size_t>(1, k_S5.size() / 24))
    {
        k_ExpectStale("v5 truncated @" + std::to_string(keep),
                      [&]
                      {
                          return ParseSummariesChecked(secret, k_S5.substr(0, keep), k_S5.size()).has_value();
                      });
    }

    const std::string k_P = ToHex(TestKey(70));
    const std::string k_Iv = ToHex(TestKey(71)) + ' ' + ToHex(TestKey(72));
    const std::string k_Uk = ToHex(TestKey(73));
    const std::string k_D4 = k_Uk + ' ' + k_Uk + ' ' + k_Uk + ' ' + k_Uk;
    const std::string k_UnitHdr = "unit " + k_P + ' ' + k_Iv + " 0\n";
    const std::vector<std::pair<std::string, std::string>> k_BadSdep = {
        {"zero mask", k_UnitHdr + "sdep " + k_Uk + " 0 0 " + k_D4 + '\n'},
        {"over mask 16", k_UnitHdr + "sdep " + k_Uk + " 16 0 " + k_D4 + '\n'},
        {"leading zero mask", k_UnitHdr + "sdep " + k_Uk + " 01 0 " + k_D4 + '\n'},
        {"bad replace bit", k_UnitHdr + "sdep " + k_Uk + " 1 2 " + k_D4 + '\n'},
        {"missing inline digest", k_UnitHdr + "sdep " + k_Uk + " 1 0 " + k_Uk + ' ' + k_Uk + ' ' + k_Uk + '\n'},
        {"extra token", k_UnitHdr + "sdep " + k_Uk + " 1 0 " + k_D4 + " deadbeef\n"},
        {"upper hex digest", k_UnitHdr + "sdep " + k_Uk + " 1 0 " + k_D4.substr(0, k_D4.size() - 1) + "A\n"},
        {"self dep", k_UnitHdr + "sdep " + k_P + " 1 0 " + k_D4 + '\n'},
        {"duplicate dep", k_UnitHdr + "sdep " + k_Uk + " 1 0 " + k_D4 + "\nsdep " + k_Uk + " 2 0 " + k_D4 + '\n'},
        {"sdep before fn", "unit " + k_P + ' ' + k_Iv + " 1\nsdep " + k_Uk + " 1 0 " + k_D4 + "\nfn 0 - - 1:a\n"},
        {"sdep without unit", "sdep " + k_Uk + " 1 0 " + k_D4 + '\n'},
    };
    for (const auto& [k_Name, k_Body] : k_BadSdep)
    {
        k_ExpectStale("bad sdep: " + k_Name,
                      [&]
                      {
                          return ParseSummariesChecked(secret, SignedSummaryV5(secret, k_Body), 1U << 20U).has_value();
                      });
    }

    // format_summaries drops units with invalid mask (0) or self-dep cleanly.
    {
        SummaryFile invalidSf;
        UnitSummary badU = u;
        badU.m_SurfaceDeps = {{TestKey(63), 0, false, k_Base}};
        invalidSf.m_Units.push_back(badU);
        const auto k_CleanBytes = FormatSummaries(secret, invalidSf);
        const auto k_CleanParsed = ParseSummariesChecked(secret, k_CleanBytes, k_CleanBytes.size());
        Require(k_CleanParsed && k_CleanParsed->m_Units.empty(), "format_summaries drops invalid sdep mask=0");
    }

    // 3. BodySummaries::take_summary honors sdep early cutoff vs invalidation.
    {
        Program prog;
        auto unitPtr = std::make_unique<Unit>();
        unitPtr->m_Storage = std::make_unique<Source>(k_ImpSrc);
        unitPtr->m_Source = unitPtr->m_Storage.get();
        unitPtr->m_Module.m_Name = "importer";
        prog.m_Units.push_back(std::move(unitPtr));

        const std::string k_Ctx = "sdep-live";
        const std::string k_Udigest = UnitInputDigest(prog, 0);
        Hasher ph(secret);
        ph.Update("agni-summary-predict-1\n");
        ph.Update(std::to_string(k_Ctx.size()) + '\n').Update(k_Ctx);
        ph.Update(k_Udigest);
        const Digest k_Pred = ph.GetDigest();

        UnitSummary rec;
        rec.m_Predict = k_Pred;
        std::copy(k_Udigest.begin(), k_Udigest.end(), rec.m_Input.begin());
        rec.m_Source = SummarySourceKey(secret, k_Ctx, *prog.m_Units[0]->m_Source);
        rec.m_SurfaceDeps = {{k_UpstreamKey, static_cast<uint8_t>(k_MDecl | k_MLayout), false, k_Base}};

        const auto k_RunTake = [&](const SplitSurfaceHash& curSurf, bool curRep) -> bool
        {
            BodySummaries bs;
            bs.m_Secret = secret;
            bs.m_Context = k_Ctx;
            bs.m_Loaded.m_Units = {rec};
            bs.Index();
            bs.Begin(prog);
            bs.m_CurrentSurfaceStates.emplace(DigestToBytes(k_UpstreamKey), std::make_pair(curSurf, curRep));
            Require(bs.EnterUnit(prog, 0, ParseLazyBody).has_value(), "EnterUnit succeeded");

            // A one-unit recheck clears stale edges. A summary hit retains its cached masks.
            prog.m_ConsumedSurfaces.resize(1);
            prog.m_ConsumedSurfaces[0][1] = k_MDecl;
            prog.m_BodySummaries = &bs;
            Require(CollectConsumedSurfaces(prog).has_value(), "single-unit surface collection failed");
            prog.m_BodySummaries = nullptr;
            Require(prog.m_ConsumedSurfaces[0].contains(1) == bs.Skips(0),
                    "single-unit surface mask follows summary reuse");
            return bs.Skips(0);
        };

        // Unconsumed facets (`borrow_export`, `inline`) edited -> early cutoff HIT!
        const auto k_OnlyUnconsumed = ComputeSplitSurfaceHash("decl v1", "layout v1", "borrow v9", "inline v9");
        Require(k_RunTake(k_OnlyUnconsumed, false), "take_summary early cutoff on unconsumed facets");
        // Consumed facet (`layout`) edited -> MISS!
        Require(!k_RunTake(k_Probes[1].m_Edited, false), "take_summary miss on consumed layout facet");
        // Replace bit toggled -> MISS!
        Require(!k_RunTake(k_Base, true), "take_summary miss on replace_bit change");

        // Even a single-unit program must validate import indices.
        prog.m_Units[0]->m_Imports.emplace("up", 1);
        Require(!CollectConsumedSurfaces(prog).has_value(),
                "single-unit surface collection accepted an invalid import index");

        // Each candidate names a different dependency. A local hit must not materialize the
        // deferred std candidate's upstream state. A later miss must still refresh that state.
        prog.m_Units[0]->m_Imports.clear();
        prog.m_Units[0]->m_ShippedStd = true;
        for (const std::string k_Name : {"predicted", "fallback", "shared"})
        {
            auto dep = std::make_unique<Unit>();
            dep->m_Storage = std::make_unique<Source>();
            dep->m_Source = dep->m_Storage.get();
            dep->m_Source->m_Path = k_Name + ".agni";
            dep->m_Module.m_Name = k_Name;
            prog.m_Units.push_back(std::move(dep));
        }
        const auto k_Candidate = [&](size_t dep, bool replace)
        {
            UnitSummary summary = rec;
            const auto k_DepSplit = UnitSplitSurfaceHash(prog, dep);
            Require(k_DepSplit.has_value(), "unit_split_surface_hash failed");
            summary.m_SurfaceDeps = {{UnitSurfaceKey(prog, dep), k_MDecl, replace, *k_DepSplit}};
            return summary;
        };
        BodySummaries bs;
        bs.m_Secret = secret;
        bs.m_Context = bs.m_StdContext = k_Ctx;
        bs.m_Loaded.m_Units = {k_Candidate(1, true), k_Candidate(2, false)};
        bs.m_Loaded.m_Units[0].m_Source = TestKey(71);  // prediction only
        bs.m_Loaded.m_Units[1].m_Predict = TestKey(72); // source fallback only
        bs.m_StdLoaded.m_Units = {k_Candidate(3, false)};
        bs.Index();
        const Digest k_Shared = UnitSurfaceKey(prog, 3);
        const std::string k_Key = DigestToBytes(k_Shared);
        bs.Begin(prog);
        Require(bs.EnterUnit(prog, 0, ParseLazyBody).has_value(), "EnterUnit succeeded");
        Require(bs.m_Used[0] == &bs.m_Loaded.m_Units[1] && bs.m_SplitSurfaceCutoffs == 1,
                "source fallback refreshes its own dependency");
        Require(!bs.m_CurrentSurfaceStates.contains(k_Key), "unrelated split surface computed during local lookup");

        bs.m_Loaded.m_Units[1].m_SurfaceDeps[0].m_ReplaceBit = true;
        bs.Begin(prog);
        Require(bs.EnterUnit(prog, 0, ParseLazyBody).has_value(), "EnterUnit succeeded");
        Require(bs.m_Used[0] == bs.m_StdLoaded.m_Units.data() && bs.m_CurrentSurfaceStates.contains(k_Key),
                "std fallback refreshes its own dependency");

        prog.m_Units.pop_back();
        prog.m_ConsumedSurfaces.clear();
        bs.Begin(prog);
        Require(bs.m_CurrentSurfaceStates.empty() && bs.m_UnitBySkey.empty(),
                "begin retained the previous graph's surface state");
        Require(bs.EnterUnit(prog, 0, ParseLazyBody).has_value(), "EnterUnit succeeded");
        Require(!bs.Skips(0), "removed dependency satisfied a stale std summary");
    }

    // 4. SurfaceDepManifest build_cache store persistence, MAC, and bounds.
    SurfaceDepManifest sdm;
    sdm.m_SlotKey = TestKey(80);
    sdm.m_Deps = u.m_SurfaceDeps;
    Require(WriteSurfaceDeps(secret, directory, sdm), "write_surface_deps");
    const Fs::path k_SdepFile = directory / (ToHex(sdm.m_SlotKey) + ".sdep");
    const auto k_SdmRead = ReadSurfaceDeps(secret, k_SdepFile, SurfaceDepSizeBound(16));
    Require(k_SdmRead && *k_SdmRead == sdm, "SurfaceDepManifest round-trip");
    const auto k_SdmBytesOpt = FormatSurfaceDeps(secret, sdm);
    if (!k_SdmBytesOpt.has_value())
    {
        Fail("format_surface_deps");
    }
    const auto& sdmBytes = *k_SdmBytesOpt;
    Require(!ParseSurfaceDeps(TestKey(77), sdmBytes, sdmBytes.size()), "SurfaceDepManifest wrong secret rejected");
    Require(!ParseSurfaceDeps(secret, sdmBytes + "x", sdmBytes.size() + 1), "SurfaceDepManifest trailing rejected");
    Require(!ParseSurfaceDeps(secret, sdmBytes.substr(0, sdmBytes.size() - 1), sdmBytes.size()),
            "SurfaceDepManifest truncation rejected");
    Require(!ParseSurfaceDeps(secret, sdmBytes, sdmBytes.size() - 1), "SurfaceDepManifest oversize bound rejected");
    {
        auto damaged = sdmBytes;
        damaged[damaged.size() / 2] =
            static_cast<char>(static_cast<unsigned char>(damaged[damaged.size() / 2]) ^ 0x01U);
        Require(!ParseSurfaceDeps(secret, damaged, sdmBytes.size()), "SurfaceDepManifest byte tamper rejected");
    }

    Fs::remove_all(directory);
    std::printf("ok split_surface format: 4 facets + replace_bit + %zu bad sdep grammar cases\n", k_BadSdep.size());
}

auto TestManifest(const Fs::path& directory) -> int
{
    const auto k_Secret = TestKey(11);
    SummaryFormat(k_Secret);
    SummaryFxFormat(k_Secret, directory / "summary-fx");
    SummarySizeFormat(k_Secret, directory / "summary-size");
    SummaryReachFormat(k_Secret, directory / "summary-reach");
    SplitSurfaceFormat(k_Secret, directory / "split-surface");
    ManifestFormat(k_Secret);
    CopiesFormat(k_Secret, directory / "copies");
    ManifestRetentionOrder();
    InputManifestFormat(k_Secret, directory / "input");
    ObjectStore(directory, k_Secret);
    return 0;
}

auto Deep(const Fs::path& entryPath) -> int
{
    Source source;
    source.m_Path = entryPath.string();
    auto text = TryReadWholeFile(entryPath);
    Require(text.has_value(), "deep: cannot read " + entryPath.string());
    source.m_Text = std::move(*text);
    const auto k_ReportBail = [&]() -> int
    {
        ClearThreadBail();
        for (const auto& diagnostic : source.m_Diagnostics)
        {
            std::cout << diagnostic.m_Code << ": " << diagnostic.m_Message << '\n';
        }
        return 1;
    };
    ClearThreadBail();
    if (!source.TryValidate())
    {
        return k_ReportBail();
    }
    const auto k_Tokens = Lex(source);
    if (HasThreadBail())
    {
        return k_ReportBail();
    }
    auto module = Parse(source, k_Tokens);
    if (HasThreadBail())
    {
        return k_ReportBail();
    }
    auto program = LoadProgram(source, std::move(module), entryPath.parent_path());
    if (HasThreadBail())
    {
        return k_ReportBail();
    }
    Check(program, true);
    if (HasThreadBail())
    {
        return k_ReportBail();
    }
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        const auto& unit = *program.m_Units[i];
        const auto k_DeepRes = DeepInterfaceHash(program, i);
        Require(k_DeepRes.has_value(), "deep_interface_hash failed");
        std::cout << unit.m_Module.m_Name << ' ' << k_DeepRes->get() << ' ';
        std::set<std::string> names;
        for (const auto& [k_Name, k_Index] : unit.m_Imports)
        {
            (void)k_Name;
            names.insert(program.m_Units[k_Index]->m_Module.m_Name);
        }
        bool first = true;
        for (const auto& name : names)
        {
            std::cout << (first ? "" : ",") << name;
            first = false;
        }
        std::cout << '\n';
    }
    // Memoized: the same reference, unchanged.
    const auto k_FirstDeep = DeepInterfaceHash(program, 0);
    const auto k_SecondDeep = DeepInterfaceHash(program, 0);
    Require(k_FirstDeep.has_value() && k_SecondDeep.has_value() && &k_FirstDeep->get() == &k_SecondDeep->get(),
            "deep hash must be memoized");
    IndexIndependent(program);
    CycleRefused(program);
    Require(source.m_Diagnostics.empty(), "deep: diagnostics reported");
    return 0;
}
// DefaultWorkers / DefaultCodegenWorkers follow process CPU affinity (taskset / start /affinity)
// and leave headroom on high-core hosts: pinned to one CPU, the default is one worker.
auto Workers(const Fs::path& /*unused*/) -> int
{
    Require(Agni::AvailableCpus() >= 1, "workers: available_cpus() is 0");
    Require(Agni::PhysicalCpus() >= 1, "workers: physical_cpus() is 0");
    const size_t k_Def = Agni::DefaultWorkers(1U << 20U);
    Require(k_Def >= 1 && k_Def <= Agni::AvailableCpus(),
            "workers: default_workers(huge) out of [1, available_cpus()]");
    const size_t k_Cg0 = Agni::DefaultCodegenWorkers(1U << 20U, 0);
    const size_t k_Cg2 = Agni::DefaultCodegenWorkers(1U << 20U, 2);
    Require(k_Cg0 >= 1 && k_Cg0 <= Agni::AvailableCpus(), "workers: default_codegen_workers(O0) out of range");
    Require(k_Cg2 >= 1 && k_Cg2 <= Agni::AvailableCpus(), "workers: default_codegen_workers(O2) out of range");
    Require(Agni::DefaultCodegenWorkers(64, 0, 5) == 5, "workers: explicit_jobs override ignored");
    Require(Agni::DefaultWorkers(0) == 1, "workers: default_workers(0) != 1");
#ifdef _WIN32
    Require(SetProcessAffinityMask(GetCurrentProcess(), 1) != 0, "workers: SetProcessAffinityMask");
#elif defined(__linux__)
    cpu_set_t one;
    CPU_ZERO(&one);
    cpu_set_t current;
    Require(sched_getaffinity(0, sizeof(current), &current) == 0, "workers: sched_getaffinity");
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
    {
        if (CPU_ISSET(cpu, &current))
        {
            CPU_SET(cpu, &one);
            break;
        }
    }
    Require(sched_setaffinity(0, sizeof(one), &one) == 0, "workers: sched_setaffinity");
#else
    std::printf("ok workers (no affinity API checked)\n");
    return 0;
#endif
    Require(Agni::AvailableCpus() == 1, "workers: pinned to one CPU, available_cpus() != 1");
    Require(Agni::DefaultWorkers(64) == 1, "workers: pinned to one CPU, default_workers(64) != 1");
    Require(Agni::DefaultCodegenWorkers(64, 0) == 1, "workers: pinned to one CPU, default_codegen_workers(64, 0) != 1");
    std::printf("ok workers\n");
    return 0;
}

auto Pool(const Fs::path& /*unused*/) -> int
{
    // 1. Multiple persistent waves reuse workers cleanly, preserving results and budgets.
    for (int wave = 0; wave < 4; ++wave)
    {
        constexpr size_t k_Count = 16;
        std::vector<size_t> values(k_Count, 0);
        std::vector<size_t> budgets(k_Count, 0);
        Agni::RunPool(4, k_Count,
                      [&](size_t i)
                      {
                          values[i] = (i + 1) * 3;
                          budgets[i] = Agni::CurrentStackBudget();
                          return true;
                      });
        for (size_t i = 0; i < k_Count; ++i)
        {
            Require(values[i] == (i + 1) * 3, "pool: wrong standard wave result");
            Require(budgets[i] <= Agni::k_MainThreadStackSize,
                    "pool: standard worker exceeded main_thread_stack_size budget");
        }
    }
    // 2. Frontend deep-stack pool preserves frontend_stack_size budget.
    {
        constexpr size_t k_Count = 6;
        std::vector<size_t> budgets(k_Count, 0);
        (void)Agni::RunFrontendPool(4, k_Count,
                                    [&](size_t i)
                                    {
                                        budgets[i] = Agni::CurrentStackBudget();
                                        return true;
                                    });
        for (size_t i = 0; i < k_Count; ++i)
        {
            Require(budgets[i] == Agni::k_FrontendStackSize,
                    "pool: frontend worker did not have frontend_stack_size budget");
        }
    }
    // 3. Re-entrant RunPool and RunFrontendPool inside a pool worker must never deadlock.
    {
        std::atomic<int> nestedSum{0};
        Agni::RunPool(4, 4,
                      [&](size_t i)
                      {
                          Agni::RunPool(4, 3,
                                        [&](size_t j)
                                        {
                                            nestedSum.fetch_add(static_cast<int>(i * 10 + j + 1),
                                                                std::memory_order_relaxed);
                                            return true;
                                        });
                          return true;
                      });
        // Sum over i=0..3, j=0..2 of (10i + j + 1) = 4*(1+2+3) + 3*(0+10+20+30) = 24 + 180 = 204
        Require(nestedSum.load() == 204, "pool: nested run_pool sum mismatch");
    }
    // 4. Non-throwing early failure stop.
    {
        std::vector<int> ran(8, 0);
        std::vector<int> failed(8, 0);
        Agni::RunPool(4, 8,
                      [&](size_t i)
                      {
                          ran[i] = 1;
                          if (i == 2 || i == 5)
                          {
                              failed[i] = 1;
                              return false;
                          }
                          return true;
                      });
        Require(failed[2] == 1, "pool: missing failure at index 2");
        Require(ran[0] == 1 && ran[1] == 1 && ran[2] == 1, "pool: indexes below lowest failure did not run");
    }
    std::printf("ok pool\n");
    return 0;
}

auto JobserverLeak(const Fs::path& path) -> int
{
    // Intentionally leak held JobserverSlot locks by terminating without running destructors:
    // the OS kernel must immediately reclaim every LockFileEx / flock lock.
    static Agni::Jobserver server(path, 3);
    Require(server.Enabled(), "jobserver-leak: server not enabled");
    static const Agni::JobserverSlot k_Slots(server, 3);
    Require(k_Slots.Count() == 3, "jobserver-leak: failed to acquire all 3 slots");
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), 0);
#endif
    _exit(0);
}

auto TestJobserver(const Fs::path& path) -> int
{
    // 1. All 3 slots must be available immediately even after jobserver-leak terminated abruptly.
    Agni::Jobserver server(path, 3);
    Require(server.Enabled(), "jobserver: server not enabled");
    {
        const Agni::JobserverSlot k_S1(server, 2);
        Require(k_S1.Count() == 2, "jobserver: expected 2 slots for s1");
        const Agni::JobserverSlot k_S2(server, 4);
        Require(k_S2.Count() == 1, "jobserver: expected only 1 remaining slot for s2");
        const Agni::JobserverSlot k_S3(server, 2);
        Require(k_S3.Count() == 0, "jobserver: expected 0 remaining slots for s3");
    }
    // 2. Concurrent intra-process threads must never oversubscribe total held slots > 3.
    {
        std::atomic<size_t> live{0};
        std::atomic<size_t> peak{0};
        std::atomic<size_t> totalAcquired{0};
        std::vector<std::thread> threads;
        threads.reserve(8);
        for (int t = 0; t < 8; ++t)
        {
            threads.emplace_back(
                [&]
                {
                    for (int round = 0; round < 32; ++round)
                    {
                        const Agni::JobserverSlot k_Slot(server, 2);
                        const size_t k_N = k_Slot.Count();
                        totalAcquired.fetch_add(k_N, std::memory_order_relaxed);
                        const size_t k_Cur = live.fetch_add(k_N, std::memory_order_acq_rel) + k_N;
                        size_t seen = peak.load(std::memory_order_relaxed);
                        while (k_Cur > seen && !peak.compare_exchange_weak(seen, k_Cur))
                        {
                        }
                        std::this_thread::yield();
                        live.fetch_sub(k_N, std::memory_order_acq_rel);
                    }
                });
        }
        for (auto& th : threads)
        {
            th.join();
        }
        Require(peak.load() <= 3, "jobserver: intra-process oversubscription detected");
        Require(totalAcquired.load() > 0, "jobserver: threads failed to acquire any slots");
    }
    // 3. After all threads release, full capacity (3) is restored.
    {
        const Agni::JobserverSlot k_All(server, 3);
        Require(k_All.Count() == 3, "jobserver: full capacity not restored after release");
    }
    // 4. Dynamic TryAcquireOne / release_one matches remaining capacity.
    {
        const Agni::JobserverSlot k_Held(server, 2);
        Require(k_Held.Count() == 2, "jobserver: expected 2 slots held");
        auto s1 = server.TryAcquireOne();
        if (!s1.has_value())
        {
            Fail("jobserver: expected 1 remaining slot via try_acquire_one");
        }
        const auto k_S2 = server.TryAcquireOne();
        Require(!k_S2.has_value(), "jobserver: expected no remaining slot via try_acquire_one");
        server.ReleaseOne(*s1);
        auto s3 = server.TryAcquireOne();
        if (!s3.has_value())
        {
            Fail("jobserver: expected released slot to be re-acquirable");
        }
        server.ReleaseOne(*s3);
    }
    std::printf("ok jobserver\n");
    return 0;
}

auto JobserverHold(const Fs::path& path) -> int
{
    Agni::Jobserver server(path, 3);
    Require(server.Enabled(), "jobserver-hold: server not enabled");
    const Agni::JobserverSlot k_Slots(server, 3);
    Require(k_Slots.Count() == 3, "jobserver-hold: failed to acquire all 3 slots");
    std::printf("held\n");
    std::fflush(stdout);
    // Hold all 3 slots until the test driver closes stdin (deterministic handshake).
    (void)std::getchar();
    return 0;
}

auto JobserverDynamic(const Fs::path& sigDir) -> int
{
    // Runs under AGNI_INTERNAL_JOBSERVER_DIR=<dyn_dir> and CRUX_MAX_GLOBAL_JOBS=3 while a sibling
    // process (`jobserver-hold`) holds all 3 slots. Task 0 sleeps 80 ms while slots are held,
    // snapshots `tids_before_release` *before* creating `sig_dir/snapped`, and then waits for
    // `sig_dir/release` (written only after `jobserver-hold` exits). While slots are held, only
    // 1 thread may run; after release, waiting workers must scale up mid-batch.
    Fs::create_directories(sigDir);
    std::mutex tidsMutex;
    std::set<std::thread::id> tids;
    std::atomic<int> first{0};
    size_t tidsBeforeRelease = 0;
    Agni::RunPool(4, 12,
                  [&](size_t)
                  {
                      {
                          const std::lock_guard k_Lock(tidsMutex);
                          tids.insert(std::this_thread::get_id());
                      }
                      if (first.exchange(1, std::memory_order_acq_rel) == 0)
                      {
                          std::this_thread::sleep_for(std::chrono::milliseconds(80));
                          {
                              const std::lock_guard k_Lock(tidsMutex);
                              tidsBeforeRelease = tids.size();
                          }
                          {
                              std::ofstream out(sigDir / "snapped", std::ios::binary);
                              out << "1\n";
                          }
                          const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
                          while (!Fs::exists(sigDir / "release"))
                          {
                              if (std::chrono::steady_clock::now() >= k_Deadline)
                              {
                                  Require(false, "jobserver-dynamic: timed out waiting for release signal");
                              }
                              std::this_thread::sleep_for(std::chrono::milliseconds(5));
                          }
                      }
                      else
                      {
                          std::this_thread::sleep_for(std::chrono::milliseconds(30));
                      }
                      return true;
                  });
    Require(tidsBeforeRelease == 1, "jobserver-dynamic: extra workers ran while all jobserver slots were held");
    Require(tids.size() >= 2, "jobserver-dynamic: batch stayed serialized instead of scaling up when slots freed");
    std::printf("ok jobserver-dynamic (%zu threads)\n", tids.size());
    return 0;
}

void SetEnvVar(const char* name, const char* value)
{
#ifdef _WIN32
    Require(_putenv_s(name, value ? value : "") == 0, std::string("putenv ") + name);
#else
    if (!value || *value == '\0')
    {
        Require(::unsetenv(name) == 0, std::string("unsetenv ") + name);
    }
    else
    {
        Require(::setenv(name, value, 1) == 0, std::string("setenv ") + name);
    }
#endif
}

void BackdateMtimeAndCtime(const Fs::path& path, int secondsAgo)
{
    const auto k_OldTime = Fs::file_time_type::clock::now() - std::chrono::seconds(secondsAgo);
    Fs::last_write_time(path, k_OldTime);
#ifdef _WIN32
    const HANDLE k_H =
        CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    Require(k_H != INVALID_HANDLE_VALUE, "backdate: CreateFileW failed");
    FILE_BASIC_INFO info{};
    const BOOL k_Got = GetFileInformationByHandleEx(k_H, FileBasicInfo, &info, sizeof(info));
    if (k_Got)
    {
        const LONGLONG k_Delta = static_cast<LONGLONG>(secondsAgo) * 10'000'000LL;
        info.LastWriteTime.QuadPart -= k_Delta;
        info.ChangeTime.QuadPart -= k_Delta;
        Require(SetFileInformationByHandle(k_H, FileBasicInfo, &info, sizeof(info)) != 0,
                "backdate: SetFileInformationByHandle failed");
    }
    CloseHandle(k_H);
    Require(k_Got != 0, "backdate: GetFileInformationByHandleEx failed");
#else
    // POSIX ctime cannot be backdated. StatIndex compares wall timestamps, so a
    // monotonic sleep alone can end inside the guard after a VM clock correction.
    const auto k_CleanAfter = std::chrono::system_clock::now() + std::chrono::milliseconds(2150);
    const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::system_clock::now() < k_CleanAfter)
    {
        Require(std::chrono::steady_clock::now() < k_Deadline, "backdate: wall clock did not advance");
        std::this_thread::sleep_for(std::min(k_CleanAfter - std::chrono::system_clock::now(),
                                             std::chrono::system_clock::duration(std::chrono::milliseconds(2150))));
    }
#endif
}

auto StatIndexTests(const Fs::path& scratch) -> int
{
    Fs::remove_all(scratch);
    Fs::create_directories(scratch);
    const Digest k_Secret = HashBytes("stat-index-unit-test-secret");
    // 1. Format / parse round-trip and untrusted-input mitigations.
    const StatIndexEntry k_Sample{"/tmp/sample.agni",
                                  FileStatMeta{42, 1001, 0, 123, 1700000000000000000LL, 1700000000000000123LL},
                                  HashBytes("abc"), ProductDigest(k_Secret, "abc")};
    const auto k_FormattedOpt = FormatStatIndex(k_Secret, {k_Sample});
    if (!k_FormattedOpt.has_value())
    {
        Fail("stat-index: format failed");
    }
    const auto& formatted = *k_FormattedOpt;
    const auto k_Parsed = ParseStatIndex(k_Secret, formatted);
    Require(k_Parsed.has_value() && k_Parsed->size() == 1 && (*k_Parsed)[0] == k_Sample,
            "stat-index: round-trip mismatch");
    // Tampered MAC.
    {
        std::string bad = formatted;
        const auto k_Pos = bad.find("mac ");
        Require(k_Pos != std::string::npos, "stat-index: missing mac line");
        bad[k_Pos + 4] = bad[k_Pos + 4] == '0' ? '1' : '0';
        Require(!ParseStatIndex(k_Secret, bad).has_value(), "stat-index: tampered MAC accepted");
    }
    // Wrong secret.
    Require(!ParseStatIndex(HashBytes("wrong-secret"), formatted).has_value(), "stat-index: wrong secret accepted");
    // Truncated payload.
    Require(!ParseStatIndex(k_Secret, std::string_view(formatted).substr(0, formatted.size() / 2)).has_value(),
            "stat-index: truncated payload accepted");
    // Oversized file limit.
    Require(!ParseStatIndex(k_Secret, formatted, formatted.size() - 1).has_value(),
            "stat-index: oversized file accepted");
    // Forged huge count (valid MAC, count exceeds remaining bytes -> rejected before reserve).
    {
        const std::string k_Body = "count 999999999\n";
        Hasher mac(k_Secret);
        mac.Update("agni-stat-index-mac-2\n").Update(k_Body);
        const std::string k_Forged = "agni-stat-index-2\nmac " + mac.GetHexDigest() + '\n' + k_Body;
        Require(!ParseStatIndex(k_Secret, k_Forged).has_value(), "stat-index: forged huge count accepted");
    }
    // 2. Live StatIndex: racily-clean guard, persisted hit, same-size modification invalidation,
    //    and bypass mode.
    const Fs::path k_Target = scratch / "input.agni";
    const Fs::path k_IndexFile = scratch / "stat-index.v1";
    WriteBytes(k_Target, "hello");
    {
        StatIndex idx(k_Secret, k_IndexFile, false);
        bool hit = true;
        const auto k_D1 = idx.ProductDigestOf(k_Target, 1024, &hit);
        if (!k_D1.has_value())
        {
            Fail("stat-index: fresh file failed");
        }
        Require(!hit && DigestEqual(k_D1->m_Digest, ProductDigest(k_Secret, "hello")),
                "stat-index: fresh file must miss and hash accurately");
        // Racily-clean file (< 2s old) must NOT be persisted or trusted on immediate re-check.
        WriteBytes(k_Target, "world"); // exact same size, within racily-clean window!
        const auto k_D2 = idx.ProductDigestOf(k_Target, 1024, &hit);
        if (!k_D2.has_value())
        {
            Fail("stat-index: racily-clean same-size edit failed");
        }
        Require(!hit && DigestEqual(k_D2->m_Digest, ProductDigest(k_Secret, "world")),
                "stat-index: racily-clean same-size edit must invalidate");
        Require(MatchesCachedProduct(k_Secret, &idx, k_Target, 5, *k_D2) &&
                    !MatchesCachedProduct(k_Secret, &idx, k_Target, 5, *k_D1) &&
                    !MatchesCachedProduct(k_Secret, &idx, k_Target, 4, *k_D2),
                "stat-index: link product verification must check bounds and digest");
    }
    // Backdating ONLY mtime leaves ctime fresh -> racily-clean guard (`max(mtime, ctime)`) MUST
    // still refuse to persist/hit on immediate re-check.
    const auto k_OldTime = Fs::file_time_type::clock::now() - std::chrono::seconds(30);
    Fs::last_write_time(k_Target, k_OldTime);
    {
        StatIndex idx(k_Secret, k_IndexFile, false);
        bool hit = true;
        const auto k_DFreshCtime = idx.ProductDigestOf(k_Target, 1024, &hit);
        Require(k_DFreshCtime.has_value() && !hit, "stat-index: fresh ctime with backdated mtime must miss");
        idx.Save();
    }
    {
        StatIndex idx(k_Secret, k_IndexFile, false);
        bool hit = true;
        const auto k_DStillRacy = idx.ProductDigestOf(k_Target, 1024, &hit);
        Require(k_DStillRacy.has_value() && !hit,
                "stat-index: entry with fresh ctime must not be trusted across reload");
    }
    // Backdate BOTH mtime and ctime by 30 seconds so the file is cleanly outside the 2s window.
    BackdateMtimeAndCtime(k_Target, 30);
    {
        StatIndex idx(k_Secret, k_IndexFile, false);
        bool hit = true;
        const auto k_D1 = idx.ProductDigestOf(k_Target, 1024, &hit);
        Require(k_D1.has_value() && !hit && DigestEqual(k_D1->m_Digest, ProductDigest(k_Secret, "world")),
                "stat-index: first lookup of clean file should miss and record");
        idx.Save();
    }
    Require(Fs::is_regular_file(k_IndexFile), "stat-index: stat-index.v1 not persisted");
    // Reload from disk: clean unchanged file MUST hit!
    {
        StatIndex idx(k_Secret, k_IndexFile, false);
        bool hit = false;
        const auto k_D1 = idx.ProductDigestOf(k_Target, 1024, &hit);
        Require(k_D1.has_value() && hit && DigestEqual(k_D1->m_Digest, ProductDigest(k_Secret, "world")),
                "stat-index: persisted clean file must hit");
        bool rawHit = false;
        const auto k_R1 = idx.RawFingerprintOf(k_Target, 1024, &rawHit);
        Require(k_R1.has_value() && rawHit && *k_R1 == HashHex("world"), "stat-index: raw_fingerprint_of must hit");
        // Modify in-place with same size -> mtime/ctime update to now -> must miss & re-hash!
        WriteBytes(k_Target, "WORLD");
        const auto k_D2 = idx.ProductDigestOf(k_Target, 1024, &hit);
        Require(k_D2.has_value() && !hit && DigestEqual(k_D2->m_Digest, ProductDigest(k_Secret, "WORLD")),
                "stat-index: edited file must invalidate cached stat entry");
    }
    // Bypass mode must never trust persisted entries.
    BackdateMtimeAndCtime(k_Target, 30);
    {
        StatIndex idx(k_Secret, k_IndexFile, false);
        (void)idx.ProductDigestOf(k_Target, 1024);
        idx.Save();
    }
    {
        StatIndex bypassedIdx(k_Secret, k_IndexFile, true);
        bool hit = true;
        const auto k_D = bypassedIdx.ProductDigestOf(k_Target, 1024, &hit);
        Require(k_D.has_value() && !hit && DigestEqual(k_D->m_Digest, ProductDigest(k_Secret, "WORLD")),
                "stat-index: bypassed index must never hit");
    }
    std::printf("ok stat-index\n");
    return 0;
}

auto StdlibCacheTests(const Fs::path& scratch) -> int
{
    Fs::remove_all(scratch);
    Fs::create_directories(scratch);
    const Digest k_Secret = HashBytes("stdlib-cache-unit-test-secret");
    // 1. Metadata & callees parser mitigations.
    const StdObjectMeta k_Meta{4096, HashBytes("object-bytes")};
    const std::string k_MetaText = FormatStdObjectMeta(k_Secret, k_Meta);
    const auto k_ParsedMeta = ParseStdObjectMeta(k_Secret, k_MetaText);
    Require(k_ParsedMeta.has_value() && k_ParsedMeta->m_Size == k_Meta.m_Size &&
                DigestEqual(k_ParsedMeta->m_Blake3, k_Meta.m_Blake3),
            "stdlib-cache: meta round-trip failed");
    {
        std::string bad = k_MetaText;
        const auto k_Pos = bad.find("mac ");
        bad[k_Pos + 4] = bad[k_Pos + 4] == 'a' ? 'b' : 'a';
        Require(!ParseStdObjectMeta(k_Secret, bad).has_value(), "stdlib-cache: tampered meta MAC accepted");
    }
    Require(!ParseStdObjectMeta(k_Secret, std::string_view(k_MetaText).substr(0, 20)).has_value(),
            "stdlib-cache: truncated meta accepted");
    {
        const std::string k_Over = k_MetaText + std::string(k_StdCacheMaxMetaBytes + 10, ' ');
        Require(!ParseStdObjectMeta(k_Secret, k_Over).has_value(), "stdlib-cache: oversized meta accepted");
    }
    // Callees format / parse + forged count mitigation.
    const std::vector<std::string> k_Callees{"a::f", "b::g", "c::h"};
    const std::string k_CalText = FormatStdCallees(k_Secret, k_Callees);
    const auto k_ParsedCal = ParseStdCallees(k_Secret, k_CalText);
    Require(k_ParsedCal.has_value() && *k_ParsedCal == k_Callees, "stdlib-cache: callees round-trip failed");
    {
        const std::string k_Body = "count 999999999\n";
        Hasher mac(k_Secret);
        mac.Update("agni-std-callees-mac-1\n").Update(k_Body);
        const std::string k_Forged = "agni-std-callees-1\nmac " + mac.GetHexDigest() + '\n' + k_Body;
        Require(!ParseStdCallees(k_Secret, k_Forged).has_value(), "stdlib-cache: forged huge callees count accepted");
    }
    // 2. Live StdlibCache publish, materialize, and corruption fallback.
    const Fs::path k_CacheRoot = scratch / "std-cache";
    const StdlibCache k_Cache(k_CacheRoot, k_Secret);
    Require(k_Cache.Enabled(), "stdlib-cache: expected enabled");
    const Digest k_CguKey = HashBytes("std-json-cgu-key");
    const Fs::path k_SrcObj = scratch / "local.o";
    const std::string k_Payload = "fake-coff-object-bytes-for-std-json-1234567890";
    WriteBytes(k_SrcObj, k_Payload);
    k_Cache.PublishObject(k_CguKey, k_SrcObj, k_Payload.size());
    const Fs::path k_DestObj = scratch / "new-project" / "objects" / "out.o";
    const auto k_Mat = k_Cache.MaterializeObject(k_CguKey, k_DestObj);
    Require(k_Mat.has_value() && k_Mat->m_Size == k_Payload.size() &&
                DigestEqual(k_Mat->m_Digest, ProductDigest(k_Secret, k_Payload)) && FileBytes(k_DestObj) == k_Payload,
            "stdlib-cache: materialize failed on valid object");
    // Materialized file must be an independent copy, never hardlinked to the global cache.
    const Fs::path k_CachedObj = k_Cache.ObjectPath(k_CguKey);
    {
        WriteBytes(k_DestObj, "mutated-local-copy-must-not-affect-global-cache");
        Require(FileBytes(k_CachedObj) == k_Payload,
                "stdlib-cache: mutating materialized local copy altered global cached object");
    }
    // Tamper 1 byte in cached .obj (same size!) -> must reject, AND re-publishing must self-heal.
    {
        std::string tampered = k_Payload;
        tampered[0] = static_cast<char>(static_cast<unsigned char>(tampered[0]) ^ 0x01U);
        WriteBytes(k_CachedObj, tampered);
        Require(!k_Cache.MaterializeObject(k_CguKey, scratch / "dest_bad1.o").has_value(),
                "stdlib-cache: tampered .obj accepted");
        k_Cache.PublishObject(k_CguKey, k_SrcObj, k_Payload.size());
        const auto k_Healed = k_Cache.MaterializeObject(k_CguKey, scratch / "dest_healed.o");
        Require(k_Healed.has_value() && FileBytes(scratch / "dest_healed.o") == k_Payload,
                "stdlib-cache: publish_object failed to self-heal same-size corrupted .obj");
    }
    // Truncate cached .obj -> must reject!
    {
        WriteBytes(k_CachedObj, k_Payload.substr(0, 10));
        Require(!k_Cache.MaterializeObject(k_CguKey, scratch / "dest_bad2.o").has_value(),
                "stdlib-cache: truncated .obj accepted");
    }
    // Restore valid .obj, then tamper .sha -> must reject!
    WriteBytes(k_CachedObj, k_Payload);
    const Fs::path k_CachedMeta = k_Cache.ObjectMetaPath(k_CguKey);
    {
        std::string badMeta = FileBytes(k_CachedMeta);
        badMeta[badMeta.size() - 2] = badMeta[badMeta.size() - 2] == '0' ? '1' : '0';
        WriteBytes(k_CachedMeta, badMeta);
        Require(!k_Cache.MaterializeObject(k_CguKey, scratch / "dest_bad3.o").has_value(),
                "stdlib-cache: tampered .sha accepted");
    }
    // 3. Env & flag disabling + AGNI_STD_CACHE_MAX_MIB parsing (0, invalid, valid, > 1 TiB).
    Require(!ResolveStdlibCacheDir(true, false).has_value(), "stdlib-cache: must disable under --no-incremental");
    Require(!ResolveStdlibCacheDir(false, true).has_value(), "stdlib-cache: must disable under --verify-incremental");
    {
        const auto k_SavedAgniRes = TryEnvironmentValue("AGNI_STD_CACHE_MAX_MIB");
        const auto k_SavedCruxRes = TryEnvironmentValue("CRUX_STD_CACHE_MAX_MIB");
        Require(k_SavedAgniRes.has_value(), "stdlib-cache: reading AGNI_STD_CACHE_MAX_MIB failed");
        Require(k_SavedCruxRes.has_value(), "stdlib-cache: reading CRUX_STD_CACHE_MAX_MIB failed");
        const auto& savedAgni = *k_SavedAgniRes;
        const auto& savedCrux = *k_SavedCruxRes;
        SetEnvVar("CRUX_STD_CACHE_MAX_MIB", nullptr);
        SetEnvVar("AGNI_STD_CACHE_MAX_MIB", nullptr);
        Require(ResolveStdlibCacheMaxBytes() == k_StdCacheDefaultMaxBytes,
                "stdlib-cache: unset MAX_MIB must return default");
        SetEnvVar("AGNI_STD_CACHE_MAX_MIB", "0");
        Require(ResolveStdlibCacheMaxBytes() == 0, "stdlib-cache: MAX_MIB=0 must disable cap (unlimited)");
        SetEnvVar("AGNI_STD_CACHE_MAX_MIB", "16");
        Require(ResolveStdlibCacheMaxBytes() == (uint64_t{16} << 20U), "stdlib-cache: MAX_MIB=16 must return 16 MiB");
        SetEnvVar("AGNI_STD_CACHE_MAX_MIB", "1048576"); // exactly 1 TiB (allowed upper bound)
        Require(ResolveStdlibCacheMaxBytes() == (uint64_t{1048576} << 20U),
                "stdlib-cache: MAX_MIB=1048576 (1 TiB) must succeed");
        for (const char* bad : {"abc", "-5", "1048577", "99999999999999999999", "016"})
        {
            SetEnvVar("AGNI_STD_CACHE_MAX_MIB", bad);
            Require(ResolveStdlibCacheMaxBytes() == k_StdCacheDefaultMaxBytes,
                    std::string("stdlib-cache: invalid/over-1TiB MAX_MIB '") + bad + "' must fall back to default");
        }
        SetEnvVar("AGNI_STD_CACHE_MAX_MIB", savedAgni ? savedAgni->c_str() : nullptr);
        SetEnvVar("CRUX_STD_CACHE_MAX_MIB", savedCrux ? savedCrux->c_str() : nullptr);
    }
    // 3b. Phase 4B stdlib bundle metadata MAC & key checks.
    {
        const FileDigest k_Fd{ProductDigest(k_Secret, "bundle-payload"), 4096};
        const std::string k_BundleKeyA = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        const std::string k_BundleKeyB = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
        const std::string k_Bmeta = FormatStdBundleMeta(k_Secret, k_BundleKeyA, k_Fd);
        const auto k_ParsedBmeta = ParseStdBundleMeta(k_Secret, k_BundleKeyA, k_Bmeta);
        Require(k_ParsedBmeta.has_value() && k_ParsedBmeta->m_Size == k_Fd.m_Size &&
                    DigestEqual(k_ParsedBmeta->m_Digest, k_Fd.m_Digest),
                "std-bundle: meta round-trip failed");
        Require(!ParseStdBundleMeta(k_Secret, k_BundleKeyB, k_Bmeta).has_value(),
                "std-bundle: valid meta copied from another bundle key must be rejected");
        Require(FormatStdBundleMeta(k_Secret, "bad\nkey", k_Fd).empty(),
                "std-bundle: invalid bundle key must be rejected when formatting");
        Require(!ParseStdBundleMeta(k_Secret, "", k_Bmeta).has_value(),
                "std-bundle: empty bundle key must be rejected");
        std::string badBmeta = k_Bmeta;
        const auto k_Pos = badBmeta.find("mac ");
        badBmeta[k_Pos + 4] = badBmeta[k_Pos + 4] == 'a' ? 'b' : 'a';
        Require(!ParseStdBundleMeta(k_Secret, k_BundleKeyA, badBmeta).has_value(),
                "std-bundle: tampered meta MAC accepted");
        Require(!ParseStdBundleMeta(k_Secret, k_BundleKeyA, std::string_view(k_Bmeta).substr(0, 20)).has_value(),
                "std-bundle: truncated meta accepted");
        const std::vector<StdBundleMember> k_M1{
            {HashBytes("k1"), HashBytes("d1"), scratch / "1.o"},
            {HashBytes("k2"), HashBytes("d2"), scratch / "2.o"},
        };
        const Digest k_Bk1 = StdBundleKey(k_Secret, "x86_64-pc-windows-msvc", "x86_64", k_M1);
        const Digest k_Bk2 = StdBundleKey(k_Secret, "x86_64-unknown-linux-gnu", "x86_64", k_M1);
        Require(!DigestEqual(k_Bk1, k_Bk2), "std-bundle: triple must differentiate bundle key");

        // Member product_digest mismatch on disk must be refused before bundling/caching.
        std::vector<StdBundleMember> badMembers;
        for (size_t i = 0; i < k_StdBundleMinObjects; ++i)
        {
            const Fs::path k_Obj = scratch / ("bundle_m" + std::to_string(i) + ".o");
            const std::string k_Data = "dummy-obj-payload-" + std::to_string(i);
            WriteBytes(k_Obj, k_Data);
            Digest pd = ProductDigest(k_Secret, k_Data);
            if (i == 1)
            {
                pd[0] ^= 0xFFu; // Tampered expected digest vs disk bytes.
            }
            badMembers.push_back(StdBundleMember{HashBytes("bk" + std::to_string(i)), pd, k_Obj});
        }
        const auto k_Rejected = PrepareStdBundle(k_Secret, "x86_64-unknown-linux-gnu", "x86_64", badMembers,
                                                 scratch / "bundle-cache-reject", scratch / "bundle-stage-reject.a",
                                                 nullptr, /*coffIndexed=*/false);
        Require(!k_Rejected.has_value(), "std-bundle: prepare_std_bundle must refuse member whose "
                                         "on-disk bytes do not match product_digest");
    }
    // 3c. Phase 8B: COFF code-vs-data symbol classification, sound Windows partitioning fixpoint,
    // and dev-deps MAC sidecar / Bloom fast-index mitigations.
    {
        auto pushLe16 = [](std::string& s, uint16_t v)
        {
            s.push_back(static_cast<char>(v & 0xFFU));
            s.push_back(static_cast<char>((static_cast<unsigned>(v) >> 8U) & 0xFFU));
        };
        auto pushLe32 = [](std::string& s, uint32_t v)
        {
            s.push_back(static_cast<char>(v & 0xFFU));
            s.push_back(static_cast<char>((static_cast<unsigned>(v) >> 8U) & 0xFFU));
            s.push_back(static_cast<char>((v >> 16U) & 0xFFU));
            s.push_back(static_cast<char>((v >> 24U) & 0xFFU));
        };
        struct SynthSec
        {
            std::string m_Name;
            uint32_t m_Chars;
        };
        struct SynthSym
        {
            std::string m_Name;
            uint32_t m_Value;
            int16_t m_SecNum;
            uint8_t m_Sclass;
        };
        const auto k_MakeCoff = [&](const std::vector<SynthSec>& secs, const std::vector<SynthSym>& syms) -> std::string
        {
            std::string strtab(4, '\0');
            const auto k_AddStr = [&](const std::string& n) -> uint32_t
            {
                const auto k_Off = static_cast<uint32_t>(strtab.size());
                strtab += n;
                strtab.push_back('\0');
                return k_Off;
            };
            const uint32_t k_SymOff = 20U + static_cast<uint32_t>(secs.size()) * 40U;
            std::string obj;
            pushLe16(obj, 0x8664U); // AMD64
            pushLe16(obj, static_cast<uint16_t>(secs.size()));
            pushLe32(obj, 0);
            pushLe32(obj, k_SymOff);
            pushLe32(obj, static_cast<uint32_t>(syms.size()));
            pushLe16(obj, 0);
            pushLe16(obj, 0);
            for (const auto& sec : secs)
            {
                char nm[8]{};
                // NOLINTNEXTLINE(bugprone-not-null-terminated-result): COFF section name field
                std::memcpy(nm, sec.m_Name.data(), std::min<size_t>(8, sec.m_Name.size()));
                obj.append(nm, 8);
                for (int k = 0; k < 7; ++k)
                {
                    pushLe32(obj, 0);
                }
                pushLe32(obj, sec.m_Chars);
            }
            for (const auto& sym : syms)
            {
                if (sym.m_Name.size() <= 8)
                {
                    char nm[8]{};
                    // NOLINTNEXTLINE(bugprone-not-null-terminated-result): COFF symbol name field
                    std::memcpy(nm, sym.m_Name.data(), sym.m_Name.size());
                    obj.append(nm, 8);
                }
                else
                {
                    pushLe32(obj, 0);
                    pushLe32(obj, k_AddStr(sym.m_Name));
                }
                pushLe32(obj, sym.m_Value);
                pushLe16(obj, static_cast<uint16_t>(sym.m_SecNum));
                pushLe16(obj, 0);
                obj.push_back(static_cast<char>(sym.m_Sclass));
                obj.push_back('\0');
            }
            const auto k_StrSz = static_cast<uint32_t>(strtab.size());
            strtab[0] = static_cast<char>(k_StrSz & 0xFFU);
            strtab[1] = static_cast<char>((k_StrSz >> 8U) & 0xFFU);
            strtab[2] = static_cast<char>((k_StrSz >> 16U) & 0xFFU);
            strtab[3] = static_cast<char>((k_StrSz >> 24U) & 0xFFU);
            obj += strtab;
            return obj;
        };
        const auto k_MakeAr = [&](const std::vector<std::pair<std::string, std::string>>& members)
        {
            std::string ar = "!<arch>\n";
            for (const auto& [k_Name, k_Body] : members)
            {
                char hdr[60];
                std::memset(hdr, ' ', sizeof(hdr));
                // NOLINTNEXTLINE(bugprone-not-null-terminated-result): ar 16-byte name field
                std::memcpy(hdr, k_Name.data(), std::min<size_t>(16, k_Name.size()));
                hdr[16] = '0';
                hdr[28] = '0';
                hdr[34] = '0';
                // NOLINTNEXTLINE(bugprone-not-null-terminated-result): ar 8-byte mode field
                std::memcpy(hdr + 40, "100644", 6);
                const std::string k_Sz = std::to_string(k_Body.size());
                // NOLINTNEXTLINE(bugprone-not-null-terminated-result): ar 10-byte size field
                std::memcpy(hdr + 48, k_Sz.data(), std::min<size_t>(10, k_Sz.size()));
                hdr[58] = '`';
                hdr[59] = '\n';
                ar.append(hdr, sizeof(hdr));
                ar += k_Body;
                if ((k_Body.size() & 1U) != 0U)
                {
                    ar.push_back('\n');
                }
            }
            return ar;
        };

        // 1. Single COFF object code vs data + undef classification.
        const std::string k_Obj1 =
            k_MakeCoff({{".text", 0x60000020U}, {".data", 0xC0000040U}},
                       {{"my_long_function_name", 0, 1, 2}, {"my_long_global_data", 0, 2, 2}, {"ext_dep_fn", 0, 0, 2}});
        CoffSymbolSummary s1;
        Require(InspectCoffObject(k_Obj1, s1), "dev-deps: inspect_coff_object failed on valid COFF");
        Require(s1.m_DefinedCode == std::vector<std::string>{"my_long_function_name"},
                "dev-deps: code symbol misclassified");
        Require(s1.m_DefinedData == std::vector<std::string>{"my_long_global_data"},
                "dev-deps: data symbol misclassified");
        Require(s1.m_Undefined == std::vector<std::string>{"ext_dep_fn"}, "dev-deps: undefined symbol missing");
        Require(!s1.m_HasCrtSection && !s1.m_HasDrectve && !s1.m_HasWeakExternal, "dev-deps: unexpected special flags");

        // Special sections (.CRT$ / .drectve) and BigObj rejection.
        const std::string k_ObjCrt = k_MakeCoff({{".CRT$XCU", 0x40000040U}, {".drectve", 0x00100A00U}}, {});
        CoffSymbolSummary sCrt;
        Require(InspectCoffObject(k_ObjCrt, sCrt) && sCrt.m_HasCrtSection && sCrt.m_HasDrectve,
                "dev-deps: failed to flag .CRT$ and .drectve");
        std::string bigobj(56, '\0');
        bigobj[2] = '\xFF';
        bigobj[3] = '\xFF';
        CoffSymbolSummary sBig;
        Require(!InspectCoffObject(bigobj, sBig), "dev-deps: BigObj must be rejected");
        // Unknown COFF machine value must be rejected.
        std::string badMach = k_Obj1;
        badMach[0] = '\x34';
        badMach[1] = '\x12';
        CoffSymbolSummary sBadm;
        Require(!InspectCoffObject(badMach, sBadm), "dev-deps: unknown COFF machine must be rejected");
        // BSD `#1/` extended archive member name must be rejected.
        CoffSymbolSummary sBsd;
        Require(!InspectCoffArchive(k_MakeAr({{"#1/12", k_Obj1}}), sBsd),
                "dev-deps: BSD #1/ archive member must be rejected");

        // 2. Archive inspection merges members and strips intra-archive definitions from undefs.
        const std::string k_MA = k_MakeCoff({{".text", 0x60000020U}}, {{"fn_a", 0, 1, 2}, {"internal_tbl", 0, 0, 2}});
        const std::string k_MB = k_MakeCoff({{".text", 0x60000020U}, {".rdata", 0x40000040U}},
                                            {{"fn_b", 0, 1, 2}, {"internal_tbl", 0, 2, 2}, {"outside_fn", 0, 0, 2}});
        CoffSymbolSummary arSum;
        Require(InspectCoffArchive(k_MakeAr({{"a.o/", k_MA}, {"b.o/", k_MB}}), arSum),
                "dev-deps: inspect_coff_archive failed");
        Require(arSum.m_DefinedCode == (std::vector<std::string>{"fn_a", "fn_b"}),
                "dev-deps: archive defined_code mismatch");
        Require(arSum.m_DefinedData == (std::vector<std::string>{"internal_tbl"}),
                "dev-deps: archive defined_data mismatch");
        Require(arSum.m_Undefined == (std::vector<std::string>{"outside_fn"}),
                "dev-deps: archive should strip intra-archive def from undefined");

        // 3. Export symbol filter.
        Require(IsExportableDevDepsSymbol("std$io$println"), "dev-deps: crux sym must pass");
        Require(IsExportableDevDepsSymbol("crux_sqlite_3_54_sqlite3_open"), "dev-deps: vendor C sym must pass");
        Require(!IsExportableDevDepsSymbol("main") && !IsExportableDevDepsSymbol("DllMain") &&
                    !IsExportableDevDepsSymbol("__local_stdio_printf_options") &&
                    !IsExportableDevDepsSymbol("?foo@@YAXH@Z") && !IsExportableDevDepsSymbol("__real@4000") &&
                    !IsExportableDevDepsSymbol(".text"),
                "dev-deps: blocked/internal symbols must not be exportable");

        // 4. Sound partitioning fixpoint: EXE->DATA kickout + transitive DLL->EXE kickout,
        // while internal-only DLL data stays safely inside the DLL.
        CoffSymbolSummary exeObj;
        exeObj.m_DefinedCode = {"main"};
        exeObj.m_Undefined = {"data_sym_0", "fn_safe_2", "fn_internal_holder"};
        std::vector<DevDepsCandidate> cands;
        // cand 0: defines data_sym_0 (referenced by EXE -> must move to EXE!)
        cands.push_back({DevDepsCandidate::Kind::StdCgu, {{"fn_from_0"}, {"data_sym_0"}, {}}, true});
        // cand 1: calls fn_from_0 (now in EXE -> must transitively move to EXE!)
        cands.push_back({DevDepsCandidate::Kind::StdCgu, {{"fn_from_1"}, {}, {"fn_from_0"}}, true});
        // cand 2..5: clean std CGUs + one with internal-only data NOT referenced by EXE
        cands.push_back({DevDepsCandidate::Kind::StdCgu, {{"fn_safe_2"}, {"internal_only_static"}, {}}, true});
        cands.push_back({DevDepsCandidate::Kind::StdCgu, {{"fn_internal_holder"}, {}, {"internal_only_static"}}, true});
        cands.push_back({DevDepsCandidate::Kind::StdCgu, {{"fn_safe_4"}, {}, {}}, true});
        cands.push_back({DevDepsCandidate::Kind::StdCgu, {{"fn_safe_5"}, {}, {}}, true});
        cands.push_back({DevDepsCandidate::Kind::Runtime, {{"agni_allocate"}, {}, {}}, true});
        const auto k_Mask = PartitionDevDepsWindows({exeObj}, cands);
        Require(k_Mask.size() == cands.size(), "dev-deps: partition unexpectedly failed");
        Require(!k_Mask[0] && !k_Mask[1], "dev-deps: data-exporting cand 0 and its caller cand 1 must stay in EXE");
        Require(k_Mask[2] && k_Mask[3] && k_Mask[4] && k_Mask[5] && k_Mask[6],
                "dev-deps: internal-data & clean std CGUs + runtime must stay in DLL");

        // 4b. Weak externals in a VendorArchive must keep that archive out of the DLL.
        {
            CoffSymbolSummary weakV;
            weakV.m_DefinedCode = {"vendor_weak_fn"};
            weakV.m_HasWeakExternal = true;
            std::vector<DevDepsCandidate> wc = cands;
            wc.push_back({DevDepsCandidate::Kind::VendorArchive, weakV, true});
            const auto k_Wmask = PartitionDevDepsWindows({exeObj}, wc);
            Require(k_Wmask.size() == wc.size() && !k_Wmask.back(),
                    "dev-deps: vendor archive with weak externals must stay out of DLL");
        }

        // 4b2 (M2). Duplicate symbol definition between EXE and DLL candidate MUST kick the DLL
        // candidate (and any DLL candidate depending on it) back to EXE!
        {
            CoffSymbolSummary dupExe = exeObj;
            dupExe.m_DefinedCode.emplace_back("fn_safe_2"); // collides with cand 2's defined_code
            std::vector<DevDepsCandidate> dc = cands;
            // Add 2 extra clean std CGUs so kicking cand 2 + cand 3 + fn_caller_of_2 still leaves
            // >= kStdBundleMinObjects (4) clean std CGUs in the DLL.
            dc.push_back({DevDepsCandidate::Kind::StdCgu, {{"fn_safe_6"}, {}, {}}, true});
            dc.push_back({DevDepsCandidate::Kind::StdCgu, {{"fn_safe_7"}, {}, {}}, true});
            // Add a candidate that calls `fn_safe_2` so we also test cascading fixpoint kick-out.
            dc.push_back({DevDepsCandidate::Kind::StdCgu, {{"fn_caller_of_2"}, {}, {"fn_safe_2"}}, true});
            const auto k_Dmask = PartitionDevDepsWindows({dupExe}, dc);
            Require(k_Dmask.size() == dc.size() && !k_Dmask[2] && !k_Dmask[3] && !k_Dmask.back(),
                    "dev-deps: duplicate EXE+DLL code symbol must kick cand & dependents to EXE");
            // Duplicate defined_data must also kick the DLL candidate back to EXE!
            CoffSymbolSummary dupDataExe = exeObj;
            dupDataExe.m_DefinedData.emplace_back("internal_only_static");
            const auto k_Ddmask = PartitionDevDepsWindows({dupDataExe}, dc);
            Require(k_Ddmask.size() == dc.size() && !k_Ddmask[2] && !k_Ddmask[3] && !k_Ddmask.back(),
                    "dev-deps: duplicate EXE+DLL data symbol must kick cand & dependents to EXE");
        }

        // 4b3 (SEQ 44 #3). Large-export games (> k_DevDepsMaxExports) fall back to exporting only
        // EXE-referenced symbols (and trim excess DepCgu members if even referenced exports exceed
        // the PE/COFF cap), and PartitionDevDepsWindows reports exact fallback reasons.
        {
            CoffSymbolSummary bigExe;
            bigExe.m_Undefined = {"big_dep_fn_0", "std_keep_0"};
            std::vector<DevDepsCandidate> bigCands;
            DevDepsCandidate bigDep;
            bigDep.m_Kind = DevDepsCandidate::Kind::DepCgu;
            bigDep.m_Symbols.m_DefinedCode.reserve(k_DevDepsMaxExports + 10);
            for (std::size_t idx = 0; idx < k_DevDepsMaxExports + 10; ++idx)
            {
                bigDep.m_Symbols.m_DefinedCode.push_back("big_dep_fn_" + std::to_string(idx));
            }
            bigCands.push_back(std::move(bigDep));
            bigCands.push_back({DevDepsCandidate::Kind::StdCgu, {{"std_keep_0"}, {}, {}}, true});
            bigCands.push_back({DevDepsCandidate::Kind::Runtime, {{"agni_allocate"}, {}, {}}, true});

            DevDepsPartitionReport report;
            const auto k_BigMask = PartitionDevDepsWindows({bigExe}, bigCands, &report);
            Require(k_BigMask.size() == bigCands.size() && k_BigMask[0] && k_BigMask[1] && k_BigMask[2],
                    "dev-deps: >60k total exports with small referenced set must stay in DLL");
            Require(report.m_UseReferencedExportsOnly,
                    "dev-deps: >60k total exports must enable referenced-only export mode");
            Require(report.m_TotalExports > k_DevDepsMaxExports && report.m_ReferencedExports == 2,
                    "dev-deps: report must record total vs referenced export counts");
            Require(report.m_FallbackReason.empty(), "dev-deps: valid partition must have empty fallback reason");

            // Runtime kicked out by EXE data reference must report "runtime_in_exe" and rt_kick detail.
            CoffSymbolSummary rtExe;
            rtExe.m_Undefined = {"rt_data_sym"};
            std::vector<DevDepsCandidate> rtCands;
            rtCands.push_back({DevDepsCandidate::Kind::DepCgu, {{"dep_fn_0"}, {}, {}}, true});
            rtCands.push_back({DevDepsCandidate::Kind::Runtime, {{"agni_allocate"}, {"rt_data_sym"}, {}}, true});
            DevDepsPartitionReport rtReport;
            const auto k_RtMask = PartitionDevDepsWindows({rtExe}, rtCands, &rtReport);
            Require(k_RtMask.empty() && rtReport.m_FallbackReason == "runtime_in_exe" &&
                        rtReport.m_RuntimeKickDetail == "r1:rt_data_sym",
                    "dev-deps: kicked runtime must report runtime_in_exe and exact r1 kick symbol");

            // 4b4 (SEQ 46 Q1): multiple candidates totaling >60k exports shard into multiple DLLs
            // (each <=60k) with ALL symbols exported (m_UseReferencedExportsOnly == false), while
            // keeping DATA-coupled candidates in the same shard.
            {
                CoffSymbolSummary shExe;
                shExe.m_Undefined = {"sh_a_0", "sh_b_0"};
                std::vector<DevDepsCandidate> shCands;
                DevDepsCandidate shA;
                shA.m_Kind = DevDepsCandidate::Kind::DepCgu;
                shA.m_Symbols.m_DefinedData = {"shared_table_a"};
                for (std::size_t idx = 0; idx < 35000; ++idx)
                {
                    shA.m_Symbols.m_DefinedCode.push_back("sh_a_" + std::to_string(idx));
                }
                DevDepsCandidate shACoupled;
                shACoupled.m_Kind = DevDepsCandidate::Kind::DepCgu;
                shACoupled.m_Symbols.m_DefinedCode = {"sh_a_helper"};
                shACoupled.m_Symbols.m_Undefined = {"shared_table_a"}; // DATA-coupled to shA -> must share shard!
                DevDepsCandidate shB;
                shB.m_Kind = DevDepsCandidate::Kind::DepCgu;
                for (std::size_t idx = 0; idx < 35000; ++idx)
                {
                    shB.m_Symbols.m_DefinedCode.push_back("sh_b_" + std::to_string(idx));
                }
                shCands.push_back(std::move(shA));
                shCands.push_back(std::move(shACoupled));
                shCands.push_back(std::move(shB));
                shCands.push_back({DevDepsCandidate::Kind::Runtime, {{"agni_allocate"}, {}, {}}, true});

                DevDepsPartitionReport shReport;
                const auto k_ShMask = PartitionDevDepsWindows({shExe}, shCands, &shReport);
                Require(k_ShMask.size() == shCands.size() && k_ShMask[0] && k_ShMask[1] && k_ShMask[2] && k_ShMask[3],
                        "dev-deps: sharded >60k candidates must stay in DLL");
                Require(shReport.m_ShardCount == 2U && !shReport.m_UseReferencedExportsOnly,
                        "dev-deps: splittable >60k candidates must shard with full exports (not referenced-only)");

                const auto k_Shards = ShardDevDepsWindows(shCands, k_ShMask, k_DevDepsMaxExports);
                Require(k_Shards.size() == 2U, "dev-deps: ShardDevDepsWindows must produce 2 shards");
                const auto k_ShardOf = [&](std::size_t candIdx) -> std::size_t
                {
                    for (std::size_t s = 0; s < k_Shards.size(); ++s)
                    {
                        if (std::find(k_Shards[s].begin(), k_Shards[s].end(), candIdx) != k_Shards[s].end())
                        {
                            return s;
                        }
                    }
                    return k_Shards.size();
                };
                Require(k_ShardOf(0) == k_ShardOf(1),
                        "dev-deps: DATA-coupled candidates must remain in the same shard");
                Require(k_ShardOf(0) != k_ShardOf(2),
                        "dev-deps: two 35k-export candidates must be placed in distinct shards");
            }
        }

        // Verify the same checks used after staging a dev runtime and on an in-place copy.
        {
            const auto k_Staged = scratch / "runtime-copy.tmp";
            const FileDigest k_Expected{ProductDigest(k_Secret, "runtime-dll"), 11};
            WriteBytes(k_Staged, "runtime-dll");
            Require(MatchesDevRuntime(k_Secret, k_Staged, k_Expected), "dev-deps: matching copy");
            Require(!MatchesDevRuntime(k_Secret, k_Staged, FileDigest{k_Expected.m_Digest, 12}),
                    "dev-deps: wrong size");
            WriteBytes(k_Staged, "runtime-bad");
            Require(!MatchesDevRuntime(k_Secret, k_Staged, k_Expected), "dev-deps: wrong contents");
            Fs::remove(k_Staged);
            Require(!MatchesDevRuntime(k_Secret, k_Staged, k_Expected), "dev-deps: missing copy");
        }

        // 4c. Authenticated dev-deps-sidecar round-trip and tamper/path-traversal rejection.
        {
            const FileDigest k_Rfd{ProductDigest(k_Secret, "runtime-dll"), 12345};
            const std::string k_ScOk =
                FormatDevDepsSidecar(k_Secret, "dev-deps-0123456789abcdef0123456789abcdef.dll", k_Rfd);
            const auto k_ParsedSc = ParseDevDepsSidecar(k_Secret, k_ScOk);
            Require(k_ParsedSc.has_value() && k_ParsedSc->m_HasRuntime &&
                        k_ParsedSc->m_Filename == "dev-deps-0123456789abcdef0123456789abcdef.dll" &&
                        k_ParsedSc->m_Digest.m_Size == k_Rfd.m_Size &&
                        DigestEqual(k_ParsedSc->m_Digest.m_Digest, k_Rfd.m_Digest),
                    "dev-deps-sidecar: valid sidecar round-trip failed");
            const std::string k_ScNone = FormatDevDepsSidecarNone(k_Secret);
            const auto k_ParsedNone = ParseDevDepsSidecar(k_Secret, k_ScNone);
            Require(k_ParsedNone.has_value() && !k_ParsedNone->m_HasRuntime,
                    "dev-deps-sidecar: none sidecar round-trip failed");
            // Multi-shard sidecar round-trip.
            const FileDigest k_Rfd2{ProductDigest(k_Secret, "runtime-dll-2"), 67890};
            const std::string k_ScMulti = FormatDevDepsSidecar(
                k_Secret,
                std::vector<DevDepsSidecarEntry>{{"dev-deps-0123456789abcdef0123456789abcdef-s0.dll", k_Rfd},
                                                 {"dev-deps-0123456789abcdef0123456789abcdef-s1.dll", k_Rfd2}});
            const auto k_ParsedMulti = ParseDevDepsSidecar(k_Secret, k_ScMulti);
            Require(k_ParsedMulti.has_value() && k_ParsedMulti->m_HasRuntime &&
                        k_ParsedMulti->m_Filename == "dev-deps-0123456789abcdef0123456789abcdef-s0.dll" &&
                        k_ParsedMulti->m_ExtraEntries.size() == 1U &&
                        k_ParsedMulti->m_ExtraEntries[0].m_Filename ==
                            "dev-deps-0123456789abcdef0123456789abcdef-s1.dll" &&
                        k_ParsedMulti->m_ExtraEntries[0].m_Digest.m_Size == k_Rfd2.m_Size &&
                        DigestEqual(k_ParsedMulti->m_ExtraEntries[0].m_Digest.m_Digest, k_Rfd2.m_Digest),
                    "dev-deps-sidecar: multi-shard sidecar round-trip failed");
            std::string scBadMac = k_ScOk;
            const auto k_Mp = scBadMac.find("mac ");
            scBadMac[k_Mp + 4] = scBadMac[k_Mp + 4] == 'a' ? 'b' : 'a';
            Require(!ParseDevDepsSidecar(k_Secret, scBadMac).has_value(),
                    "dev-deps-sidecar: tampered MAC must be rejected");
            for (const char* badName : {".", "..", "a/b.dll", "a\\b.dll", "C:x.dll"})
            {
                const std::string k_Forged = FormatDevDepsSidecar(k_Secret, badName, k_Rfd);
                Require(!ParseDevDepsSidecar(k_Secret, k_Forged).has_value(),
                        std::string("dev-deps-sidecar: unsafe filename must be rejected: ") + badName);
            }
        }

        // 5. DevDeps MAC sidecar & key differentiation + Bloom fast-index rejection tests.
        const DevDepsMeta k_Dm{FileDigest{ProductDigest(k_Secret, "dll-bytes"), 65536},
                               FileDigest{ProductDigest(k_Secret, "lib-bytes"), 8192}};
        const std::string k_DmKeyA = "00112233445566778899aabbccddeeff";
        const std::string k_DmKeyB = "ffeeddccbbaa99887766554433221100";
        const std::string k_Dmeta = FormatDevDepsMeta(k_Secret, k_DmKeyA, k_Dm);
        const auto k_ParsedDm = ParseDevDepsMeta(k_Secret, k_DmKeyA, k_Dmeta);
        Require(k_ParsedDm.has_value() && k_ParsedDm->m_Dll.m_Size == k_Dm.m_Dll.m_Size &&
                    k_ParsedDm->m_Implib.m_Size == k_Dm.m_Implib.m_Size &&
                    DigestEqual(k_ParsedDm->m_Dll.m_Digest, k_Dm.m_Dll.m_Digest) &&
                    DigestEqual(k_ParsedDm->m_Implib.m_Digest, k_Dm.m_Implib.m_Digest),
                "dev-deps: meta round-trip failed");
        Require(!ParseDevDepsMeta(k_Secret, k_DmKeyB, k_Dmeta).has_value(),
                "dev-deps: valid meta copied from another bundle key must be rejected");
        const std::string k_ShardMeta0 = FormatDevDepsMeta(k_Secret, k_DmKeyA + "-s0", k_Dm);
        Require(ParseDevDepsMeta(k_Secret, k_DmKeyA + "-s0", k_ShardMeta0).has_value(),
                "dev-deps: shard meta round-trip failed");
        Require(!ParseDevDepsMeta(k_Secret, k_DmKeyA + "-s1", k_ShardMeta0).has_value(),
                "dev-deps: shard meta copied from shard 0 to shard 1 must be rejected");
        Require(FormatDevDepsMeta(k_Secret, "bad key", k_Dm).empty(),
                "dev-deps: invalid bundle key must be rejected when formatting");
        std::string badDm = k_Dmeta;
        const auto k_Mpos = badDm.find("mac ");
        badDm[k_Mpos + 4] = badDm[k_Mpos + 4] == 'a' ? 'b' : 'a';
        Require(!ParseDevDepsMeta(k_Secret, k_DmKeyA, badDm).has_value(), "dev-deps: tampered meta MAC accepted");
        Require(!ParseDevDepsMeta(k_Secret, k_DmKeyA, std::string_view(k_Dmeta).substr(0, 30)).has_value(),
                "dev-deps: truncated meta accepted");

        DevDepsKeyInput ki1;
        ki1.m_Triple = "x86_64-pc-windows-msvc";
        ki1.m_Arch = "x86_64";
        ki1.m_DebugName = "none";
        ki1.m_LinkerIdentity = "lld-link";
        ki1.m_RuntimeFp = "rt1";
        ki1.m_Int128Fp = "i128";
        ki1.m_IncludeRuntime = true;
        ki1.m_VendorMembers.push_back({"sqlite.a", "deadbeef", scratch / "sqlite.a"});
        DevDepsKeyInput ki2 = ki1;
        ki2.m_DebugName = "lines";
        Require(!DigestEqual(DevDepsKey(k_Secret, ki1), DevDepsKey(k_Secret, ki2)),
                "dev-deps: debug level must differentiate key");

        // Bloom fast-index: EXE referencing DLL data symbol must miss fast-hit; tampered idx MAC
        // must also miss fast-hit.
        const Fs::path k_DdCache = scratch / "dev-deps-bloom";
        Fs::create_directories(k_DdCache / "dev-deps");
        WriteDevDepsFastIndexWindows(k_Secret, ki1, cands, k_DdCache);
        const std::string k_Ki1Hex = ToHex(DevDepsKey(k_Secret, ki1)).substr(0, 32);
        const Fs::path k_IdxFile = k_DdCache / "dev-deps" / ("idx-" + k_Ki1Hex + ".idx");
        Require(Fs::is_regular_file(k_IdxFile), "dev-deps: fast index file was not written");
        // Write valid dummy dll/lib/sha so ONLY Bloom or MAC can reject.
        const std::string k_DummyDll = "dummy-dll-payload";
        const std::string k_DummyLib = "dummy-lib-payload";
        WriteBytes(k_DdCache / "dev-deps" / ("dev-deps-" + k_Ki1Hex + ".dll"), k_DummyDll);
        WriteBytes(k_DdCache / "dev-deps" / ("dev-deps-" + k_Ki1Hex + ".lib"), k_DummyLib);
        WriteBytes(k_DdCache / "dev-deps" / (k_Ki1Hex + ".sha"),
                   FormatDevDepsMeta(k_Secret, k_Ki1Hex,
                                     DevDepsMeta{FileDigest{ProductDigest(k_Secret, k_DummyDll), k_DummyDll.size()},
                                                 FileDigest{ProductDigest(k_Secret, k_DummyLib), k_DummyLib.size()}}));
        // Clean EXE (references only code symbol) hits fast path!
        CoffSymbolSummary cleanExe;
        cleanExe.m_DefinedCode = {"main"};
        cleanExe.m_Undefined = {"fn_safe_2"};
        if (SharedLinkAvailable())
        {
            const auto k_FastOk = TryDevDepsFastHitWindows(k_Secret, ki1, {cleanExe}, k_DdCache, nullptr);
            Require(k_FastOk.has_value() && k_FastOk->m_CacheHit, "dev-deps: clean EXE must hit Bloom fast-path");
        }
        // EXE referencing `data_sym_0` (in Bloom filter) MUST miss fast path!
        const auto k_FastDataMiss = TryDevDepsFastHitWindows(k_Secret, ki1, {exeObj}, k_DdCache, nullptr);
        Require(!k_FastDataMiss.has_value(), "dev-deps: EXE referencing DLL DATA symbol must miss Bloom fast-path");
        // M2: EXE defining a code or data symbol present in DLL MUST miss fast path!
        {
            CoffSymbolSummary dupCodeExe;
            dupCodeExe.m_DefinedCode = {"fn_safe_2"};
            Require(!TryDevDepsFastHitWindows(k_Secret, ki1, {dupCodeExe}, k_DdCache, nullptr).has_value(),
                    "dev-deps: EXE defining DLL code symbol must miss Bloom fast-path");
            CoffSymbolSummary dupDataExe;
            dupDataExe.m_DefinedData = {"data_sym_0"};
            Require(!TryDevDepsFastHitWindows(k_Secret, ki1, {dupDataExe}, k_DdCache, nullptr).has_value(),
                    "dev-deps: EXE defining DLL data symbol must miss Bloom fast-path");
        }
        // Tampering idx MAC MUST miss fast path!
        auto idxBytes = ReadBounded(k_IdxFile, 1U << 20U).m_Text;
        idxBytes[24] = static_cast<char>(static_cast<unsigned char>(idxBytes[24]) ^ 0xFFU);
        WriteBytes(k_IdxFile, idxBytes);
        const auto k_FastTampered = TryDevDepsFastHitWindows(k_Secret, ki1, {cleanExe}, k_DdCache, nullptr);
        Require(!k_FastTampered.has_value(), "dev-deps: tampered fast-index MAC must be rejected");
    }
    // 4. Size-cap LRU eviction: evicts oldest untouched entry while preserving recently hit entry.
    {
        const Fs::path k_LruRoot = scratch / "std-lru";
        const StdlibCache k_Lru(k_LruRoot, k_Secret);
        const Digest k_K1 = HashBytes("lru-key-1");
        const Digest k_K2 = HashBytes("lru-key-2");
        const Digest k_K3 = HashBytes("lru-key-3");
        const std::string k_Blob1(2048, 'A');
        const std::string k_Blob2(2048, 'B');
        const std::string k_Blob3(2048, 'C');
        const Fs::path k_F1 = scratch / "lru1.o";
        const Fs::path k_F2 = scratch / "lru2.o";
        const Fs::path k_F3 = scratch / "lru3.o";
        WriteBytes(k_F1, k_Blob1);
        WriteBytes(k_F2, k_Blob2);
        WriteBytes(k_F3, k_Blob3);
        k_Lru.PublishObject(k_K1, k_F1, k_Blob1.size());
        k_Lru.PublishObject(k_K2, k_F2, k_Blob2.size());
        k_Lru.PublishObject(k_K3, k_F3, k_Blob3.size());
        // Age k1 (oldest), k2 (middle), k3 (newest).
        const auto k_Now = Fs::file_time_type::clock::now();
        Fs::last_write_time(k_Lru.ObjectPath(k_K1), k_Now - std::chrono::seconds(300));
        Fs::last_write_time(k_Lru.ObjectMetaPath(k_K1), k_Now - std::chrono::seconds(300));
        Fs::last_write_time(k_Lru.ObjectPath(k_K2), k_Now - std::chrono::seconds(200));
        Fs::last_write_time(k_Lru.ObjectMetaPath(k_K2), k_Now - std::chrono::seconds(200));
        Fs::last_write_time(k_Lru.ObjectPath(k_K3), k_Now - std::chrono::seconds(100));
        Fs::last_write_time(k_Lru.ObjectMetaPath(k_K3), k_Now - std::chrono::seconds(100));
        // Touch k1 via a cache hit so k2 becomes the oldest entry!
        Require(k_Lru.MaterializeObject(k_K1, scratch / "lru_hit1.o").has_value(),
                "stdlib-cache: LRU hit on k1 failed");
        // Each entry is ~2048 + ~190 bytes (~2240 B); budget 5000 B fits 2 entries, must evict k2.
        k_Lru.TrimToBudget(5000);
        Require(!Fs::exists(k_Lru.ObjectPath(k_K2)) && !Fs::exists(k_Lru.ObjectMetaPath(k_K2)),
                "stdlib-cache: LRU eviction must remove oldest untouched entry k2");
        Require(k_Lru.MaterializeObject(k_K1, scratch / "lru_after1.o").has_value(),
                "stdlib-cache: recently used entry k1 must survive LRU trim");
        Require(k_Lru.MaterializeObject(k_K3, scratch / "lru_after3.o").has_value(),
                "stdlib-cache: newest entry k3 must survive LRU trim");
    }
    std::printf("ok stdlib-cache\n");
    return 0;
}

void CompilerIdentityTests(const Fs::path& scratch)
{
#if defined(_WIN32) || defined(__linux__)
    Fs::create_directories(scratch);
    const auto k_File = scratch / "compiler.bin";
    const auto k_Id = Fingerprint("compiler A");
    const auto k_Other = Fingerprint("compiler B");
    auto put = [](std::string& data, size_t at, uint64_t value, size_t width)
    {
        for (size_t i = 0; i < width; ++i)
        {
            data.at(at + i) = static_cast<char>((value >> (i * 8U)) & 255U);
        }
    };
    std::string valid(1024, '\0');
    valid.replace(512, 72, "AGNIID01" + k_Id);
#ifdef _WIN32
    valid.replace(0, 2, "MZ");
    put(valid, 60, 64, 4);
    valid.replace(64, 2, "PE");
    put(valid, 68, 0x8664, 2);
    put(valid, 70, 2, 2);
    put(valid, 84, 240, 2);
    put(valid, 88, 0x20b, 2);
    constexpr size_t k_Entry = 64 + 24 + 240;
    constexpr size_t k_Stride = 40;
    valid.replace(k_Entry, 7, ".agniid");
    put(valid, k_Entry + 8, 73, 4);
    put(valid, k_Entry + 16, 512, 4);
    put(valid, k_Entry + 20, 512, 4);
    put(valid, k_Entry + 36, 0x40000040U, 4);
#else
    valid.replace(0, 7, "\177ELF\2\1\1");
    put(valid, 16, 3, 2);
    put(valid, 18, 62, 2);
    put(valid, 20, 1, 4);
    put(valid, 40, 64, 8);
    put(valid, 52, 64, 2);
    put(valid, 58, 64, 2);
    put(valid, 60, 4, 2);
    put(valid, 62, 1, 2);
    put(valid, 128 + 4, 3, 4); // SHT_STRTAB
    put(valid, 128 + 24, 384, 8);
    put(valid, 128 + 32, 9, 8);
    valid.replace(385, 7, ".agniid");
    constexpr size_t k_Entry = 192;
    constexpr size_t k_Stride = 64;
    put(valid, k_Entry, 1, 4);
    put(valid, k_Entry + 4, 1, 4);
    put(valid, k_Entry + 8, 2, 8);
    put(valid, k_Entry + 24, 512, 8);
    put(valid, k_Entry + 32, 73, 8);
#endif
    WriteBytes(k_File, valid);
    Require(CompilerHasIdentity(k_File, k_Id), "identity: valid record");
    Require(!CompilerHasIdentity(k_File, k_Other), "identity: mismatched build");
    const auto k_Stamp = Fs::last_write_time(k_File);
    const auto k_Original = MakeNoopToolchain(k_File, k_Id);
    auto changed = valid;
    changed.replace(520, 64, k_Other);
    WriteBytes(k_File, changed);
    Fs::last_write_time(k_File, k_Stamp);
    const auto k_Replacement = MakeNoopToolchain(k_File, k_Other);
    Require(!CompilerHasIdentity(k_File, k_Id) && CompilerHasIdentity(k_File, k_Other) &&
                k_Original.m_Compiler == k_Replacement.m_Compiler && k_Original.Identity() != k_Replacement.Identity(),
            "identity: stale verdict or no-op key on equal metadata");

    const auto k_Reject = [&](const std::string& data)
    {
        WriteBytes(k_File, data);
        Require(!CompilerHasIdentity(k_File, k_Id), "identity: accepted malformed image");
    };
    const auto k_Corrupt = [&](size_t at, uint64_t value, size_t width)
    {
        auto bad = valid;
        put(bad, at, value, width);
        k_Reject(bad);
    };
    for (const size_t k_Length : {0U, 63U, 91U, 247U, 384U, 512U, 584U})
    {
        k_Reject(valid.substr(0, k_Length));
    }
    k_Reject(std::string(valid).replace(k_Entry + k_Stride, k_Stride, valid, k_Entry, k_Stride));
    k_Corrupt(0, 0, 1);
    k_Corrupt(k_Entry, 0, 1);
    k_Corrupt(519, '2', 1);
    k_Corrupt(584, 'X', 1);
#ifdef _WIN32
    k_Corrupt(60, UINT32_MAX, 4);
    k_Corrupt(70, UINT16_MAX, 2);
    k_Corrupt(84, UINT16_MAX, 2);
    k_Corrupt(k_Entry + 8, 74, 4);
    k_Corrupt(k_Entry + 16, 513, 4);
    k_Corrupt(k_Entry + 20, UINT32_MAX, 4);
    k_Corrupt(k_Entry + 36, 0xc0000040U, 4);
#else
    k_Corrupt(40, UINT64_MAX, 8);
    k_Corrupt(60, UINT16_MAX, 2);
    k_Corrupt(62, 4, 2);
    k_Corrupt(128 + 32, UINT64_MAX, 8);
    k_Corrupt(128 + 24, UINT64_MAX, 8);
    k_Corrupt(k_Entry, UINT32_MAX, 4);
    k_Corrupt(k_Entry + 8, 3, 8);
    k_Corrupt(k_Entry + 24, UINT64_MAX, 8);
    k_Corrupt(k_Entry + 32, 74, 8);
#endif
#else
    (void)scratch;
#endif
}

auto DaemonTests(const Fs::path& scratch) -> int
{
    CompilerIdentityTests(scratch);
    const auto k_PushU32 = [](std::string& out, uint32_t v)
    {
        out.push_back(static_cast<char>(v & 0xFFU));
        out.push_back(static_cast<char>((v >> 8U) & 0xFFU));
        out.push_back(static_cast<char>((v >> 16U) & 0xFFU));
        out.push_back(static_cast<char>((v >> 24U) & 0xFFU));
    };

    // 1. Wire framing round-trip for StatusResp, StopResp, CompileReq, CompileResp.
    {
        DaemonStatus stIn;
        stIn.m_Pid = 4242;
        stIn.m_UptimeSecs = 123;
        stIn.m_RequestsServed = 7;
        stIn.m_RssMib = 99;
        stIn.m_CacheEntries = 128;
        stIn.m_BuildId = "build-abc-123";
        stIn.m_Endpoint = "\\\\.\\pipe\\agni-daemon-test";

        const auto k_EncodedPayload = EncodeStatusResp(stIn);
        if (!k_EncodedPayload.has_value())
        {
            Fail("daemon: encode StatusResp payload");
        }
        const auto k_FrameBytes = EncodeDaemonFrame(DaemonMsgType::StatusResp, *k_EncodedPayload);
        if (!k_FrameBytes.has_value())
        {
            Fail("daemon: encode StatusResp frame failed");
        }

        DaemonFrame decodedFrame;
        Require(DecodeDaemonFrame(*k_FrameBytes, decodedFrame), "daemon: decode StatusResp frame");
        Require(decodedFrame.m_Type == DaemonMsgType::StatusResp, "daemon: StatusResp type");

        DaemonStatus stOut;
        Require(DecodeStatusResp(decodedFrame.m_Payload, stOut), "daemon: decode StatusResp");
        Require(stOut.m_Pid == stIn.m_Pid && stOut.m_UptimeSecs == stIn.m_UptimeSecs &&
                    stOut.m_RequestsServed == stIn.m_RequestsServed && stOut.m_RssMib == stIn.m_RssMib &&
                    stOut.m_CacheEntries == stIn.m_CacheEntries && stOut.m_BuildId == stIn.m_BuildId &&
                    stOut.m_Endpoint == stIn.m_Endpoint,
                "daemon: StatusResp round-trip mismatch");
    }
    {
        const auto k_Payload = EncodeStopResp(true);
        if (!k_Payload.has_value())
        {
            Fail("daemon: encode StopResp payload");
        }
        const auto k_FrameBytes = EncodeDaemonFrame(DaemonMsgType::StopResp, *k_Payload);
        if (!k_FrameBytes.has_value())
        {
            Fail("daemon: encode StopResp frame");
        }
        DaemonFrame decoded;
        Require(DecodeDaemonFrame(*k_FrameBytes, decoded) && decoded.m_Type == DaemonMsgType::StopResp,
                "daemon: decode StopResp frame");
        bool ok = false;
        Require(DecodeStopResp(decoded.m_Payload, ok) && ok, "daemon: decode StopResp payload");
    }
    {
        DaemonCompileReq reqIn;
        reqIn.m_BuildId = Fingerprint("compile-request");
        reqIn.m_StdinTty = true;
        reqIn.m_StdoutTty = false;
        reqIn.m_StderrTty = true;
        reqIn.m_Cwd = "C:/work/proj";
        reqIn.m_Argv = {"agni", "build", "main.agni", "-o", "app.exe"};
        reqIn.m_Env = {{"PATH", "/usr/bin"}, {"AGNI_STD_CACHE", "1"}};

        const auto k_Payload = EncodeCompileReq(reqIn);
        if (!k_Payload.has_value())
        {
            Fail("daemon: encode CompileReq payload");
        }
        const auto k_FrameBytes = EncodeDaemonFrame(DaemonMsgType::CompileReq, *k_Payload);
        if (!k_FrameBytes.has_value())
        {
            Fail("daemon: encode CompileReq frame");
        }
        DaemonFrame decoded;
        Require(DecodeDaemonFrame(*k_FrameBytes, decoded) && decoded.m_Type == DaemonMsgType::CompileReq,
                "daemon: decode CompileReq frame");

        DaemonCompileReq reqOut;
        Require(DecodeCompileReq(decoded.m_Payload, reqOut), "daemon: decode CompileReq");
        Require(reqOut.m_StdinTty == reqIn.m_StdinTty && reqOut.m_StdoutTty == reqIn.m_StdoutTty &&
                    reqOut.m_StderrTty == reqIn.m_StderrTty && reqOut.m_Cwd == reqIn.m_Cwd &&
                    reqOut.m_Argv == reqIn.m_Argv && reqOut.m_Env == reqIn.m_Env && reqOut.m_BuildId == reqIn.m_BuildId,
                "daemon: CompileReq round-trip mismatch");
        auto old = *k_FrameBytes;
        old[8] = 1;
        Require(!DecodeDaemonFrame(old, decoded), "daemon: reject v1 compile frame");
        for (const auto& malformed : {std::string(63, 'a'), std::string(65, 'a'), std::string(64, 'A'),
                                      std::string(64, 'g'), std::string(64, '\0')})
        {
            reqIn.m_BuildId = malformed;
            Require(!EncodeCompileReq(reqIn) && !DecodeCompileReq(malformed + k_Payload->substr(64), reqOut),
                    "daemon: malformed build ID");
        }
    }
    {
        DaemonCompileResp respIn;
        respIn.m_ExitCode = 1;
        respIn.m_DaemonHit = true;
        respIn.m_RssMib = 256;
        respIn.m_RequestsServed = 42;
        respIn.m_CacheEntries = 199;
        respIn.m_StdoutBytes = "Built app.exe\n";
        respIn.m_StderrBytes = "warning: unused variable\n";

        const auto k_Payload = EncodeCompileResp(respIn);
        if (!k_Payload.has_value())
        {
            Fail("daemon: encode CompileResp payload");
        }
        const auto k_FrameBytes = EncodeDaemonFrame(DaemonMsgType::CompileResp, *k_Payload);
        if (!k_FrameBytes.has_value())
        {
            Fail("daemon: encode CompileResp frame");
        }
        DaemonFrame decoded;
        Require(DecodeDaemonFrame(*k_FrameBytes, decoded) && decoded.m_Type == DaemonMsgType::CompileResp,
                "daemon: decode CompileResp frame");

        DaemonCompileResp respOut;
        Require(DecodeCompileResp(decoded.m_Payload, respOut), "daemon: decode CompileResp");
        Require(respOut.m_ExitCode == respIn.m_ExitCode && respOut.m_DaemonHit == respIn.m_DaemonHit &&
                    respOut.m_RssMib == respIn.m_RssMib && respOut.m_RequestsServed == respIn.m_RequestsServed &&
                    respOut.m_CacheEntries == respIn.m_CacheEntries && respOut.m_StdoutBytes == respIn.m_StdoutBytes &&
                    respOut.m_StderrBytes == respIn.m_StderrBytes,
                "daemon: CompileResp round-trip mismatch");
    }

    // 2. Oversized & malformed frame rejection.
    {
        const std::string k_Huge(k_DaemonMaxFrameBytes + 1, 'x');
        Require(!EncodeDaemonFrame(DaemonMsgType::CompileReq, k_Huge).has_value(),
                "daemon: encode must reject > 4 MiB payload");

        DaemonFrame out;
        // Truncated header
        Require(!DecodeDaemonFrame("AGND01", out), "daemon: reject truncated header");
        // Bad magic
        std::string badMagic = "BADMAGIC";
        k_PushU32(badMagic, k_DaemonProtocolVersion);
        k_PushU32(badMagic, 1u);
        k_PushU32(badMagic, 0u);
        Require(!DecodeDaemonFrame(badMagic, out), "daemon: reject bad magic");
        // Bad version
        std::string badVer(k_DaemonMagic, 8);
        k_PushU32(badVer, 99u);
        k_PushU32(badVer, 1u);
        k_PushU32(badVer, 0u);
        Require(!DecodeDaemonFrame(badVer, out), "daemon: reject bad version");
        // Unknown message type
        std::string badType(k_DaemonMagic, 8);
        k_PushU32(badType, k_DaemonProtocolVersion);
        k_PushU32(badType, 0xFFu);
        k_PushU32(badType, 0u);
        Require(!DecodeDaemonFrame(badType, out), "daemon: reject unknown type");
        // Oversized length field in header (> 4 MiB)
        std::string oversizeHdr(k_DaemonMagic, 8);
        k_PushU32(oversizeHdr, k_DaemonProtocolVersion);
        k_PushU32(oversizeHdr, 1u);
        k_PushU32(oversizeHdr, static_cast<uint32_t>(k_DaemonMaxFrameBytes + 1));
        Require(!DecodeDaemonFrame(oversizeHdr, out), "daemon: reject oversized header length");
        // Trailing bytes
        auto valid = EncodeDaemonFrame(DaemonMsgType::StatusReq, {});
        if (!valid.has_value())
        {
            Fail("daemon: encode StatusReq");
        }
        valid->push_back('Z');
        Require(!DecodeDaemonFrame(*valid, out), "daemon: reject trailing bytes");
    }

    // 3. Count clamping BEFORE .reserve(...) (forged counts must fail cleanly without OOM).
    // Wire layout of CompileReq: build ID (64 hex bytes), cwd(str), argc(u32), argv[argc](str),
    // envc(u32), env[envc](str,str), stdin_tty(u8), stdout_tty(u8), stderr_tty(u8).
    {
        DaemonCompileReq req;
        // Forged cwd_len = 0xFFFFFFFF
        std::string badCwd(64, 'b');
        k_PushU32(badCwd, 0xFFFFFFFFu);
        Require(!DecodeCompileReq(badCwd, req), "daemon: reject forged cwd_len");

        // Forged argc = 0xFFFFFFFF
        std::string badArgcMax(64, 'b');
        k_PushU32(badArgcMax, 0u);          // cwd_len = 0
        k_PushU32(badArgcMax, 0xFFFFFFFFu); // argc
        Require(!DecodeCompileReq(badArgcMax, req), "daemon: reject argc=0xFFFFFFFF");

        // Forged argc > daemon_max_argv_count (even with plenty of trailing bytes)
        std::string badArgcCap(64, 'b');
        k_PushU32(badArgcCap, 0u); // cwd_len = 0
        k_PushU32(badArgcCap, k_DaemonMaxArgvCount + 1);
        badArgcCap.append((static_cast<size_t>(k_DaemonMaxArgvCount) + 2U) * 4U, '\0');
        Require(!DecodeCompileReq(badArgcCap, req), "daemon: reject argc > cap");

        // Forged argc > remaining / 4 (e.g. argc=100 with only 20 bytes left)
        std::string badArgcRem(64, 'b');
        k_PushU32(badArgcRem, 0u); // cwd_len = 0
        k_PushU32(badArgcRem, 100u);
        badArgcRem.append(20, '\0');
        Require(!DecodeCompileReq(badArgcRem, req), "daemon: reject argc > remaining/4");

        // Forged envc = 0xFFFFFFFF
        std::string badEnvcMax(64, 'b');
        k_PushU32(badEnvcMax, 0u);          // cwd_len = 0
        k_PushU32(badEnvcMax, 0u);          // argc = 0
        k_PushU32(badEnvcMax, 0xFFFFFFFFu); // envc
        Require(!DecodeCompileReq(badEnvcMax, req), "daemon: reject envc=0xFFFFFFFF");

        // Forged envc > daemon_max_env_count (even with plenty of trailing bytes)
        std::string badEnvcCap(64, 'b');
        k_PushU32(badEnvcCap, 0u); // cwd_len = 0
        k_PushU32(badEnvcCap, 0u); // argc = 0
        k_PushU32(badEnvcCap, k_DaemonMaxEnvCount + 1);
        badEnvcCap.append((static_cast<size_t>(k_DaemonMaxEnvCount) + 2U) * 8U, '\0');
        Require(!DecodeCompileReq(badEnvcCap, req), "daemon: reject envc > cap");

        // Forged envc > remaining / 8
        std::string badEnvcRem(64, 'b');
        k_PushU32(badEnvcRem, 0u); // cwd_len = 0
        k_PushU32(badEnvcRem, 0u); // argc = 0
        k_PushU32(badEnvcRem, 100u);
        badEnvcRem.append(40, '\0');
        Require(!DecodeCompileReq(badEnvcRem, req), "daemon: reject envc > remaining/8");

        // Forged CompileResp stdout_len = 0xFFFFFFFF (after 4-byte exit_code)
        DaemonCompileResp resp;
        std::string badResp;
        k_PushU32(badResp, 0u); // exit_code
        k_PushU32(badResp, 0xFFFFFFFFu);
        Require(!DecodeCompileResp(badResp, resp), "daemon: reject forged CompileResp len");

        // Oversized StatusResp rejected before .reserve(...) and on decode
        DaemonStatus hugeSt;
        hugeSt.m_BuildId.assign(k_DaemonMaxFrameBytes, 'a');
        Require(!EncodeStatusResp(hugeSt).has_value(), "daemon: encode_status_resp must reject oversized fields");
        DaemonStatus parsedSt;
        const std::string k_HugeStPayload(k_DaemonMaxFrameBytes + 1, '\0');
        Require(!DecodeStatusResp(k_HugeStPayload, parsedSt), "daemon: decode_status_resp must reject > 4 MiB payload");
    }

    // 4. Endpoint key isolation & safe address (never in %TEMP% / $TMPDIR).
    {
        const Fs::path k_FakeExe = Fs::current_path() / "agni";
        const std::string k_K1 = DaemonEndpointKey("build-id-1", k_FakeExe);
        const std::string k_K2 = DaemonEndpointKey("build-id-2", k_FakeExe);
        Require(k_K1.size() == 32 && k_K2.size() == 32 && k_K1 != k_K2,
                "daemon: endpoint key must change when build_id changes");
        // UAC / Integrity-Level boundary: medium vs high integrity and non-elevated vs elevated
        // must never share a daemon endpoint key.
        const std::string k_Med = DaemonEndpointKeyForIdentity("build-id-1", k_FakeExe, "S-1-5-21-1000", 8192, false);
        const std::string k_High = DaemonEndpointKeyForIdentity("build-id-1", k_FakeExe, "S-1-5-21-1000", 12288, false);
        const std::string k_Elev = DaemonEndpointKeyForIdentity("build-id-1", k_FakeExe, "S-1-5-21-1000", 12288, true);
        Require(k_Med != k_High && k_High != k_Elev && k_Med != k_Elev,
                "daemon: endpoint key must separate integrity RIDs and UAC elevation");
        const std::string k_Addr = DaemonEndpointAddress("build-id-1", k_FakeExe);
        Require(!k_Addr.empty(), "daemon: endpoint address non-empty");
#ifdef _WIN32
        Require(k_Addr.starts_with("\\\\.\\pipe\\agni-daemon-"),
                "daemon: Windows endpoint must be a named pipe under \\\\.\\pipe\\agni-daemon-");
#else
        Require(k_Addr.find("daemon-") != std::string::npos && k_Addr.ends_with(".sock"),
                "daemon: POSIX endpoint must end with .sock");
#endif
    }

    // 5. Bypass policy checks.
    {
        const auto k_Bypassed = [](std::initializer_list<const char*> args)
        {
            std::vector<const char*> vec(args);
            return DaemonShouldBypass(static_cast<int>(vec.size()), vec.data());
        };
        Require(!k_Bypassed({"agni", "build", "main.agni", "-o", "app.exe"}), "daemon: normal build must not bypass");
        Require(!k_Bypassed({"agni", "check", "main.agni"}), "daemon: normal check must not bypass");
        Require(k_Bypassed({"agni", "build", "main.agni", "--no-daemon"}), "daemon: --no-daemon must bypass");
        Require(k_Bypassed({"agni", "build", "main.agni", "--no-incremental"}), "daemon: --no-incremental must bypass");
        Require(k_Bypassed({"agni", "build", "main.agni", "--verify-incremental"}),
                "daemon: --verify-incremental must bypass");
        Require(k_Bypassed({"agni", "build", "main.agni", "--emit-llvm"}), "daemon: --emit-llvm must bypass");
        Require(k_Bypassed({"agni", "build", "main.agni", "--dump-ast"}), "daemon: --dump-* must bypass");
        Require(k_Bypassed({"agni", "--daemon-serve"}), "daemon: --daemon-serve must bypass");
        Require(k_Bypassed({"agni", "--daemon-status"}), "daemon: --daemon-status must bypass");
        Require(k_Bypassed({"agni", "--daemon-stop"}), "daemon: --daemon-stop must bypass");
        Require(k_Bypassed({"agni", "--help"}), "daemon: --help must bypass");
        Require(k_Bypassed({"agni", "--version"}), "daemon: --version must bypass");
        Require(k_Bypassed({"agni", "--lsp"}), "daemon: --lsp must bypass");
        Require(k_Bypassed({"agni", "run", "main.agni"}), "daemon: run must bypass");
        Require(k_Bypassed({"agni", "check", "-"}), "daemon: stdin - must bypass");
    }

    // 6. DaemonLru entry-count & byte-budget eviction + MRU promotion.
    {
        DaemonLru<std::string, std::string> lru(3, 100);
        lru.Put("a", "111", 30);
        lru.Put("b", "222", 30);
        lru.Put("c", "333", 30);
        Require(lru.Size() == 3 && lru.TotalBytes() == 90, "daemon-lru: initial 3 entries");
        // Promote "a" to MRU so "b" is LRU.
        const auto* gotA = lru.Get("a");
        Require(gotA != nullptr && *gotA == "111", "daemon-lru: get(a) promotes MRU");
        // Insert "d" (30 bytes) -> exceeds entry cap (3) and byte cap (100), evicts "b" (and "c"
        // for bytes).
        lru.Put("d", "444", 30);
        Require(lru.Get("b") == nullptr, "daemon-lru: LRU entry b must be evicted");
        Require(lru.Get("a") != nullptr && lru.Get("d") != nullptr, "daemon-lru: MRU entries a and d must survive");
        Require(lru.Size() <= 3 && lru.TotalBytes() <= 100, "daemon-lru: caps respected");
        // Oversized single item (> max_bytes) must not be inserted.
        lru.Put("huge", "xxx", 101);
        Require(lru.Get("huge") == nullptr, "daemon-lru: item > max_bytes rejected");
        // Update existing key adjusts byte budget.
        const size_t k_BeforeBytes = lru.TotalBytes();
        lru.Put("d", "4444", 40);
        Require(lru.TotalBytes() == k_BeforeBytes + 10, "daemon-lru: replace updates byte count");
        // take() removes and adjusts byte count.
        auto taken = lru.Take("d");
        Require(taken.has_value() && *taken == "4444" && lru.Get("d") == nullptr, "daemon-lru: take removes entry");
        lru.Clear();
        Require(lru.Size() == 0 && lru.TotalBytes() == 0, "daemon-lru: clear empties cache");
    }

    // 7. Mid-build edit race guard (B1): DaemonCaptureWarmNonRootStamps must refuse to store
    //    if a non-root file changed on disk between read and store, even when mtime is backdated
    //    outside the racy window with identical byte length.
    {
        Fs::create_directories(scratch);
        const Fs::path k_DepPath = scratch / "midbuild_dep.agni";
        const std::string k_OrigText = "module dep;\npub fn val(): i32 { return 11; }\n";
        const std::string k_RaceText = "module dep;\npub fn val(): i32 { return 99; }\n";
        Require(k_OrigText.size() == k_RaceText.size(), "daemon-b1: same-size fixture");
        WriteBytes(k_DepPath, k_OrigText);
        const auto k_OldTime = Fs::file_time_type::clock::now() - std::chrono::seconds(10);
        Fs::last_write_time(k_DepPath, k_OldTime);
        const auto k_StatAtRead = QueryFileStat(k_DepPath);
        Require(k_StatAtRead.has_value(), "daemon-b1: initial stat failed");

        Program prog;
        Source rootSrc;
        rootSrc.m_Path = (scratch / "midbuild_main.agni").string();
        auto root = std::make_unique<Unit>();
        root->m_Source = &rootSrc;
        root->m_Module.m_Name = "app";
        prog.m_Units.push_back(std::move(root));

        Source depSrc;
        depSrc.m_Path = k_DepPath.string();
        depSrc.m_Text = k_OrigText;
        auto dep = std::make_unique<Unit>();
        dep->m_Source = &depSrc;
        dep->m_Module.m_Name = "dep";
        dep->m_Origin.m_ReadStat = k_StatAtRead;
        prog.m_Units.push_back(std::move(dep));

        std::vector<WarmUnitStamp> stamps;
        // Before any mid-build edit: capture AND warm-program validation must both succeed.
        Require(DaemonCaptureWarmNonRootStamps(prog, size_t{1024} * 1024, stamps),
                "daemon-b1: clean capture must succeed");
        Require(stamps.size() == 1 && DigestEqual(stamps[0].m_CompiledRawDigest, HashBytes(k_OrigText)),
                "daemon-b1: captured stamp must record compiled raw digest");

        WarmProgramEntry entry;
        entry.m_Program = std::make_unique<Program>(std::move(prog));
        entry.m_NonRootStamps = stamps;
        Require(DaemonValidateWarmProgram(entry, size_t{1024} * 1024, 1),
                "daemon-b1: daemon_validate_warm_program must accept unchanged non-root file");

        // Simulate mid-build edit + backdate mtime > 10s into the past.
        WriteBytes(k_DepPath, k_RaceText);
        Fs::last_write_time(k_DepPath, k_OldTime);
        std::vector<WarmUnitStamp> stampsAfter;
        Require(!DaemonCaptureWarmNonRootStamps(*entry.m_Program, size_t{1024} * 1024, stampsAfter),
                "daemon-b1: mid-build edit (even backdated with same size) must refuse warm cache "
                "store");

        // Also verify DaemonValidateWarmProgram rejects the populated entry now that
        // dep.agni has changed on disk (ctime/digest drift).
        Require(!DaemonValidateWarmProgram(entry, size_t{1024} * 1024, 1),
                "daemon-b1: daemon_validate_warm_program must reject drifted non-root file");

        // Phase 7A: DaemonDiffWarmProgram classifies edited user non-root units as dirty
        // while keeping usable=true, and forces full miss (usable=false) on shipped_std drift.
        {
            Source rootCheck;
            rootCheck.m_Path = rootSrc.m_Path;
            rootCheck.m_Text = "module app;\nimport dep;\nfn main(): i32 { return dep::val(); }\n";
            entry.m_RootSource = std::make_unique<Source>(rootCheck);
            WarmProgramDiff diff;
            Require(DaemonDiffWarmProgram(entry, rootCheck, size_t{1024} * 1024, 1, diff),
                    "daemon-p7a: user non-root edit must stay usable");
            Require(diff.m_Usable && !diff.m_RootDirty && diff.m_DirtyNonRoot.size() == 1 &&
                        diff.m_DirtyNonRoot[0].m_UnitIndex == 1 && diff.m_DirtyNonRoot[0].m_SourceText == k_RaceText,
                    "daemon-p7a: must classify unit 1 as dirty with freshly read text");

            // Shipped std edit must force full miss (`usable == false`).
            entry.m_Program->m_Units[1]->m_ShippedStd = true;
            WarmProgramDiff stdDiff;
            Require(!DaemonDiffWarmProgram(entry, rootCheck, size_t{1024} * 1024, 1, stdDiff) && !stdDiff.m_Usable,
                    "daemon-p7a: shipped_std edit must force full miss");
            entry.m_Program->m_Units[1]->m_ShippedStd = false;

            // Root stubbed flag forces root_dirty = true even when root text matches.
            entry.m_RootStubbed = true;
            WarmProgramDiff stubDiff;
            Require(DaemonDiffWarmProgram(entry, rootCheck, size_t{1024} * 1024, 1, stubDiff) && stubDiff.m_RootDirty,
                    "daemon-p7a: root_stubbed must force root_dirty=true");
        }
    }

    // 8. Phase 6B: Pool slot isolation, env-override request building, and non-blocking STATUS
    //    while a CompileReq is actively blocked inside daemon_serve.
    {
        const Fs::path k_FakeExe = Fs::current_path() / "agni";
        const std::string k_K0Default = DaemonEndpointKey("build-id-p6b", k_FakeExe);
        const std::string k_K0 = DaemonEndpointKey("build-id-p6b", k_FakeExe, 0);
        const std::string k_K1 = DaemonEndpointKey("build-id-p6b", k_FakeExe, 1);
        const std::string k_K2 = DaemonEndpointKey("build-id-p6b", k_FakeExe, 2);
        const std::string k_K3 = DaemonEndpointKey("build-id-p6b", k_FakeExe, 3);
        Require(k_K0Default == k_K0, "daemon-p6b: slot 0 must match default primary key");
        Require(k_K0 != k_K1 && k_K0 != k_K2 && k_K0 != k_K3 && k_K1 != k_K2 && k_K1 != k_K3 && k_K2 != k_K3,
                "daemon-p6b: pool slots 0..3 must have distinct endpoint keys");

        const auto k_ReqMerged = BuildDaemonCompileReq(
            {"agni", "build", "main.agni", "--daemon", "-o", "app.exe"},
            {{"AGNI_INTERNAL_NOOP_CHECKED", "miss"}, {"AGNI_COLOR", "never"}, {"AGNI_DAEMON", "1"}}, true);
        Require(!k_ReqMerged.m_StdinTty && !k_ReqMerged.m_StdoutTty && !k_ReqMerged.m_StderrTty,
                "daemon-p6b: capture_stdio must clear tty flags");
        Require(std::find(k_ReqMerged.m_Argv.begin(), k_ReqMerged.m_Argv.end(), "--daemon") == k_ReqMerged.m_Argv.end(),
                "daemon-p6b: --daemon must be stripped from request argv");
        bool sawNoop = false;
        bool sawColor = false;
        bool sawDaemon = false;
        for (const auto& [k_Ek, k_Ev] : k_ReqMerged.m_Env)
        {
            if (k_Ek == "AGNI_INTERNAL_NOOP_CHECKED" && k_Ev == "miss")
            {
                sawNoop = true;
            }
            if (k_Ek == "AGNI_COLOR" && k_Ev == "never")
            {
                sawColor = true;
            }
            if (k_Ek == "AGNI_DAEMON")
            {
                sawDaemon = true;
            }
        }
        Require(sawNoop && sawColor && !sawDaemon,
                "daemon-p6b: env overrides must merge forwarded keys and filter AGNI_DAEMON");

        // Non-blocking STATUS test against a live in-process daemon_serve server.
        const std::string k_UniqueBid =
            Fingerprint("p6b-nonblock-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::promise<void> compileStarted;
        std::promise<void> releaseCompile;
        std::shared_future<void> releaseFuture = releaseCompile.get_future().share();
        std::atomic<bool> startedOnce{false};

        DaemonServeOptions opts;
        opts.m_IdleTimeoutSecs = 30;
        opts.m_MaxRssMib = 0; // disable RSS eviction in unit test
        opts.m_PoolSlot = 0;
        opts.m_BuildId = k_UniqueBid;
        opts.m_CompilerExe = k_FakeExe;

        std::thread serverThread(
            [&]()
            {
                (void)DaemonServe(
                    opts,
                    [&](const DaemonCompileReq&) -> DaemonCompileResp
                    {
                        if (!startedOnce.exchange(true))
                        {
                            compileStarted.set_value();
                        }
                        (void)releaseFuture.wait_for(std::chrono::seconds(10));
                        DaemonCompileResp r;
                        r.m_ExitCode = 0;
                        r.m_StdoutBytes = "compiled-ok\n";
                        return r;
                    },
                    nullptr,
                    []() -> uint64_t
                    {
                        return 7;
                    });
            });

        // Wait for server to bind and answer initial STATUS.
        bool ready = false;
        const auto k_BindDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < k_BindDeadline)
        {
            if (DaemonQueryStatus(k_UniqueBid, k_FakeExe))
            {
                ready = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        Require(ready, "daemon-p6b: in-process daemon_serve did not become ready");

        DaemonCompileResp compileResp;
        std::atomic<bool> compileOk{false};
        std::thread clientThread(
            [&]()
            {
                DaemonCompileReq creq;
                creq.m_Argv = {"agni", "check", "main.agni"};
                compileOk.store(DaemonTryCompile(k_UniqueBid, k_FakeExe, creq, compileResp, false, 0));
            });

        // Wait until handler is actively executing and blocked.
        Require(compileStarted.get_future().wait_for(std::chrono::seconds(3)) == std::future_status::ready,
                "daemon-p6b: compile handler did not start");

        // Query STATUS while the compile is blocked: must answer immediately (< 1000ms).
        const auto k_StStart = std::chrono::steady_clock::now();
        const auto k_MidStatus = DaemonQueryStatus(k_UniqueBid, k_FakeExe);
        const auto k_StMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - k_StStart).count();
        releaseCompile.set_value();
        clientThread.join();

        if (!k_MidStatus.has_value())
        {
            Fail("daemon-p6b: STATUS must succeed while CompileReq is active");
        }
        Require(k_StMs < 1000, "daemon-p6b: STATUS blocked behind active CompileReq");
        Require(k_MidStatus->m_CacheEntries == 7, "daemon-p6b: STATUS cache_entries mismatch");
        Require(compileOk.load() && compileResp.m_ExitCode == 0 && compileResp.m_StdoutBytes == "compiled-ok\n" &&
                    compileResp.m_RequestsServed == 1,
                "daemon-p6b: blocked CompileReq must complete cleanly after release");

        const auto k_AfterStatus = DaemonQueryStatus(k_UniqueBid, k_FakeExe);
        Require(k_AfterStatus.has_value() && k_AfterStatus->m_RequestsServed == 1,
                "daemon-p6b: requests_served must increment after compile");
        Require(DaemonRequestStop(k_UniqueBid, k_FakeExe), "daemon-p6b: daemon_request_stop must succeed");
        serverThread.join();
    }

    std::printf("ok daemon\n");
    return 0;
}

auto FastX64Tests(const Fs::path&) -> int
{
    const auto k_A = X64::FastX64SelftestObjects();
    const auto k_B = X64::FastX64SelftestObjects();
    Require(!k_A.m_CoffBytes.empty() && k_A.m_CoffBytes == k_B.m_CoffBytes,
            "fast_x64 COFF output must be 100% deterministic");
    Require(!k_A.m_ElfBytes.empty() && k_A.m_ElfBytes == k_B.m_ElfBytes,
            "fast_x64 ELF64 output must be 100% deterministic");

    const auto k_Rd16 = [](const std::string& s, size_t o) -> uint16_t
    {
        return static_cast<uint16_t>(static_cast<unsigned>(static_cast<uint8_t>(s[o])) |
                                     (static_cast<unsigned>(static_cast<uint8_t>(s[o + 1])) << 8U));
    };
    auto rd32 = [](const std::string& s, size_t o) -> uint32_t
    {
        return static_cast<uint32_t>(static_cast<uint8_t>(s[o])) |
               (static_cast<uint32_t>(static_cast<uint8_t>(s[o + 1])) << 8U) |
               (static_cast<uint32_t>(static_cast<uint8_t>(s[o + 2])) << 16U) |
               (static_cast<uint32_t>(static_cast<uint8_t>(s[o + 3])) << 24U);
    };
    const auto k_Rd64 = [&](const std::string& s, size_t o) -> uint64_t
    {
        return static_cast<uint64_t>(rd32(s, o)) | (static_cast<uint64_t>(rd32(s, o + 4)) << 32U);
    };

    // Validate COFF header, sections, relocations, symbol table, string table, and timestamp==0.
    Require(k_A.m_CoffBytes.size() >= 20, "COFF header size");
    Require(k_Rd16(k_A.m_CoffBytes, 0) == 0x8664U, "COFF machine AMD64");
    const uint16_t k_CoffSecs = k_Rd16(k_A.m_CoffBytes, 2);
    Require(k_CoffSecs == 6, "COFF expected 6 sections (.text, .rdata, .rdata$vtab, .data, .bss, COMDAT)");
    Require(rd32(k_A.m_CoffBytes, 4) == 0U, "COFF TimeDateStamp must be 0");
    const uint32_t k_CoffSymOff = rd32(k_A.m_CoffBytes, 8);
    const uint32_t k_CoffNumSyms = rd32(k_A.m_CoffBytes, 12);
    Require(k_CoffSymOff > 20U + k_CoffSecs * 40U && k_CoffNumSyms >= 10, "COFF symbol table offset & count");
    const size_t k_StrtabOff = k_CoffSymOff + static_cast<size_t>(k_CoffNumSyms) * 18U;
    Require(k_StrtabOff + 4 <= k_A.m_CoffBytes.size(), "COFF string table present");
    Require(k_StrtabOff + rd32(k_A.m_CoffBytes, k_StrtabOff) == k_A.m_CoffBytes.size(), "COFF string table exact end");
    // Verify COMDAT section flag on section 5 (.text$comdat_fn)
    const uint32_t k_ComdatFlags = rd32(k_A.m_CoffBytes, 20U + 5U * 40U + 36U);
    Require((k_ComdatFlags & 0x00001000U) != 0, "COFF COMDAT section flag set");

    // Validate ELF64 header, section headers, .rodata vs .data.rel.ro (SHF_WRITE),
    // R_X86_64_REX_GOTPCRELX, SHT_GROUP, SHT_RELA, .note.GNU-stack, .symtab.
    Require(k_A.m_ElfBytes.size() >= 64, "ELF64 header size");
    Require(k_A.m_ElfBytes[0] == 0x7F && k_A.m_ElfBytes[1] == 'E' && k_A.m_ElfBytes[2] == 'L' &&
                k_A.m_ElfBytes[3] == 'F',
            "ELF64 magic");
    Require(static_cast<uint8_t>(k_A.m_ElfBytes[4]) == 2U, "ELFCLASS64");
    Require(static_cast<uint8_t>(k_A.m_ElfBytes[5]) == 1U, "ELFDATA2LSB");
    Require(k_Rd16(k_A.m_ElfBytes, 16) == 1U, "ET_REL");
    Require(k_Rd16(k_A.m_ElfBytes, 18) == 62U, "EM_X86_64");
    const uint64_t k_Shoff = k_Rd64(k_A.m_ElfBytes, 40);
    const uint16_t k_Shnum = k_Rd16(k_A.m_ElfBytes, 60);
    const uint16_t k_Shstrndx = k_Rd16(k_A.m_ElfBytes, 62);
    Require(k_Shnum >= 11 && k_Shstrndx < k_Shnum, "ELF64 section count & shstrndx");
    Require(k_Shoff + static_cast<uint64_t>(k_Shnum) * 64U == k_A.m_ElfBytes.size(), "ELF64 section headers exact end");
    const size_t k_ShstrHdr = static_cast<size_t>(k_Shoff) + static_cast<size_t>(k_Shstrndx) * 64U;
    const uint64_t k_ShstrOff = k_Rd64(k_A.m_ElfBytes, k_ShstrHdr + 24);
    const uint64_t k_ShstrSz = k_Rd64(k_A.m_ElfBytes, k_ShstrHdr + 32);
    const auto k_SecName = [&](uint32_t nameOff) -> std::string
    {
        if (nameOff >= k_ShstrSz)
        {
            return {};
        }
        std::string out;
        for (auto k = static_cast<size_t>(k_ShstrOff + nameOff);
             k < static_cast<size_t>(k_ShstrOff + k_ShstrSz) && k_A.m_ElfBytes[k] != '\0'; ++k)
        {
            out.push_back(k_A.m_ElfBytes[k]);
        }
        return out;
    };
    bool sawGroup = false;
    bool sawSymtab = false;
    bool sawRela = false;
    bool sawRodata = false;
    bool sawRelro = false;
    bool sawGotpcrelx = false;
    bool sawEhFrame = false;
    bool sawRelaEhFrame = false;
    uint32_t comdatRelaIdx = 0;
    std::vector<uint32_t> groupMembers;
    for (uint16_t i = 0; i < k_Shnum; ++i)
    {
        const size_t k_Off = static_cast<size_t>(k_Shoff) + static_cast<size_t>(i) * 64U;
        const std::string k_Nm = k_SecName(rd32(k_A.m_ElfBytes, k_Off + 0));
        const uint32_t k_Shtype = rd32(k_A.m_ElfBytes, k_Off + 4);
        const uint64_t k_Shflags = k_Rd64(k_A.m_ElfBytes, k_Off + 8);
        const uint64_t k_Foff = k_Rd64(k_A.m_ElfBytes, k_Off + 24);
        const uint64_t k_Fsz = k_Rd64(k_A.m_ElfBytes, k_Off + 32);
        if (k_Nm == ".rodata")
        {
            sawRodata = true;
            Require((k_Shflags & 0x3U) == 0x2U, "ELF64 .rodata must be SHF_ALLOC without SHF_WRITE");
        }
        else if (k_Nm == ".data.rel.ro.vtab")
        {
            sawRelro = true;
            Require((k_Shflags & 0x3U) == 0x3U,
                    "ELF64 relocated RData must map to .data.rel.ro.* with SHF_ALLOC|SHF_WRITE");
        }
        else if (k_Nm == ".eh_frame")
        {
            sawEhFrame = true;
            Require(k_Shtype == 1U && (k_Shflags & 0x2U) == 0x2U && k_Fsz >= 24 + 32,
                    "ELF64 .eh_frame must have CIE (24B) + FDEs (32B each)");
            Require(rd32(k_A.m_ElfBytes, static_cast<size_t>(k_Foff)) == 20U &&
                        rd32(k_A.m_ElfBytes, static_cast<size_t>(k_Foff + 4)) == 0U,
                    "ELF64 .eh_frame CIE header valid");
        }
        else if (k_Nm == ".rela.eh_frame")
        {
            sawRelaEhFrame = true;
            Require(k_Shtype == 4U && k_Fsz >= 48U, "ELF64 .rela.eh_frame has FDE relocations");
            for (uint64_t p = 0; p + 24 <= k_Fsz; p += 24)
            {
                const auto k_Rtype =
                    static_cast<uint32_t>(k_Rd64(k_A.m_ElfBytes, static_cast<size_t>(k_Foff + p + 8)) & 0xFFFFFFFFULL);
                Require(k_Rtype == 2U, "ELF64 .rela.eh_frame entries must be R_X86_64_PC32");
            }
        }
        else if (k_Nm == ".rela.text.comdat_fn")
        {
            comdatRelaIdx = i;
            Require((k_Shflags & 0x200U) != 0, "ELF64 COMDAT .rela section must have SHF_GROUP");
        }
        if (k_Shtype == 17U)
        {
            sawGroup = true;
            for (uint64_t p = 4; p + 4 <= k_Fsz; p += 4)
            {
                groupMembers.push_back(rd32(k_A.m_ElfBytes, static_cast<size_t>(k_Foff + p)));
            }
        }
        else if (k_Shtype == 2U)
        {
            sawSymtab = true;
            const uint32_t k_FirstGlobal = rd32(k_A.m_ElfBytes, k_Off + 44);
            Require(k_FirstGlobal >= 1, "ELF64 .symtab sh_info >= 1");
        }
        else if (k_Shtype == 4U)
        {
            sawRela = true;
            for (uint64_t p = 0; p + 24 <= k_Fsz; p += 24)
            {
                const auto k_Rtype =
                    static_cast<uint32_t>(k_Rd64(k_A.m_ElfBytes, static_cast<size_t>(k_Foff + p + 8)) & 0xFFFFFFFFULL);
                if (k_Rtype == 42U)
                { // R_X86_64_REX_GOTPCRELX
                    sawGotpcrelx = true;
                }
            }
        }
    }
    Require(sawGroup && sawSymtab && sawRela, "ELF64 has SHT_GROUP, SHT_SYMTAB, SHT_RELA");
    Require(sawRodata && sawRelro && sawGotpcrelx,
            "ELF64 has .rodata (RO), .data.rel.ro.vtab (SHF_WRITE), and R_X86_64_REX_GOTPCRELX");
    Require(sawEhFrame && sawRelaEhFrame, "ELF64 has .eh_frame and .rela.eh_frame");
    Require(comdatRelaIdx != 0 &&
                std::find(groupMembers.begin(), groupMembers.end(), comdatRelaIdx) != groupMembers.end(),
            "ELF64 COMDAT .rela.text.comdat_fn is a member of SHT_GROUP");

    // Validate ELF64 PIC visibility policy via FastX64Sink: default-visibility defined symbol
    // (`ext_def_g`) uses R_X86_64_REX_GOTPCRELX (42), while local defined symbol (`loc_def_g`)
    // uses R_X86_64_PC32 (2).
    Require(k_A.m_PicVisElf == k_B.m_PicVisElf && k_A.m_PicVisElf.size() >= 64, "PIC visibility ELF64 deterministic");
    {
        const auto& elf = k_A.m_PicVisElf;
        const uint64_t k_PShoff = k_Rd64(elf, 40);
        const uint16_t k_PShnum = k_Rd16(elf, 60);
        const uint16_t k_PShstrndx = k_Rd16(elf, 62);
        const size_t k_PShstrHdr = static_cast<size_t>(k_PShoff) + static_cast<size_t>(k_PShstrndx) * 64U;
        const uint64_t k_PShstrOff = k_Rd64(elf, k_PShstrHdr + 24);
        const uint64_t k_PShstrSz = k_Rd64(elf, k_PShstrHdr + 32);
        const auto k_PStr = [&](uint64_t tblOff, uint64_t tblSz, uint32_t idx) -> std::string
        {
            if (idx >= tblSz)
            {
                return {};
            }
            std::string out;
            for (auto k = static_cast<size_t>(tblOff + idx); k < static_cast<size_t>(tblOff + tblSz) && elf[k] != '\0';
                 ++k)
            {
                out.push_back(elf[k]);
            }
            return out;
        };
        uint64_t symOff = 0;
        uint64_t symSz = 0;
        uint64_t strOff = 0;
        uint64_t strSz = 0;
        uint64_t relaOff = 0;
        uint64_t relaSz = 0;
        for (uint16_t i = 0; i < k_PShnum; ++i)
        {
            const size_t k_O = static_cast<size_t>(k_PShoff) + static_cast<size_t>(i) * 64U;
            const std::string k_Nm = k_PStr(k_PShstrOff, k_PShstrSz, rd32(elf, k_O));
            if (k_Nm == ".symtab")
            {
                symOff = k_Rd64(elf, k_O + 24);
                symSz = k_Rd64(elf, k_O + 32);
            }
            else if (k_Nm == ".strtab")
            {
                strOff = k_Rd64(elf, k_O + 24);
                strSz = k_Rd64(elf, k_O + 32);
            }
            else if (k_Nm == ".rela.text" || k_Nm == ".rela.text.pic_vis_fn")
            {
                relaOff = k_Rd64(elf, k_O + 24);
                relaSz = k_Rd64(elf, k_O + 32);
            }
        }
        Require(symSz > 0 && strSz > 0 && relaSz >= 48, "PIC vis ELF64 tables present");
        bool sawExtGot = false;
        bool sawLocPc32 = false;
        for (uint64_t p = 0; p + 24 <= relaSz; p += 24)
        {
            const uint64_t k_Rinfo = k_Rd64(elf, static_cast<size_t>(relaOff + p + 8));
            const auto k_Sidx = static_cast<uint32_t>(k_Rinfo >> 32U);
            const auto k_Rtype = static_cast<uint32_t>(k_Rinfo & 0xFFFFFFFFULL);
            Require(static_cast<uint64_t>(k_Sidx) * 24U + 24U <= symSz, "PIC vis sym index in range");
            const uint32_t k_StName = rd32(elf, static_cast<size_t>(symOff + static_cast<uint64_t>(k_Sidx) * 24U));
            const std::string k_Sname = k_PStr(strOff, strSz, k_StName);
            if (k_Sname == "ext_def_g")
            {
                Require(k_Rtype == 42U, "default-visibility defined symbol must use R_X86_64_REX_GOTPCRELX");
                sawExtGot = true;
            }
            else if (k_Sname == "loc_def_g")
            {
                Require(k_Rtype == 2U, "local defined symbol must use R_X86_64_PC32");
                sawLocPc32 = true;
            }
        }
        Require(sawExtGot && sawLocPc32, "PIC vis ELF64 verified ext_def_g=GOTPCRELX and loc_def_g=PC32");
    }

    // Validate multi-PHI swap-cycle staging and Win64 .xdata 12-byte UNWIND_INFO (RBP/RDI/RSI).
    Require(k_A.m_PhiSwapStaged && k_B.m_PhiSwapStaged, "PHI swap cycle staged temp slot");
    Require(k_A.m_PhiSwapCoff == k_B.m_PhiSwapCoff && k_A.m_PhiSwapElf == k_B.m_PhiSwapElf,
            "PHI swap cycle COFF/ELF64 deterministic");
    Require(k_A.m_PhiSwapCoff.size() >= 20 && k_A.m_PhiSwapElf.size() >= 64, "PHI swap cycle objects non-empty");
    const uint16_t k_PhiCoffSecs = k_Rd16(k_A.m_PhiSwapCoff, 2);
    bool sawXdata12 = false;
    for (uint16_t s = 0; s < k_PhiCoffSecs; ++s)
    {
        const size_t k_Sh = 20U + static_cast<size_t>(s) * 40U;
        if (std::string_view(k_A.m_PhiSwapCoff.data() + k_Sh, 6) == ".xdata")
        {
            const uint32_t k_Sz = rd32(k_A.m_PhiSwapCoff, k_Sh + 16);
            const uint32_t k_Ptr = rd32(k_A.m_PhiSwapCoff, k_Sh + 20);
            Require(k_Sz == 12 && k_Ptr + 12 <= k_A.m_PhiSwapCoff.size(), "Win64 .xdata 12-byte UNWIND_INFO");
            Require(static_cast<uint8_t>(k_A.m_PhiSwapCoff[k_Ptr + 0]) == 0x01U &&
                        static_cast<uint8_t>(k_A.m_PhiSwapCoff[k_Ptr + 1]) == 0x06U &&
                        static_cast<uint8_t>(k_A.m_PhiSwapCoff[k_Ptr + 2]) == 0x04U &&
                        static_cast<uint8_t>(k_A.m_PhiSwapCoff[k_Ptr + 3]) == 0x05U,
                    "Win64 UNWIND_INFO header (prolog=6, codes=4, frame=RBP)");
            sawXdata12 = true;
        }
    }
    Require(sawXdata12, "Win64 .xdata UNWIND_INFO present in COFF function object");

    // Validate Phase 6A native --debug=lines emission (CodeView .debug$S/.debug$T + DWARF v4).
    Require(k_A.m_DebugLinesCoff == k_B.m_DebugLinesCoff && k_A.m_DebugLinesCoff.size() >= 20,
            "COFF --debug=lines object must be deterministic");
    Require(k_A.m_DebugLinesElf == k_B.m_DebugLinesElf && k_A.m_DebugLinesElf.size() >= 64,
            "ELF64 --debug=lines object must be deterministic");
    {
        const auto& coff = k_A.m_DebugLinesCoff;
        const uint16_t k_Nsec = k_Rd16(coff, 2);
        bool sawDebugT = false;
        bool sawDebugS = false;
        bool sawAssocDebugS = false;
        bool hasF1 = false;
        bool hasF2 = false;
        bool hasF3 = false;
        bool hasF4 = false;
        for (uint16_t s = 0; s < k_Nsec; ++s)
        {
            const size_t k_Sh = 20U + static_cast<size_t>(s) * 40U;
            const std::string_view k_Nm(coff.data() + k_Sh, 8);
            const uint32_t k_RawSz = rd32(coff, k_Sh + 16);
            const uint32_t k_RawPtr = rd32(coff, k_Sh + 20);
            const uint32_t k_Flags = rd32(coff, k_Sh + 36);
            if (k_Nm == ".debug$T")
            {
                Require(k_RawSz >= 8 && k_RawPtr + k_RawSz <= coff.size(), "COFF .debug$T valid");
                Require(rd32(coff, k_RawPtr) == 4U, "COFF .debug$T CV_SIGNATURE_C13 = 4");
                Require((k_Flags & 0x02000000U) != 0, "COFF .debug$T is DISCARDABLE");
                sawDebugT = true;
            }
            else if (k_Nm == ".debug$S")
            {
                Require(k_RawSz >= 16 && k_RawPtr + k_RawSz <= coff.size(), "COFF .debug$S valid");
                Require(rd32(coff, k_RawPtr) == 4U, "COFF .debug$S CV_SIGNATURE_C13 = 4");
                Require((k_Flags & 0x02000000U) != 0, "COFF .debug$S is DISCARDABLE");
                // Walk CodeView subsections across primary + associative `.debug$S` sections:
                // together they carry Symbols (0xF1), Lines (0xF2), StringTable (0xF3), and
                // FileChecksums (0xF4).
                uint32_t pos = 4;
                while (pos + 8 <= k_RawSz)
                {
                    const uint32_t k_Stype = rd32(coff, k_RawPtr + pos);
                    const uint32_t k_Slen = rd32(coff, k_RawPtr + pos + 4);
                    pos += 8;
                    Require(pos + k_Slen <= k_RawSz, "COFF .debug$S subsection in bounds");
                    if (k_Stype == 0xF1U)
                    {
                        hasF1 = true;
                    }
                    else if (k_Stype == 0xF2U)
                    {
                        hasF2 = true;
                    }
                    else if (k_Stype == 0xF3U)
                    {
                        hasF3 = true;
                    }
                    else if (k_Stype == 0xF4U)
                    {
                        hasF4 = true;
                    }
                    pos = (pos + k_Slen + 3U) & ~3U;
                }
                if ((k_Flags & 0x00001000U) != 0)
                {
                    sawAssocDebugS = true;
                }
                sawDebugS = true;
            }
        }
        Require(sawDebugT && sawDebugS && sawAssocDebugS,
                "COFF --debug=lines has .debug$T, primary .debug$S, and associative COMDAT .debug$S");
        Require(hasF1 && hasF2 && hasF3 && hasF4, "COFF .debug$S has Symbols, Lines, StringTable, FileChecksums");
    }
    {
        const auto& elf = k_A.m_DebugLinesElf;
        const uint64_t k_DShoff = k_Rd64(elf, 40);
        const uint16_t k_DShnum = k_Rd16(elf, 60);
        const uint16_t k_DShstrndx = k_Rd16(elf, 62);
        const size_t k_DShstrHdr = static_cast<size_t>(k_DShoff) + static_cast<size_t>(k_DShstrndx) * 64U;
        const uint64_t k_DShstrOff = k_Rd64(elf, k_DShstrHdr + 24);
        const uint64_t k_DShstrSz = k_Rd64(elf, k_DShstrHdr + 32);
        const auto k_DSecName = [&](uint32_t idx) -> std::string
        {
            if (idx >= k_DShstrSz)
            {
                return {};
            }
            std::string out;
            for (auto k = static_cast<size_t>(k_DShstrOff + idx);
                 k < static_cast<size_t>(k_DShstrOff + k_DShstrSz) && elf[k] != '\0'; ++k)
            {
                out.push_back(elf[k]);
            }
            return out;
        };
        bool sawLine = false;
        bool sawRelaLine = false;
        bool sawInfo = false;
        bool sawAbbrev = false;
        bool sawRanges = false;
        for (uint16_t i = 0; i < k_DShnum; ++i)
        {
            const size_t k_O = static_cast<size_t>(k_DShoff) + static_cast<size_t>(i) * 64U;
            const std::string k_Nm = k_DSecName(rd32(elf, k_O));
            const uint32_t k_Shtype = rd32(elf, k_O + 4);
            const uint64_t k_Shflags = k_Rd64(elf, k_O + 8);
            const uint64_t k_Foff = k_Rd64(elf, k_O + 24);
            const uint64_t k_Fsz = k_Rd64(elf, k_O + 32);
            if (k_Nm == ".debug_line")
            {
                Require(k_Shtype == 1U && k_Shflags == 0 && k_Fsz >= 10, "ELF64 .debug_line valid");
                Require(k_Rd16(elf, static_cast<size_t>(k_Foff + 4)) == 4U, "ELF64 .debug_line DWARF version 4");
                sawLine = true;
            }
            else if (k_Nm == ".rela.debug_line")
            {
                Require(k_Shtype == 4U && k_Fsz >= 24, "ELF64 .rela.debug_line has reloc");
                sawRelaLine = true;
            }
            else if (k_Nm == ".debug_info")
            {
                Require(k_Shtype == 1U && k_Shflags == 0 && k_Fsz >= 11, "ELF64 .debug_info valid");
                Require(k_Rd16(elf, static_cast<size_t>(k_Foff + 4)) == 4U, "ELF64 .debug_info DWARF version 4");
                sawInfo = true;
            }
            else if (k_Nm == ".debug_abbrev")
            {
                Require(k_Shtype == 1U && k_Shflags == 0 && k_Fsz > 0, "ELF64 .debug_abbrev valid");
                sawAbbrev = true;
            }
            else if (k_Nm == ".debug_ranges")
            {
                Require(k_Shtype == 1U && k_Shflags == 0 && k_Fsz >= 32, "ELF64 .debug_ranges valid");
                sawRanges = true;
            }
        }
        Require(sawLine && sawRelaLine && sawInfo && sawAbbrev && sawRanges,
                "ELF64 --debug=lines has DWARF v4 .debug_line/.debug_info/.debug_abbrev/.debug_ranges");
    }

    // Validate COFF BigObj (> 65279 sections) and ELF64 extended sections (>= 0xFF00 / SHN_XINDEX).
    {
        const auto& bo = k_A.m_BigobjCoff;
        Require(bo.size() >= 56 && k_Rd16(bo, 0) == 0x0000U && k_Rd16(bo, 2) == 0xFFFFU && k_Rd16(bo, 4) == 2U &&
                    k_Rd16(bo, 6) == 0x8664U,
                "BigObj header magic/version/machine valid");
        const uint32_t k_Nsec = rd32(bo, 44);
        const uint32_t k_SymOff = rd32(bo, 48);
        const uint32_t k_Nsym = rd32(bo, 52);
        Require(k_Nsec == 66000U && k_SymOff >= 56U + k_Nsec * 40U && k_Nsym >= k_Nsec * 2U,
                "BigObj 32-bit section & symbol table bounds valid");
        const size_t k_LastAssocAux = static_cast<size_t>(k_SymOff) + static_cast<size_t>(k_Nsec * 2U - 1U) * 20U;
        Require(k_LastAssocAux + 20U <= bo.size(), "BigObj last aux entry in bounds");
        const uint16_t k_LoAssoc = k_Rd16(bo, k_LastAssocAux + 12U);
        const uint16_t k_HiAssoc = k_Rd16(bo, k_LastAssocAux + 16U);
        const uint32_t k_AssocSec = (static_cast<uint32_t>(k_HiAssoc) << 16U) | k_LoAssoc;
        Require(k_AssocSec == 65999U && static_cast<uint8_t>(bo[k_LastAssocAux + 14U]) == 5U,
                "BigObj associative section HighNumber preserved above 65535");
        const size_t k_BigStrOff = static_cast<size_t>(k_SymOff) + static_cast<size_t>(k_Nsym) * 20U;
        Require(k_BigStrOff + 4U <= bo.size() && k_BigStrOff + rd32(bo, k_BigStrOff) == bo.size(),
                "BigObj string table exact end");
    }
    {
        const auto& ex = k_A.m_ElfXindex;
        Require(ex.size() >= 64U && k_Rd16(ex, 60) == 0U && k_Rd16(ex, 62) == 0xFFFFU,
                "ELF64 extended section header uses e_shnum=0 and e_shstrndx=SHN_XINDEX");
        const uint64_t k_ExShoff = k_Rd64(ex, 40);
        Require(k_ExShoff + 64U <= ex.size(), "ELF64 section 0 in bounds");
        const uint64_t k_RealShnum = k_Rd64(ex, static_cast<size_t>(k_ExShoff) + 32U);
        const uint32_t k_RealShstrndx = rd32(ex, static_cast<size_t>(k_ExShoff) + 40U);
        Require(k_RealShnum >= 65400U && k_RealShstrndx == k_RealShnum - 1U &&
                    k_ExShoff + k_RealShnum * 64ULL == ex.size(),
                "ELF64 section 0 sh_size/sh_link match full header table");
        bool sawShndx = false;
        uint64_t symtabOffEx = 0;
        uint64_t symtabSzEx = 0;
        uint64_t shndxOffEx = 0;
        uint64_t shndxSzEx = 0;
        for (uint64_t i = 0; i < k_RealShnum; ++i)
        {
            const auto k_Sh = static_cast<size_t>(k_ExShoff + i * 64ULL);
            const uint32_t k_Shtype = rd32(ex, k_Sh + 4ULL);
            if (k_Shtype == 2U)
            { // SHT_SYMTAB
                symtabOffEx = k_Rd64(ex, k_Sh + 24ULL);
                symtabSzEx = k_Rd64(ex, k_Sh + 32ULL);
            }
            else if (k_Shtype == 18U)
            { // SHT_SYMTAB_SHNDX
                sawShndx = true;
                shndxOffEx = k_Rd64(ex, k_Sh + 24ULL);
                shndxSzEx = k_Rd64(ex, k_Sh + 32ULL);
            }
        }
        Require(sawShndx && symtabSzEx > 0 && shndxSzEx * 6ULL == symtabSzEx,
                "ELF64 >= 0xFF00 emits matching SHT_SYMTAB_SHNDX");
        const uint64_t k_NExSyms = symtabSzEx / 24ULL;
        bool sawZeroShndx = false;
        bool sawHighShndx = false;
        for (uint64_t s = 0; s < k_NExSyms; ++s)
        {
            const uint16_t k_StShndx = k_Rd16(ex, static_cast<size_t>(symtabOffEx + s * 24ULL + 6ULL));
            const uint32_t k_ExtIdx = rd32(ex, static_cast<size_t>(shndxOffEx + s * 4ULL));
            if (k_StShndx == 0xFFFFU)
            {
                Require(k_ExtIdx >= 0xFF00U && k_ExtIdx < k_RealShnum,
                        "ELF64 SHN_XINDEX symbol must carry valid >= 0xFF00 index");
                sawHighShndx = true;
            }
            else
            {
                Require(k_ExtIdx == 0U, "ELF64 SHT_SYMTAB_SHNDX must be 0 when st_shndx != SHN_XINDEX");
                sawZeroShndx = true;
            }
        }
        Require(sawZeroShndx && sawHighShndx,
                "ELF64 SHT_SYMTAB_SHNDX covers both low (0) and extended (>= 0xFF00) symbols");
    }

    std::printf("ok fast_x64 objects (coff=%zu bytes, elf64=%zu bytes, phi_swap_coff=%zu, "
                "dbg_coff=%zu, dbg_elf=%zu)\n",
                k_A.m_CoffBytes.size(), k_A.m_ElfBytes.size(), k_A.m_PhiSwapCoff.size(), k_A.m_DebugLinesCoff.size(),
                k_A.m_DebugLinesElf.size());
    return 0;
}

auto StdSnapshotTests(const Fs::path& scratch) -> int
{
    Fs::remove_all(scratch);
    Fs::create_directories(scratch);
    const Digest k_Secret = HashBytes("std-snapshot-unit-test-secret");
    const Fs::path k_FakeStd = scratch / "std_root";
    Fs::create_directories(k_FakeStd / "std");
    const Fs::path k_UnitFile = k_FakeStd / "std" / "sample.agni";
    const std::string k_SrcText = "module std::sample;\npub fn add(a: i32, b: i32): i32 { return a + b; }\n"
                                  "ref struct S<ref T: Copy> { x: T; }\n"
                                  "fn keep<ref T: Copy>(s: &S<T>): &S<T> { return s; }\n"
                                  "fn wrap<ref T: Copy>(s: &S<T>) { let t = keep(s); }\n"
                                  "struct Handle<T> { val: T; }\n"
                                  "fn store<R>(v: R) { let h = Handle<R> { val: move v }; }\n"
                                  "fn relay<U>(v: U) { store<U>(move v); }\n"
                                  "struct Packet<T> { value: T?; }\n"
                                  "fn reserve<R>() { let p = Packet<R> { value: null }; }\n";
    WriteBytes(k_UnitFile, k_SrcText);
    const Fs::path k_CanonStd = Fs::canonical(k_FakeStd);
    const Fs::path k_CanonFile = Fs::canonical(k_UnitFile);

    // Build a real checked Program containing a user root unit (index 0) and a shipped_std unit
    // (`std.sample`, index 1).
    const Fs::path k_MainFile = scratch / "main.agni";
    const std::string k_MainText = "module main;\nfn main(): i32 { return 0; }\n";
    WriteBytes(k_MainFile, k_MainText);
    const Fs::path k_CanonMain = Fs::canonical(k_MainFile);

    Program prog;
    {
        auto rootU = std::make_unique<Unit>();
        rootU->m_Storage = std::make_unique<Source>(Source{k_CanonMain.string(), k_MainText, {}});
        rootU->m_Source = rootU->m_Storage.get();
        const auto k_RootToks = Lex(*rootU->m_Source);
        rootU->m_Module = Parse(*rootU->m_Source, k_RootToks);
        rootU->m_Module.m_Name = "main";
        rootU->m_ShippedStd = false;
        prog.m_Units.push_back(std::move(rootU));
    }
    {
        auto stdU = std::make_unique<Unit>();
        stdU->m_Storage = std::make_unique<Source>(Source{k_CanonFile.string(), k_SrcText, {}});
        stdU->m_Source = stdU->m_Storage.get();
        const auto k_Tokens = Lex(*stdU->m_Source);
        stdU->m_Module = Parse(*stdU->m_Source, k_Tokens);
        stdU->m_Module.m_Name = "std.sample";
        stdU->m_ShippedStd = true;
        stdU->m_Origin.m_ReadStat = QueryFileStat(k_CanonFile);
        prog.m_Units.push_back(std::move(stdU));
    }
    prog.m_Order.push_back(1);
    prog.m_Order.push_back(0);
    Check(prog, false);
    uint64_t borrowWork = 0;
    CheckBorrows(prog, borrowWork);

    const Digest k_CtxDigest = StdSnapshotContextDigest("test-std-summary-ctx-v1", k_CanonStd);
    const auto k_BytesA = SerializeStdSnapshot(k_Secret, k_CtxDigest, prog, k_CanonStd);
    const auto k_BytesB = SerializeStdSnapshot(k_Secret, k_CtxDigest, prog, k_CanonStd);
    if (!k_BytesA.has_value() || !k_BytesB.has_value())
    {
        Fail("std-snapshot: serialize failed");
    }
    const auto& bytesA = *k_BytesA;
    const auto& bytesB = *k_BytesB;
    Require(bytesA.size() >= k_StdSnapshotHeaderBytes, "std-snapshot: serialized too small");
    // 1. Round-trip determinism (note stored_at_ns may differ only across wall-clock tick; compare
    //    decoded index + manifest_digest + decoded source/module + verify identical size).
    Require(bytesA.size() == bytesB.size(), "std-snapshot: serialized size non-deterministic");
    const auto k_SnapA = ParseStdSnapshot(k_Secret, k_CtxDigest, bytesA);
    const auto k_SnapB = ParseStdSnapshot(k_Secret, k_CtxDigest, bytesB);
    if (!k_SnapA.has_value() || !k_SnapB.has_value())
    {
        Fail("std-snapshot: parse valid snapshot failed");
    }
    const auto& snapA = *k_SnapA;
    const auto& snapB = *k_SnapB;
    Require(snapA.m_Units.size() == 1 && snapB.m_Units.size() == 1, "std-snapshot: expected 1 unit");
    Require(DigestEqual(snapA.m_ManifestDigest, snapB.m_ManifestDigest),
            "std-snapshot: manifest_digest non-deterministic");
    Require(snapA.FindRelPath("std/sample.agni") == std::optional<size_t>{0}, "std-snapshot: find_rel_path mismatch");
    Require(snapA.FindModule("std.sample") == std::optional<size_t>{0}, "std-snapshot: find_module mismatch");
    {
        Source outSrc;
        Module outMod;
        std::vector<Span> outInactive;
        StdSnapshotUnitFixups outFixups;
        Require(snapA.DecodeUnit(0, k_CanonFile, outSrc, outMod, outInactive, outFixups),
                "std-snapshot: decode_unit failed");
        Require(outSrc.m_Text == k_SrcText, "std-snapshot: decoded source text mismatch");
        Require(outMod.m_Name == "std.sample" && outMod.m_Functions.size() == 6 &&
                    outMod.m_Functions[0].m_Name == "add",
                "std-snapshot: decoded module AST mismatch");
        for (const size_t k_I : {1U, 2U})
        {
            const auto& params = outMod.m_Functions[k_I].m_Generics;
            Require(params.size() == 1 && params[0].m_RequiresSharedBorrows,
                    "std-snapshot: lost shared borrow requirement");
        }
        for (const size_t k_I : {3U, 4U, 5U})
        {
            const auto& params = outMod.m_Functions[k_I].m_Generics;
            const auto k_Kind = k_I == 5 ? ValueRequirement::Kind::OptionalPayload : ValueRequirement::Kind::Field;
            const auto k_Offset = k_SrcText.find(k_I == 5 ? "value: T?;" : "val: T;");
            Require(params.size() == 1 && params[0].m_RequiresValue && params[0].m_RequiresValue->m_Kind == k_Kind &&
                        params[0].m_RequiresValue->m_Span.m_Start == k_Offset,
                    "std-snapshot: lost value requirement or field location");
            Require(std::ranges::any_of(outFixups.m_ValueRequirements,
                                        [&](const auto& ref)
                                        {
                                            return ref.m_Requirement == params[0].m_RequiresValue &&
                                                   ref.m_Unit.m_ModuleName == "std.sample";
                                        }),
                    "std-snapshot: missing value requirement unit reference");
        }
    }

    // 2. Wrong context digest & wrong secret rejected.
    const Digest k_WrongCtx = HashBytes("wrong-context");
    Require(!ParseStdSnapshot(k_Secret, k_WrongCtx, bytesA).has_value(), "std-snapshot: wrong context digest accepted");
    const Digest k_WrongSecret = HashBytes("wrong-secret");
    Require(!ParseStdSnapshot(k_WrongSecret, k_CtxDigest, bytesA).has_value(), "std-snapshot: wrong secret accepted");

    // 3. Every single-byte flip across the entire 48-byte header (magic, version, flags, MAC).
    for (size_t i = 0; i < k_StdSnapshotHeaderBytes; ++i)
    {
        std::string flipped = bytesA;
        flipped[i] = static_cast<char>(static_cast<unsigned char>(flipped[i]) ^ 0x01u);
        Require(!ParseStdSnapshot(k_Secret, k_CtxDigest, std::move(flipped)).has_value(),
                "std-snapshot: header single-byte flip accepted at offset " + std::to_string(i));
    }
    // Payload byte flip also rejected by MAC.
    {
        std::string flipped = bytesA;
        flipped.back() = static_cast<char>(static_cast<unsigned char>(flipped.back()) ^ 0x80u);
        Require(!ParseStdSnapshot(k_Secret, k_CtxDigest, std::move(flipped)).has_value(),
                "std-snapshot: payload byte flip accepted");
    }

    // 4. Truncation at every header boundary (0..48) and mid-payload lengths.
    for (size_t len = 0; len <= k_StdSnapshotHeaderBytes; ++len)
    {
        Require(!ParseStdSnapshot(k_Secret, k_CtxDigest, bytesA.substr(0, len)).has_value(),
                "std-snapshot: truncated header accepted at len " + std::to_string(len));
    }
    for (const size_t k_Len : {k_StdSnapshotHeaderBytes + 1, bytesA.size() / 2, bytesA.size() - 1})
    {
        Require(!ParseStdSnapshot(k_Secret, k_CtxDigest, bytesA.substr(0, k_Len)).has_value(),
                "std-snapshot: truncated payload accepted at len " + std::to_string(k_Len));
    }

    // Helper to sign a forged payload with the real secret MAC (tests parser bounds BEFORE
    // reserve).
    const auto k_SignForged = [&](const std::string& payload) -> std::string
    {
        std::string out(k_StdSnapshotHeaderBytes, '\0');
        std::memcpy(out.data(), k_StdSnapshotMagic, sizeof(k_StdSnapshotMagic));
        const auto k_PutU32 = [&](size_t off, uint32_t v)
        {
            out[off + 0] = static_cast<char>(v & 0xFFu);
            out[off + 1] = static_cast<char>((v >> 8u) & 0xFFu);
            out[off + 2] = static_cast<char>((v >> 16u) & 0xFFu);
            out[off + 3] = static_cast<char>((v >> 24u) & 0xFFu);
        };
        k_PutU32(8, k_StdSnapshotVersion);
        k_PutU32(12, 0);
        out.append(payload);
        Hasher h(k_Secret);
        h.Update("agni-std-agnimod-mac-1\n")
            .Update(std::string_view(out.data(), 16))
            .Update(std::string_view(out.data() + k_StdSnapshotHeaderBytes, payload.size()));
        const Digest k_Mac = h.GetDigest();
        std::memcpy(out.data() + 16, k_Mac.data(), k_HashSize);
        return out;
    };
    const auto k_AppendU32 = [](std::string& dst, uint32_t v)
    {
        dst.push_back(static_cast<char>(v & 0xFFu));
        dst.push_back(static_cast<char>((v >> 8u) & 0xFFu));
        dst.push_back(static_cast<char>((v >> 16u) & 0xFFu));
        dst.push_back(static_cast<char>((v >> 24u) & 0xFFu));
    };
    auto appendVaru = [](std::string& dst, uint64_t v)
    {
        do
        {
            auto byte = static_cast<uint8_t>(v & 0x7Fu);
            v >>= 7u;
            if (v != 0)
            {
                byte = static_cast<uint8_t>(byte | 0x80u);
            }
            dst.push_back(static_cast<char>(byte));
        } while (v != 0);
    };

    // 5. Forged oversized vector/unit counts BEFORE .reserve(...) (even with valid MAC!).
    //    Counts & raw_str lengths use LEB128 `varu` matching `BinWriter::varu`.
    {
        std::string payload;
        payload.append(DigestToBytes(k_CtxDigest));
        payload.append(k_HashSize, '\0');                                      // manifest_digest
        k_AppendU32(payload, static_cast<uint32_t>(k_StdSnapshotHeaderBytes)); // prog_offset
        k_AppendU32(payload, 0);                                               // prog_size
        appendVaru(payload, 0xFFFFFFFFu); // forged huge unit_count (> kStdSnapshotMaxUnits)
        Require(!ParseStdSnapshot(k_Secret, k_CtxDigest, k_SignForged(payload)).has_value(),
                "std-snapshot: forged 0xFFFFFFFF unit_count accepted");
    }
    {
        std::string payload;
        payload.append(DigestToBytes(k_CtxDigest));
        payload.append(k_HashSize, '\0');
        k_AppendU32(payload, static_cast<uint32_t>(k_StdSnapshotHeaderBytes));
        k_AppendU32(payload, 0);
        appendVaru(payload, k_StdSnapshotMaxUnits + 10); // > max_units
        Require(!ParseStdSnapshot(k_Secret, k_CtxDigest, k_SignForged(payload)).has_value(),
                "std-snapshot: unit_count > max_units accepted");
    }
    {
        // unit_count <= max_units (500) but exceeds remaining() / 32 on a tiny payload.
        std::string payload;
        payload.append(DigestToBytes(k_CtxDigest));
        payload.append(k_HashSize, '\0');
        k_AppendU32(payload, static_cast<uint32_t>(k_StdSnapshotHeaderBytes));
        k_AppendU32(payload, 0);
        appendVaru(payload, 500);
        payload.append(64, '\0');
        Require(!ParseStdSnapshot(k_Secret, k_CtxDigest, k_SignForged(payload)).has_value(),
                "std-snapshot: unit_count > remaining()/32 accepted");
    }
    {
        // Forged 1 unit whose dep_modules count is 0x7FFFFFFF (valid MAC, tiny payload).
        std::string payload;
        payload.append(DigestToBytes(k_CtxDigest));
        payload.append(k_HashSize, '\0');
        k_AppendU32(payload, static_cast<uint32_t>(k_StdSnapshotHeaderBytes));
        k_AppendU32(payload, 0);
        appendVaru(payload, 1); // unit_count = 1
        const auto k_AppendRawStr = [&](std::string_view s)
        {
            appendVaru(payload, s.size());
            payload.append(s);
        };
        k_AppendRawStr("std.sample");
        k_AppendRawStr("std/sample.agni");
        k_AppendRawStr("");
        payload.append(k_HashSize, '\0');    // source_blake3
        payload.append(size_t{7} * 8, '\0'); // 6 stat fields + stored_at_ns
        appendVaru(payload, 0x7FFFFFFFu);    // forged huge dep_count
        Require(!ParseStdSnapshot(k_Secret, k_CtxDigest, k_SignForged(payload)).has_value(),
                "std-snapshot: forged huge dep_count accepted");
    }

    // 6. Oversized > 64 MiB cap (both parser max_bytes and StdlibCache::load_snapshot on >64 MiB).
    Require(!ParseStdSnapshot(k_Secret, k_CtxDigest, bytesA, bytesA.size() - 1).has_value(),
            "std-snapshot: payload > max_bytes accepted");
    const Fs::path k_CacheRoot = scratch / "std-cache";
    const StdlibCache k_Cache(k_CacheRoot, k_Secret);
    Require(k_Cache.Enabled(), "std-snapshot: StdlibCache expected enabled");
    const Digest k_CtxKeyOver = StdlibCache::SummaryContextKey(k_Secret, "oversize-ctx");
    {
        const Fs::path k_OverPath = k_Cache.SnapshotPath(k_CtxKeyOver);
        Fs::create_directories(k_OverPath.parent_path());
        std::ofstream out(k_OverPath, static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::binary) |
                                                                      static_cast<unsigned>(std::ios::trunc)));
        Require(static_cast<bool>(out), "std-snapshot: failed to create >64 MiB test file");
        const std::string k_Chunk(size_t{1} << 20U, '\0');
        for (size_t mb = 0; mb < 64; ++mb)
        {
            out.write(k_Chunk.data(), static_cast<std::streamsize>(k_Chunk.size()));
        }
        out.put('X'); // 64 MiB + 1 byte
        out.close();
        Require(!k_Cache.LoadSnapshot(k_CtxKeyOver, k_CtxDigest).has_value(),
                "std-snapshot: >64 MiB file accepted by StdlibCache::load_snapshot");
        Fs::remove(k_OverPath);
    }

    // 7. StdlibCache::publish_snapshot + load_snapshot round-trip + LRU GC eviction of snapshot/.
    const Digest k_CtxKeyOld = StdlibCache::SummaryContextKey(k_Secret, "ctx-old");
    const Digest k_CtxKeyNew = StdlibCache::SummaryContextKey(k_Secret, "ctx-new");
    k_Cache.PublishSnapshot(k_CtxKeyOld, k_CtxDigest, prog, k_CanonStd);
    k_Cache.PublishSnapshot(k_CtxKeyNew, k_CtxDigest, prog, k_CanonStd);
    const Fs::path k_PathOld = k_Cache.SnapshotPath(k_CtxKeyOld);
    const Fs::path k_PathNew = k_Cache.SnapshotPath(k_CtxKeyNew);
    Require(Fs::exists(k_PathOld) && Fs::exists(k_PathNew),
            "std-snapshot: publish_snapshot did not write .agnimod files");
    Require(k_Cache.LoadSnapshot(k_CtxKeyOld, k_CtxDigest).has_value(),
            "std-snapshot: load_snapshot failed on published file");
    const uint64_t k_OneSize = Fs::file_size(k_PathNew);
    // Backdate path_old by 2 hours so LRU GC evicts it when budget fits only 1 file.
    Fs::last_write_time(k_PathOld, Fs::last_write_time(k_PathNew) - std::chrono::hours(2));
    k_Cache.TrimToBudget(k_OneSize + 64);
    Require(!Fs::exists(k_PathOld) && Fs::exists(k_PathNew),
            "std-snapshot: LRU GC did not evict older .agnimod while retaining newer");

    // 8 (M1). Atomic all-or-nothing hydration cancellation on partial/unhydrated dependency:
    // if unit 1 is decoded from snapshot but imports unhydrated unit 2, hydration MUST cancel
    // EVERY unit (returning 0) and leave `alias_result_positions` / `type_name_bytes_full` at 0.
    {
        Program partialProg;
        partialProg.m_SnapshotHydration = std::make_shared<StdSnapshotHydration>();
        // unit 0: root
        auto u0 = std::make_unique<Unit>();
        u0->m_Storage = std::make_unique<Source>(Source{k_CanonMain.string(), k_MainText, {}});
        u0->m_Source = u0->m_Storage.get();
        u0->m_Module.m_Name = "main";
        u0->m_ShippedStd = false;
        // unit 1: decoded from snapshot, imports unit 2
        auto u1 = std::make_unique<Unit>();
        u1->m_Storage = std::make_unique<Source>();
        u1->m_Source = u1->m_Storage.get();
        std::vector<Span> inactive;
        StdSnapshotUnitFixups fx1;
        Require(snapA.DecodeUnit(0, k_CanonFile, *u1->m_Source, u1->m_Module, inactive, fx1),
                "std-snapshot: decode_unit for M1 partial test failed");
        u1->m_ShippedStd = true;
        u1->m_SnapshotHydrated = true;
        u1->m_Imports["dep"] = 2;
        // unit 2: unhydrated stdlib dependency (e.g. missing from snapshot or stale on disk)
        auto u2 = std::make_unique<Unit>();
        u2->m_Storage = std::make_unique<Source>(Source{"std/dep.agni", "module std::dep;\n", {}});
        u2->m_Source = u2->m_Storage.get();
        u2->m_Module.m_Name = "std.dep";
        u2->m_ShippedStd = true;
        u2->m_SnapshotHydrated = false;

        partialProg.m_Units.push_back(std::move(u0));
        partialProg.m_Units.push_back(std::move(u1));
        partialProg.m_Units.push_back(std::move(u2));
        partialProg.m_Order = {2, 1, 0};
        partialProg.m_SnapshotHydration->m_UnitFixups.resize(3);
        partialProg.m_SnapshotHydration->m_UnitFixups[1] = std::move(fx1);

        const size_t k_Hydrated = HydrateStdSnapshotProgram(partialProg, snapA);
        Require(k_Hydrated == 0, "std-snapshot: partial/unhydrated dep MUST cancel all hydration atomically");
        Require(!partialProg.m_Units[0]->m_SnapshotHydrated && !partialProg.m_Units[1]->m_SnapshotHydrated &&
                    !partialProg.m_Units[2]->m_SnapshotHydrated,
                "std-snapshot: atomic abort must clear snapshot_hydrated on every unit");
        Require(partialProg.m_AliasResultPositions == 0 && partialProg.m_TypeNameBytesFull == 0,
                "std-snapshot: atomic abort must not mutate budget counters");
    }

    std::printf("ok std-snapshot (size=%zu bytes, header_flips=48, "
                "truncations+forged_counts+64MiB+lru_gc+atomic_abort)\n",
                bytesA.size());
    return 0;
}

// G5.0: std units with `async fn`s (std::task, std::net::async_tcp) round-trip through
// std.agnimod: the transformed bodies, the operation types (frame slots) and the polls. Every new
// field is bounded at the reader: corrupt frames, oversized state counts and truncated unit
// blobs are rejected (hydration falls back), never crash; an older format version is refused.
auto StdSnapshotAsyncTests(const Fs::path& scratch) -> int
{
    Fs::remove_all(scratch);
    Fs::create_directories(scratch);
    const Digest k_Secret = HashBytes("std-snapshot-async-unit-test-secret");
    std::error_code ec;
    const Fs::path k_StdRoot = Fs::weakly_canonical(Fs::path(AGNI_STDLIB_DIR), ec);
    Require(!ec && Fs::is_directory(k_StdRoot), "std-snapshot-async: no stdlib directory");
    const Fs::path k_MainFile = scratch / "main.agni";
    const std::string k_MainText = "module main;\nimport std::task;\nimport std::net::async_tcp;\n"
                                   "import std::ops;\n"
                                   "fn literal_lengths(): usize { return \"a\".byte_len() + "
                                   "c\"ab\".len() + w\"abc\".len(); }\n"
                                   "async fn twice(x: i32): i32 { return x * 2; }\n"
                                   "fn main(): i32 { return task::block_on(twice(21)); }\n";
    WriteBytes(k_MainFile, k_MainText);
    const Fs::path k_CanonMain = Fs::canonical(k_MainFile);
    // A fresh load of `main.agni`, hydrating std from `snap` when given (the driver's flow).
    // The Program keeps a pointer to the target: it must outlive every load.
    const auto k_Target = HostTarget();
    std::vector<std::unique_ptr<Source>> entries;
    auto load = [&](const StdSnapshot* snap)
    {
        entries.push_back(std::make_unique<Source>(Source{k_CanonMain.string(), k_MainText, {}}));
        Source& entry = *entries.back();
        const auto k_Tokens = Lex(entry);
        auto module = Parse(entry, k_Tokens);
        return LoadProgram(entry, std::move(module), scratch, nullptr, BuildConfig{&k_Target}, nullptr, snap);
    };
    const auto k_CheckAll = [&](Program& p)
    {
        Check(p, true);
        // A hydrated role must point into this Program, just like a fresh declaration.
        Require(p.LangEnum(LangItem::Poll) == p.m_Enumerations->at(LangItemSpec(LangItem::Poll).m_Path) &&
                    p.LangStruct(LangItem::Context) == p.m_Structures->at(LangItemSpec(LangItem::Context).m_Path),
                "std-snapshot-async: task roles lost their declaration identity");
        bool sawBuiltin = false;
        for (const auto& unit : p.m_Units)
        {
            for (const auto& f : unit->m_Module.m_Functions)
            {
                if (f.m_Builtin)
                {
                    sawBuiltin = true;
                    Require(p.BuiltinFamily(f) != BuiltinFamily::None,
                            "std-snapshot-async: unbound builtin " + f.m_Name);
                    Function twin;
                    twin.m_Name = f.m_Name;
                    twin.m_Builtin = true;
                    twin.m_BuiltinSlot = f.m_BuiltinSlot;
                    Require(p.BuiltinFamily(twin) == BuiltinFamily::None,
                            "std-snapshot-async: copied slot granted builtin identity");
                }
            }
        }
        Require(sawBuiltin, "std-snapshot-async: expected shipped builtin declarations");
        for (const auto k_Id : {LangItem::StringView, LangItem::CStr, LangItem::WStr})
        {
            const auto& spec = LangItemSpec(k_Id);
            Type bare{spec.m_Path};
            Require(!bare.StringView() && !bare.CString(), "literal roles: unresolved path conferred a role");
            bare.m_Traits = std::make_shared<TypeTraits>();
            Require(!bare.StringView() && !bare.CString(), "literal roles: unrelated traits conferred a role");
            const auto* declaration = p.LangStruct(k_Id);
            Require(declaration && declaration->m_Type.LiteralRole() == spec.m_Literal &&
                        declaration->m_Type.StringView() == (k_Id == LangItem::StringView) &&
                        declaration->m_Type.CString() == (k_Id != LangItem::StringView),
                    "literal roles: declaration lost its role");
        }
        uint64_t work = 0;
        CheckBorrows(p, work);
        AsyncTransform(p);
        for (const auto& u : p.m_Units)
        {
            Require(u->m_Source->m_Diagnostics.empty(),
                    "std-snapshot-async: diagnostics in " + u->m_Module.m_Name + ": " +
                        (u->m_Source->m_Diagnostics.empty() ? std::string() : u->m_Source->m_Diagnostics[0].m_Message));
        }
    };
    Program prog = load(nullptr);
    k_CheckAll(prog);
    const Digest k_Ctx = StdSnapshotContextDigest("test-std-async-ctx-v1", k_StdRoot);
    {
        // Give Reverse<T: Eq> two different conditional specializations for this round
        // trip only. Inspect the hydrated table before checking can rebuild it.
        const auto k_ReverseEq = [](Program& p) -> Program::ConformanceHeads&
        {
            for (auto& [k_Key, heads] : p.m_ConformanceConditions)
            {
                if (k_Key.second == "std.ops.Reverse" && k_Key.first->m_Name == "Eq")
                {
                    for (const auto& [k_Unused, k_Conditions] : heads)
                    {
                        (void)k_Unused;
                        Require(k_Conditions.size() == 1 && k_Conditions[0].size() == 1 &&
                                    k_Conditions[0][0].m_Iface == k_Key.first,
                                "std-snapshot: missing Reverse equality bound");
                    }
                    return heads;
                }
            }
            Fail("std-snapshot: missing Reverse conformance");
        };
        auto& heads = k_ReverseEq(prog);
        Require(heads.size() == 1, "std-snapshot: expected one Reverse head");
        const auto k_Original = heads.begin()->first;
        const auto* eq = prog.LangInterface(LangItem::Eq);
        const auto* owner = prog.m_ConformanceHomes.at({eq, "std.ops.Reverse", k_Original});
        const auto k_Extra = std::tuple{eq, std::string("std.ops.Reverse"), std::string("i32,")};
        auto& arguments = heads.at(k_Original)[0][0].m_Arguments;
        Require(arguments.empty(), "std-snapshot: expected default Eq operand");
        const auto& context = prog.LangStruct(LangItem::Context)->m_Type;
        arguments.push_back(context);
        heads["i32,"] = {{{eq, {Type{"i32"}}}}};
        prog.m_ConformanceHomes.emplace(k_Extra, owner);
        const auto k_Typed = SerializeStdSnapshot(k_Secret, k_Ctx, prog, k_StdRoot);
        prog.m_ConformanceHomes.erase(k_Extra);
        heads.erase("i32,");
        arguments.clear();
        if (!k_Typed.has_value())
        {
            Fail("std-snapshot: typed head refused");
        }
        const auto k_Decoded = ParseStdSnapshot(k_Secret, k_Ctx, *k_Typed);
        if (!k_Decoded.has_value())
        {
            Fail("std-snapshot: typed head failed to parse");
        }
        auto restored = load(&*k_Decoded);
        Require(HydrateStdSnapshotProgram(restored, *k_Decoded) > 0, "std-snapshot: typed head failed to hydrate");
        const auto& loaded = k_ReverseEq(restored);
        Require(loaded.size() == 2 && loaded.at(k_Original)[0][0].m_Arguments == std::vector<Type>{context} &&
                    loaded.at("i32,")[0][0].m_Arguments == std::vector<Type>{Type{"i32"}},
                "std-snapshot: specialization lost its equality operand");
    }
    const auto k_Bytes = SerializeStdSnapshot(k_Secret, k_Ctx, prog, k_StdRoot);
    // Before G5.0 any std unit with an async fn refused the whole snapshot.
    if (!k_Bytes.has_value())
    {
        Fail("std-snapshot-async: std with async fns refused std.agnimod");
    }
    const auto& bytes = *k_Bytes;
    const auto k_Snap = ParseStdSnapshot(k_Secret, k_Ctx, bytes);
    if (!k_Snap.has_value())
    {
        Fail("std-snapshot-async: parse failed");
    }
    const auto& snap = *k_Snap;
    const auto k_TcpIdx = snap.FindModule("std.net.async_tcp");
    if (!k_TcpIdx.has_value())
    {
        Fail("std-snapshot-async: std.net.async_tcp not in std.agnimod");
    }
    const size_t k_TcpIdxVal = *k_TcpIdx;
    const auto& tcpEntry = snap.m_Units[k_TcpIdxVal];
    const Fs::path k_TcpPath = k_StdRoot / Fs::path(tcpEntry.m_RelPath);
    {
        Source src;
        Module mod;
        std::vector<Span> inactive;
        StdSnapshotUnitFixups fx;
        Require(snap.DecodeUnit(k_TcpIdxVal, k_TcpPath, src, mod, inactive, fx),
                "std-snapshot-async: decode async_tcp failed");
        Require(!fx.m_AsyncFns.empty(), "std-snapshot-async: no async fn carried");
        for (const auto& a : fx.m_AsyncFns)
        {
            Require(a.m_Fn && a.m_Fn->m_AsyncFunction && a.m_Poll && a.m_Poll->m_Parameters.size() == 2 &&
                        !a.m_Op.m_EnvName.empty(),
                    "std-snapshot-async: async fn decoded without its op / poll");
        }
    }

    // 1. Warm load: hydrates, links every std async fn to its op + poll, and checks clean.
    {
        Program warm = load(&snap);
        const size_t k_Hydrated = HydrateStdSnapshotProgram(warm, snap);
        Require(k_Hydrated > 0, "std-snapshot-async: warm load did not hydrate");
        size_t linked = 0;
        for (const auto& u : warm.m_Units)
        {
            if (!u->m_SnapshotHydrated)
            {
                continue;
            }
            for (const auto& f : u->m_Module.m_Functions)
            {
                if (!f.m_AsyncFunction)
                {
                    continue;
                }
                Require(f.m_AsyncOp && f.m_AsyncPoll && f.m_AsyncPoll->m_AsyncBody == &f &&
                            f.m_AsyncOp->m_AsyncFn == &f,
                        "std-snapshot-async: hydrated async fn not linked: " + f.m_Name);
                Require(!f.m_Generics.empty() || !f.m_AsyncOp->m_AsyncSlots.empty(),
                        "std-snapshot-async: hydrated frame has no slots: " + f.m_Name);
                ++linked;
            }
        }
        Require(linked > 0, "std-snapshot-async: no hydrated async fn");
        // The checker's signature-phase fixpoint re-settles every instance present when it
        // runs. Cold, operation instances are made later (in bodies); warm, std.agnimod brings
        // them in first, so the fixpoint must keep their noncopyable + cleanup overrides.
        size_t earlyOps = 0;
        for (const auto& s : warm.m_StructureInstances)
        {
            earlyOps += s->m_InstanceOf && s->m_InstanceOf->m_AsyncFn ? 1 : 0;
        }
        Require(earlyOps > 0, "std-snapshot-async: no operation instance before the fixpoint");
        k_CheckAll(warm);
        // Every struct / enum present in both builds settles to the same traits.
        const auto k_TraitsOf = [](const Program& p)
        {
            std::map<std::string, std::string> out;
            const auto k_Add = [&](const std::string& name, const Type& type, bool ref)
            {
                const TypeTraits* t = type.m_Traits.get();
                if (!t)
                {
                    return;
                }
                std::string bits;
                for (const bool k_B :
                     {t->m_Copyable, t->m_Cleanup, t->m_Destructor, t->m_Enumeration, t->m_Results, t->m_Parametric,
                      t->m_NeverDrops, t->m_InteriorRoot, t->m_Interior, t->m_Borrows, t->m_MutableBorrows,
                      t->m_LoanDrop, t->m_LinearRoot, t->m_Linear, t->m_ReleasedLinear, ref})
                {
                    bits += k_B ? '1' : '0';
                }
                out[name] = bits;
            };
            const auto k_AddStruct = [&](const Structure& s)
            {
                k_Add(s.m_Type.m_Name.Str(), s.m_Type, s.m_RefStruct);
            };
            const auto k_AddEnum = [&](const Enumeration& e)
            {
                k_Add(e.m_Type.m_Name.Str(), e.m_Type, e.m_RefEnum);
            };
            for (const auto& [k_Unused, k_S] : *p.m_Structures)
            {
                (void)k_Unused;
                k_AddStruct(*k_S);
            }
            for (const auto& [k_Unused, k_E] : *p.m_Enumerations)
            {
                (void)k_Unused;
                k_AddEnum(*k_E);
            }
            for (const auto* v : {&p.m_StructureInstances, &p.m_ClosureEnvironments, &p.m_TupleStructures})
            {
                for (const auto& s : *v)
                {
                    k_AddStruct(*s);
                }
            }
            for (const auto& e : p.m_EnumerationInstances)
            {
                k_AddEnum(*e);
            }
            return out;
        };
        const auto k_ColdTraits = k_TraitsOf(prog);
        const auto k_WarmTraits = k_TraitsOf(warm);
        size_t compared = 0;
        for (const auto& [k_Name, k_Bits] : k_WarmTraits)
        {
            const auto k_It = k_ColdTraits.find(k_Name);
            if (k_It == k_ColdTraits.end())
            {
                continue;
            }
            if (k_It->second != k_Bits)
            {
                std::string message = "std-snapshot-async: traits of ";
                message += k_Name;
                message += " differ cold ";
                message += k_It->second;
                message += " / warm ";
                message += k_Bits;
                Require(false, message);
            }
            ++compared;
        }
        Require(compared > 100, "std-snapshot-async: too few types compared cold / warm");
    }

    // 2. Corrupt frames (valid MAC: the writer emits what the in-memory op holds): the reader's
    //    bounds reject each, so hydration falls back (0 units) instead of lowering garbage.
    Structure* op = nullptr;
    const Function* opFn = nullptr;    // op's async fn
    const Function* otherFn = nullptr; // another async fn of the unit
    Function* plainFn = nullptr;       // a non-async fn of the unit
    Module* tcpModule = nullptr;
    for (const auto& u : prog.m_Units)
    {
        if (u->m_Module.m_Name != "std.net.async_tcp")
        {
            continue;
        }
        tcpModule = &u->m_Module;
        for (auto& f : u->m_Module.m_Functions)
        {
            if (!op && f.m_AsyncFunction && f.m_Generics.empty() && f.m_AsyncOp && !f.m_AsyncOp->m_AsyncSlots.empty())
            {
                op = f.m_AsyncOp;
                opFn = &f;
            }
            else if (!otherFn && f.m_AsyncFunction)
            {
                otherFn = &f;
            }
            else if (!plainFn && !f.m_AsyncFunction && !f.m_AsyncBody)
            {
                plainFn = &f;
            }
        }
    }
    Require(op && opFn && otherFn && plainFn && tcpModule && !tcpModule->m_Structures.empty(),
            "std-snapshot-async: no concrete std async op / sibling fns");
    // `unit_decodes`: false when the corruption sits in the unit blob itself (DecodeUnit
    // refuses it); program-table corruption only shows at hydrate.
    const auto k_ExpectRejected = [&](const char* what, bool unitDecodes = true)
    {
        // The writer emits the frame as held, so the bound under test is the reader's.
        const auto k_Bad = SerializeStdSnapshot(k_Secret, k_Ctx, prog, k_StdRoot);
        Require(k_Bad.has_value(), std::string("std-snapshot-async: writer refused: ") + what);
        const auto k_BadSnap = ParseStdSnapshot(k_Secret, k_Ctx, *k_Bad);
        Require(k_BadSnap.has_value(), std::string("std-snapshot-async: parse failed: ") + what);
        {
            Source src;
            Module mod;
            std::vector<Span> inactive;
            StdSnapshotUnitFixups fx;
            const auto k_Idx = k_BadSnap->FindModule("std.net.async_tcp");
            Require(k_Idx && k_BadSnap->DecodeUnit(*k_Idx, k_TcpPath, src, mod, inactive, fx) == unitDecodes,
                    std::string("std-snapshot-async: unit decode unexpected: ") + what);
        }
        Program p = load(&*k_BadSnap);
        Require(HydrateStdSnapshotProgram(p, *k_BadSnap) == 0,
                std::string("std-snapshot-async: corrupt frame hydrated: ") + what);
    };
    {
        const auto k_Saved = op->m_AsyncSlots[0];
        op->m_AsyncSlots[0].m_Value = op->m_Fields.size(); // one past the last field
        k_ExpectRejected("slot value out of range");
        op->m_AsyncSlots[0] = k_Saved;
        op->m_AsyncSlots[0].m_Flag = op->m_Fields.size() + 7;
        k_ExpectRejected("slot flag out of range");
        op->m_AsyncSlots[0] = k_Saved;
        const size_t k_SavedStates = op->m_AsyncStates;
        op->m_AsyncStates = (size_t{1} << 20U) + 1; // > the reader's per-count cap
        k_ExpectRejected("oversized async_states");
        op->m_AsyncStates = k_SavedStates;
        // Many more slots than fields: each must still name a field.
        op->m_AsyncSlots.resize(op->m_AsyncSlots.size() + 4096, k_Saved);
        op->m_AsyncSlots.back().m_Value = op->m_Fields.size() + 4096;
        k_ExpectRejected("oversized slot list");
        op->m_AsyncSlots.resize(op->m_AsyncSlots.size() - 4096);
        // N6 frame shape: a laid-out frame starts with its `$state`; a drop flag is a bool.
        const std::string k_SavedState = op->m_Fields[0].m_Name;
        op->m_Fields[0].m_Name = "$not_state";
        k_ExpectRejected("frame without $state first");
        op->m_Fields[0].m_Name = k_SavedState;
        op->m_AsyncSlots[0].m_Flag = 0;
        k_ExpectRejected("$state as a drop flag");
        size_t notBool = 1;
        while (notBool < op->m_Fields.size() && op->m_Fields[notBool].m_Type.m_Form == Type::Form::Named &&
               op->m_Fields[notBool].m_Type.m_Name == "bool")
        {
            ++notBool;
        }
        Require(notBool < op->m_Fields.size(), "std-snapshot-async: frame has only bool fields");
        op->m_AsyncSlots[0].m_Flag = notBool;
        k_ExpectRejected("drop flag not a bool");
        op->m_AsyncSlots[0] = k_Saved;
    }
    // Linkage refusals (review S4): every pairing the hydrate links must agree both ways.
    {
        const Function* savedFn = op->m_AsyncFn;
        op->m_AsyncFn = otherFn; // op_fn's operation type claims another async fn
        k_ExpectRejected("op names another async fn");
        op->m_AsyncFn = opFn->m_AsyncPoll; // a poll ref (kind 3), not a module fn (kind 1)
        k_ExpectRejected("op names a poll");
        op->m_AsyncFn = savedFn;
        Structure& unitStruct = tcpModule->m_Structures[0];
        unitStruct.m_AsyncFn = opFn; // only program-table entries are operation types
        k_ExpectRejected("unit structure names an async fn", false);
        unitStruct.m_AsyncFn = nullptr;
    }
    // Flag bits the writer never emits (poll marked async; retired generator bit 41): build the
    // blob with `panic_hook` (bit 39) set on the target, find its flags varint by diffing with
    // the clean blob, then move the bit to 40 / 41 in place (same varint length).
    const auto k_ExpectFlagRejected = [&](Function& target, uint8_t bitMask, const char* what)
    {
        const bool k_SavedHook = target.m_PanicHook;
        target.m_PanicHook = true;
        const auto k_Marked = SerializeStdSnapshot(k_Secret, k_Ctx, prog, k_StdRoot);
        target.m_PanicHook = k_SavedHook;
        Require(k_Marked.has_value(), std::string("std-snapshot-async: writer refused: ") + what);
        auto msnap = ParseStdSnapshot(k_Secret, k_Ctx, *k_Marked);
        Require(msnap.has_value(), std::string("std-snapshot-async: parse failed: ") + what);
        const auto k_Midx = msnap->FindModule("std.net.async_tcp");
        Require(k_Midx.has_value(), std::string("std-snapshot-async: no unit: ") + what);
        const auto& mu = msnap->m_Units[*k_Midx];
        const std::string_view k_Clean(k_Snap->m_RawBytes.data() + tcpEntry.m_BlobOffset, tcpEntry.m_BlobSize);
        const std::string_view k_Hooked(msnap->m_RawBytes.data() + mu.m_BlobOffset, mu.m_BlobSize);
        size_t at = 0;
        while (at < k_Clean.size() && at < k_Hooked.size() && k_Clean[at] == k_Hooked[at])
        {
            ++at;
        }
        // The flags varint: 6 bytes once bit 39 is set; byte 5 holds bits 35..41.
        Require(at + 5 < k_Hooked.size() && (static_cast<uint8_t>(k_Hooked[at]) & 0x80u) &&
                    (static_cast<uint8_t>(k_Hooked[at + 5]) & 0x90u) == 0x10u,
                std::string("std-snapshot-async: flags varint not found: ") + what);
        const auto k_Decodes = [&](const StdSnapshot& s)
        {
            Source src;
            Module mod;
            std::vector<Span> inactive;
            StdSnapshotUnitFixups fx;
            return s.DecodeUnit(*k_Midx, k_TcpPath, src, mod, inactive, fx);
        };
        Require(k_Decodes(*msnap), std::string("std-snapshot-async: marked blob refused: ") + what);
        char& byte = msnap->m_RawBytes[mu.m_BlobOffset + at + 5];
        byte = static_cast<char>((static_cast<uint8_t>(byte) & ~0x10u) | bitMask);
        Require(!k_Decodes(*msnap), std::string("std-snapshot-async: decoded ") + what);
    };
    k_ExpectFlagRejected(*opFn->m_AsyncPoll, 0x20u, "poll with the async bit");
    k_ExpectFlagRejected(*plainFn, 0x40u, "retired generator bit");
    // A second entry for an already-linked fn (or one not async / without a poll) is refused.
    {
        Function fn;
        fn.m_AsyncFunction = true;
        const size_t k_Polls = prog.m_AsyncPolls.size();
        StdSnapshotUnitFixups::AsyncFnFixup first{&fn, {}, std::make_unique<Function>()};
        StdSnapshotUnitFixups::AsyncFnFixup dup{&fn, {}, std::make_unique<Function>()};
        StdSnapshotUnitFixups::AsyncFnFixup noPoll{&fn, {}, nullptr};
        Function syncFn;
        StdSnapshotUnitFixups::AsyncFnFixup notAsync{&syncFn, {}, std::make_unique<Function>()};
        Require(AttachStdAsyncPoll(prog, first), "std-snapshot-async: first attach refused");
        Require(!AttachStdAsyncPoll(prog, dup), "std-snapshot-async: duplicate poll attached");
        Require(!AttachStdAsyncPoll(prog, noPoll), "std-snapshot-async: missing poll attached");
        Require(!AttachStdAsyncPoll(prog, notAsync), "std-snapshot-async: poll attached to a sync fn");
        prog.m_AsyncPolls.resize(k_Polls);
    }
    // The restored program publishes a hydrating snapshot again (the corruptions were undone).
    {
        const auto k_Again = SerializeStdSnapshot(k_Secret, k_Ctx, prog, k_StdRoot);
        if (!k_Again.has_value())
        {
            Fail("std-snapshot-async: restored program refused");
        }
        const auto k_AgainSnap = ParseStdSnapshot(k_Secret, k_Ctx, *k_Again);
        if (!k_AgainSnap.has_value())
        {
            Fail("std-snapshot-async: restored parse failed");
        }
        Program p = load(&*k_AgainSnap);
        Require(HydrateStdSnapshotProgram(p, *k_AgainSnap) > 0,
                "std-snapshot-async: restored program does not hydrate");
    }

    // 3. Truncated async unit blob: every cut is rejected by DecodeUnit (bounded reads).
    {
        StdSnapshot cut = snap;
        const uint32_t k_Full = tcpEntry.m_BlobSize;
        size_t rejected = 0;
        for (uint32_t len = 0; len < k_Full; len += std::max<uint32_t>(1, k_Full / 257))
        {
            cut.m_Units[k_TcpIdxVal].m_BlobSize = len;
            Source src;
            Module mod;
            std::vector<Span> inactive;
            StdSnapshotUnitFixups fx;
            Require(!cut.DecodeUnit(k_TcpIdxVal, k_TcpPath, src, mod, inactive, fx),
                    "std-snapshot-async: truncated blob accepted at " + std::to_string(len));
            ++rejected;
        }
        for (uint32_t back = 1; back <= 64 && back <= k_Full; ++back)
        {
            cut.m_Units[k_TcpIdxVal].m_BlobSize = k_Full - back;
            Source src;
            Module mod;
            std::vector<Span> inactive;
            StdSnapshotUnitFixups fx;
            Require(!cut.DecodeUnit(k_TcpIdxVal, k_TcpPath, src, mod, inactive, fx),
                    "std-snapshot-async: tail-truncated blob accepted at -" + std::to_string(back));
            ++rejected;
        }
        Require(rejected > 64, "std-snapshot-async: truncation sweep too small");
    }

    // 4. Reject older formats even with a valid MAC.
    for (const uint32_t k_V : {3U, 5U, 6U, 10U, 11U, 12U, 13U})
    {
        Require(k_StdSnapshotVersion >= 14, "std-snapshot-async: version not bumped for opaque moves");
        std::string old = bytes;
        for (size_t i = 0; i < 4; ++i)
        {
            old[8 + i] = static_cast<char>((k_V >> (8 * i)) & 0xFFu);
        }
        Hasher h(k_Secret);
        h.Update("agni-std-agnimod-mac-1\n")
            .Update(std::string_view(old.data(), 16))
            .Update(std::string_view(old.data() + k_StdSnapshotHeaderBytes, old.size() - k_StdSnapshotHeaderBytes));
        const Digest k_Mac = h.GetDigest();
        std::memcpy(old.data() + 16, k_Mac.data(), k_HashSize);
        Require(!ParseStdSnapshot(k_Secret, k_Ctx, std::move(old)).has_value(),
                "std-snapshot-async: version " + std::to_string(k_V) + " snapshot accepted");
    }

    std::printf("ok std-snapshot-async (size=%zu bytes, traits_parity, corrupt_frames=7, "
                "linkage=3, flag_bits=2, poll_attach=3, truncations, version_mismatch)\n",
                bytes.size());
    return 0;
}
} // namespace

// NOLINTNEXTLINE(misc-const-correctness) -- standard main signature
auto main(int argc, char** argv) -> int
{
    Require(argc == 3, "usage: agni-hash-tests "
                       "vectors|stream|secret|refused|deep|manifest|workers|pool|jobserver|jobserver-leak|"
                       "jobserver-hold|jobserver-dynamic|stat-index|stdlib-cache|std-snapshot|"
                       "std-snapshot-async|daemon <path>");
    const std::string k_Mode = argv[1];
    const Fs::path k_Path = argv[2];
    if (k_Mode == "vectors")
    {
        return Vectors(k_Path);
    }
    if (k_Mode == "stream")
    {
        return Stream(k_Path);
    }
    if (k_Mode == "secret")
    {
        return Secret(k_Path);
    }
    if (k_Mode == "refused")
    {
        return Refused(k_Path);
    }
    if (k_Mode == "deep")
    {
        return Deep(k_Path);
    }
    if (k_Mode == "manifest")
    {
        return TestManifest(k_Path);
    }
    if (k_Mode == "workers")
    {
        return Workers(k_Path);
    }
    if (k_Mode == "pool")
    {
        return Pool(k_Path);
    }
    if (k_Mode == "jobserver-leak")
    {
        return JobserverLeak(k_Path);
    }
    if (k_Mode == "jobserver")
    {
        return TestJobserver(k_Path);
    }
    if (k_Mode == "jobserver-hold")
    {
        return JobserverHold(k_Path);
    }
    if (k_Mode == "jobserver-dynamic")
    {
        return JobserverDynamic(k_Path);
    }
    if (k_Mode == "stat-index")
    {
        return StatIndexTests(k_Path);
    }
    if (k_Mode == "stdlib-cache")
    {
        return StdlibCacheTests(k_Path);
    }
    if (k_Mode == "std-snapshot")
    {
        return StdSnapshotTests(k_Path);
    }
    if (k_Mode == "std-snapshot-async")
    {
        // Checking + lowering real std needs the driver's deep frontend stack.
        return Agni::RunOnFrontendStack(
            [&]
            {
                return StdSnapshotAsyncTests(k_Path);
            });
    }
    if (k_Mode == "daemon")
    {
        return DaemonTests(k_Path);
    }
    if (k_Mode == "fast-x64")
    {
        return FastX64Tests(k_Path);
    }
    if (k_Mode == "split-surface")
    {
        SplitSurfaceFormat(TestKey(11), k_Path);
        return 0;
    }
    Require(false, "unknown mode " + k_Mode);
    return 1;
}
