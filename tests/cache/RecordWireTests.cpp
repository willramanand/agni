#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "base/Hash.hpp"
#include "cache/Files.hpp"
#include "cache/InputManifest.hpp"
#include "cache/InstanceVerdict.hpp"
#include "cache/KeyFile.hpp"
#include "cache/Manifest.hpp"
#include "cache/PartitionMemo.hpp"
#include "cache/Products.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/StatIndex.hpp"
#include "cache/StdlibFormat.hpp"
#include "cache/SummaryFormat.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "model/BodySummary.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "partition/InstanceVerdict.hpp"
#include "partition/Memo.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep

#include <aclapi.h>
#include <process.h>
#include <sddl.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace
{
template <class Read>
[[nodiscard]]
auto CheckRecord(const char* name, const std::string& bytes, const char* expected, Read read) -> bool
{
    if (Agni::HashHex(bytes) != expected)
    {
        std::fprintf(stderr, "%s\n", name);
        return false;
    }
    if (!read(bytes))
    {
        std::fprintf(stderr, "%s\n", name);
        return false;
    }
    if (read(bytes + "!"))
    {
        std::fprintf(stderr, "%s\n", name);
        return false;
    }
    for (size_t n = 0; n < bytes.size(); ++n)
    {
        if (read(std::string_view(bytes).substr(0, n)))
        {
            std::fprintf(stderr, "%s\n", name);
            return false;
        }
    }
    return true;
}

template <class Read>
[[nodiscard]]
auto CheckOptionalRecord(const char* name, const std::optional<std::string>& bytes, const char* expected, Read read)
    -> bool
{
    if (!bytes)
    {
        std::fprintf(stderr, "%s\n", name);
        return false;
    }
    return CheckRecord(name, *bytes, expected, read);
}

// Updated for snapshot format versions std=28 / pkg=17. Both keys include the strict capability policy.
// Relative roots keep the expected bytes independent of the checkout.
[[nodiscard]]
auto CheckSnapshotKeys() -> bool
{
    const auto k_Standard = Agni::StdSnapshotContextDigest("fixture", "stdlib");
    const auto k_Package = Agni::PackageSnapshotContextDigest("fixture", "pkg", "root");
    if (Agni::ToHex(k_Standard) != "24c56c95fc2ca96fc7e4b35d7bc4a748fdf57e8ca407920edbf2426fe3bdafab" ||
        Agni::ToHex(k_Package) != "7f706812092e880294de2bbf2b3385d6b56fffd0fefda8cd25731a04e108fce7")
    {
        std::fprintf(stderr, "snapshot context bytes\n");
        return false;
    }
    if (k_Standard == Agni::StdSnapshotContextDigest("other", "stdlib") ||
        k_Standard == Agni::StdSnapshotContextDigest("fixture", "other") ||
        k_Package == Agni::PackageSnapshotContextDigest("other", "pkg", "root") ||
        k_Package == Agni::PackageSnapshotContextDigest("fixture", "other", "root") ||
        k_Package == Agni::PackageSnapshotContextDigest("fixture", "pkg", "other"))
    {
        std::fprintf(stderr, "snapshot context invalidation\n");
        return false;
    }
    return true;
}

// Stable records captured at b1b9f931f, before splitting the cache owners.
// Bytes cover the domain/version, field order, lengths and stored digest.
[[nodiscard]]
auto CheckFormats() -> bool
{
    const auto k_Key = Agni::HashBytes("fixture");
    const auto k_Input = Agni::HashBytes("input");
    const auto k_Executable = Agni::HashBytes("output");
    const Agni::Manifest k_Manifest{{{k_Input, k_Executable, 19}}, k_Executable};
    if (!CheckOptionalRecord("manifest", Agni::FormatManifest(k_Key, k_Manifest),
                             "6f705e5dfb1d2ac5b7405665f8cc32d9e72b2b37fa40b1ace15f525186904e53",
                             [&](std::string_view data)
                             {
                                 return Agni::ParseManifest(k_Key, data);
                             }))
    {
        return false;
    }
    if (!CheckRecord("copies", Agni::FormatCopies(k_Key, {{k_Input, {"a", "z"}}}),
                     "572fec271e4463b58079a54315387c6220b136d7552f9fabd0a7aeadf9332213",
                     [&](std::string_view data)
                     {
                         return Agni::ParseCopies(k_Key, data, data.size());
                     }))
    {
        return false;
    }
    Agni::InputManifest inputs;
    inputs.m_Context = k_Input;
    inputs.m_Output = "app";
    inputs.m_CguManifest = k_Input;
    inputs.m_CguCount = 1;
    inputs.m_Executable = k_Executable;
    inputs.m_Files.push_back({"src/main.agni", 19, k_Input});
    if (!CheckOptionalRecord("inputs", Agni::FormatInputManifest(k_Key, inputs, 4096),
                             "a6d84eb5437983edbd5acc42a74295a5917d7cb541ff6bb5717996a28f276fb9",
                             [&](std::string_view data)
                             {
                                 return Agni::ParseInputManifest(k_Key, data, data.size());
                             }))
    {
        return false;
    }
    const Agni::StatIndexEntry k_Entry{"app", {}, k_Input, k_Executable};
    if (!CheckOptionalRecord("stats", Agni::FormatStatIndex(k_Key, {k_Entry}),
                             "0e631ddb019e93d8189fa27470f3a6c4a9f650a9cc64f2d5d676007b04605bfa",
                             [&](std::string_view data)
                             {
                                 return Agni::ParseStatIndex(k_Key, data);
                             }))
    {
        return false;
    }
    Agni::PartitionMemo memo;
    memo.m_SlotKey = k_Input;
    memo.m_ProgramDigest = k_Executable;
    memo.m_UnitInputs.push_back(k_Input);
    memo.m_UnitPlacements.push_back(k_Executable);
    if (!CheckOptionalRecord("partition", Agni::FormatPartitionMemo(k_Key, memo),
                             "d8f1728d06f9c7e6e46c7f96be0f9de079e3b3072fa0bddb4d28c91c0dc62e3a",
                             [&](std::string_view data)
                             {
                                 return Agni::ParsePartitionMemo(k_Key, data);
                             }))
    {
        return false;
    }
    Agni::InstanceVerdictCache verdict;
    verdict.m_SlotKey = k_Input;
    if (!CheckOptionalRecord("verdict", Agni::FormatInstanceVerdictCache(k_Key, verdict),
                             "0d0c24561e675936fde7922be654b8c4de2abfd63b68907812a5dc397a8fff74",
                             [&](std::string_view data)
                             {
                                 return Agni::ParseInstanceVerdictCache(k_Key, data);
                             }))
    {
        return false;
    }
    Agni::SurfaceDepManifest surfaces;
    surfaces.m_SlotKey = k_Input;
    if (!CheckOptionalRecord("surface", Agni::FormatSurfaceDeps(k_Key, surfaces),
                             "9469f123f783a64051f42cc114406ba657bb082a92701eae8b542a6362a7e63c",
                             [&](std::string_view data)
                             {
                                 return Agni::ParseSurfaceDeps(k_Key, data, data.size());
                             }))
    {
        return false;
    }
    Agni::SummaryFile summaries;
    summaries.m_Units.emplace_back();
    if (!CheckRecord("summaries", Agni::FormatSummaries(k_Key, summaries),
                     "6e61fd5291038416ed931a37790b5320a0dcca59225dd5c00b8dd18f7d2cb2f8",
                     [&](std::string_view data)
                     {
                         return Agni::ParseSummaries(k_Key, data, data.size());
                     }))
    {
        return false;
    }

    // Captured after the Phase 4B Agni cache-domain rename.
    if (!CheckRecord("stdlib object metadata", Agni::FormatStdObjectMeta(k_Key, {19, k_Executable}),
                     "a8c767591d9b823b7aae90cce7aaa2b308f7edb32f60e55ca7b1a2cb929822bf",
                     [&](std::string_view data)
                     {
                         return Agni::ParseStdObjectMeta(k_Key, data);
                     }))
    {
        return false;
    }
    return CheckRecord("stdlib callees", Agni::FormatStdCallees(k_Key, {"a", "z"}),
                       "9910ac10936b8b562bc0e114146e1f0a0b518685540488d2f105aaed4fe491ca",
                       [&](std::string_view data)
                       {
                           return Agni::ParseStdCallees(k_Key, data, data.size());
                       });
}

namespace Fs = std::filesystem;

struct TempDirGuard
{
    Fs::path m_Path;
    explicit TempDirGuard(std::string_view tag)
    {
        const auto k_Tick = std::chrono::steady_clock::now().time_since_epoch().count();
#ifdef _WIN32
        const unsigned long k_Pid = static_cast<unsigned long>(_getpid());
#else
        const unsigned long k_Pid = static_cast<unsigned long>(::getpid());
#endif
        std::error_code ec;
        m_Path = Fs::temp_directory_path(ec) /
                 ("agni-cache-wire-" + std::string(tag) + "-" + std::to_string(k_Pid) + "-" + std::to_string(k_Tick));
        Fs::remove_all(m_Path, ec);
        Fs::create_directories(m_Path, ec);
    }
    TempDirGuard(const TempDirGuard&) = delete;
    auto operator=(const TempDirGuard&) -> TempDirGuard& = delete;
    ~TempDirGuard()
    {
        std::error_code ec;
        Fs::remove_all(m_Path, ec);
    }
};

struct CwdGuard
{
    Fs::path m_Old;
    explicit CwdGuard(const Fs::path& next)
    {
        std::error_code ec;
        m_Old = Fs::current_path(ec);
        Fs::current_path(next, ec);
    }
    CwdGuard(const CwdGuard&) = delete;
    auto operator=(const CwdGuard&) -> CwdGuard& = delete;
    ~CwdGuard()
    {
        std::error_code ec;
        Fs::current_path(m_Old, ec);
    }
};

struct SecretEnvGuard
{
    std::optional<std::string> m_Previous;
    explicit SecretEnvGuard(const Fs::path& path)
    {
#ifdef _WIN32
        const DWORD k_Needed = GetEnvironmentVariableA("AGNI_INTERNAL_CACHE_SECRET_FILE", nullptr, 0);
        if (k_Needed > 0)
        {
            std::string buf(k_Needed, '\0');
            const DWORD k_Got = GetEnvironmentVariableA("AGNI_INTERNAL_CACHE_SECRET_FILE", buf.data(), k_Needed);
            if (k_Got > 0 && k_Got < k_Needed)
            {
                m_Previous = buf.substr(0, k_Got);
            }
        }
        (void)_putenv_s("AGNI_INTERNAL_CACHE_SECRET_FILE", path.string().c_str());
#else
        if (const char* old = ::getenv("AGNI_INTERNAL_CACHE_SECRET_FILE"))
        {
            m_Previous = std::string(old);
        }
        (void)::setenv("AGNI_INTERNAL_CACHE_SECRET_FILE", path.c_str(), 1);
#endif
    }
    SecretEnvGuard(const SecretEnvGuard&) = delete;
    auto operator=(const SecretEnvGuard&) -> SecretEnvGuard& = delete;
    ~SecretEnvGuard()
    {
#ifdef _WIN32
        (void)_putenv_s("AGNI_INTERNAL_CACHE_SECRET_FILE", m_Previous ? m_Previous->c_str() : "");
#else
        if (m_Previous)
        {
            (void)::setenv("AGNI_INTERNAL_CACHE_SECRET_FILE", m_Previous->c_str(), 1);
        }
        else
        {
            (void)::unsetenv("AGNI_INTERNAL_CACHE_SECRET_FILE");
        }
#endif
    }
};

auto WriteBinary(const Fs::path& path, std::string_view data) -> bool
{
    std::ofstream out(path, std::ios::binary);
    if (!out)
    {
        return false;
    }
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    out.close();
    return static_cast<bool>(out);
}

auto ReadBinary(const Fs::path& path) -> std::string
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// CR-198: bare relative names enforce the same link policy as parent-qualified paths.
[[nodiscard]]
auto CheckReadRegularCacheFile() -> bool
{
    const TempDirGuard k_Dir("files");
    const Fs::path k_Target = k_Dir.m_Path / "entry.cache";
    if (!WriteBinary(k_Target, "cache-payload"))
    {
        std::fprintf(stderr, "files: write failed\n");
        return false;
    }
    const Fs::path k_Link = k_Dir.m_Path / "link.cache";
    std::error_code linkEc;
    Fs::create_symlink(k_Target, k_Link, linkEc);
    const bool k_HaveLink = !linkEc;
#ifndef _WIN32
    if (!k_HaveLink)
    {
        std::fprintf(stderr, "files: create_symlink failed on POSIX\n");
        return false;
    }
#endif
    {
        const CwdGuard k_Cwd(k_Dir.m_Path);
        const auto k_Bare = Agni::ReadRegularCacheFile("entry.cache", "test", 1024);
        const auto k_Dot = Agni::ReadRegularCacheFile("./entry.cache", "test", 1024);
        const auto k_Abs = Agni::ReadRegularCacheFile(k_Target, "test", 1024);
        if (!k_Bare || !k_Dot || !k_Abs || *k_Bare != "cache-payload" || *k_Dot != *k_Bare || *k_Abs != *k_Bare)
        {
            std::fprintf(stderr, "files: regular file policy mismatch\n");
            return false;
        }
        if (k_HaveLink)
        {
            if (Agni::ReadRegularCacheFile("link.cache", "test", 1024) ||
                Agni::ReadRegularCacheFile("./link.cache", "test", 1024) ||
                Agni::ReadRegularCacheFile(k_Link, "test", 1024))
            {
                std::fprintf(stderr, "files: symlink was accepted\n");
                return false;
            }
        }
    }
    return true;
}

// CR-201: read bound accommodates valid writer output for few entries with many deps.
[[nodiscard]]
auto CheckInstanceVerdictBounds() -> bool
{
    const auto k_Key = Agni::HashBytes("verdict-bound-key");
    if (Agni::InstanceVerdictSizeBound(100) != Agni::k_InstanceVerdictMaxBytes ||
        Agni::InstanceVerdictSizeBound(std::numeric_limits<size_t>::max()) != Agni::k_InstanceVerdictMaxBytes)
    {
        std::fprintf(stderr, "verdict: bound saturation/overflow check failed\n");
        return false;
    }
    Agni::InstanceVerdictCache cache;
    cache.m_SlotKey = Agni::HashBytes("slot");
    cache.m_Entries.reserve(3);
    for (size_t i = 0; i < 3; ++i)
    {
        Agni::InstanceVerdictEntry entry;
        entry.m_InstanceId = "inst_" + std::to_string(i);
        entry.m_Passed = true;
        entry.m_VerdictKey = Agni::HashBytes("vk" + std::to_string(i));
        entry.m_DepKeys.assign(Agni::k_InstanceVerdictDepLimit, Agni::HashBytes("dep"));
        cache.m_Entries.push_back(std::move(entry));
    }
    const auto k_Bytes = Agni::FormatInstanceVerdictCache(k_Key, cache);
    const size_t k_Bound = Agni::InstanceVerdictSizeBound(cache.m_Entries.size());
    if (!k_Bytes || k_Bytes->size() <= (size_t{8} << 20U) + size_t{3} * 1024 || k_Bytes->size() > k_Bound)
    {
        std::fprintf(stderr, "verdict: large valid cache rejected by bound\n");
        return false;
    }
    const auto k_Parsed = Agni::ParseInstanceVerdictCache(k_Key, *k_Bytes, k_Bound);
    if (!k_Parsed || k_Parsed->m_Entries.size() != 3 ||
        k_Parsed->m_Entries[0].m_DepKeys.size() != Agni::k_InstanceVerdictDepLimit)
    {
        std::fprintf(stderr, "verdict: round-trip parse failed\n");
        return false;
    }
    if (Agni::ParseInstanceVerdictCache(k_Key, *k_Bytes, k_Bytes->size() - 1))
    {
        std::fprintf(stderr, "verdict: over-limit parse accepted\n");
        return false;
    }
    const TempDirGuard k_Dir("verdict");
    const Fs::path k_File = k_Dir.m_Path / "slot.iver";
    if (!WriteBinary(k_File, *k_Bytes))
    {
        std::fprintf(stderr, "verdict: write failed\n");
        return false;
    }
    const auto k_Read = Agni::ReadInstanceVerdictCache(k_Key, k_File, k_Bound);
    if (!k_Read || k_Read->m_Entries.size() != 3)
    {
        std::fprintf(stderr, "verdict: ReadInstanceVerdictCache failed\n");
        return false;
    }
    Agni::InstanceVerdictCache overDeps;
    overDeps.m_SlotKey = cache.m_SlotKey;
    overDeps.m_Entries.emplace_back().m_DepKeys.resize(Agni::k_InstanceVerdictDepLimit + 1);
    if (Agni::FormatInstanceVerdictCache(k_Key, overDeps))
    {
        std::fprintf(stderr, "verdict: over-dep-limit cache formatted\n");
        return false;
    }
    return true;
}

// CR-202 & CR-203: exact-length EOF succeeds, oversized fails, symlinks refused.
[[nodiscard]]
auto CheckFileProductDigest() -> bool
{
    const TempDirGuard k_Dir("products");
    const auto k_Secret = Agni::HashBytes("product-secret");
    const Fs::path k_Regular = k_Dir.m_Path / "obj.o";
    const Fs::path k_Empty = k_Dir.m_Path / "empty.o";
    constexpr std::string_view k_Payload = "0123456789abcdef";
    if (!WriteBinary(k_Regular, k_Payload) || !WriteBinary(k_Empty, ""))
    {
        std::fprintf(stderr, "products: write failed\n");
        return false;
    }
    const auto k_Exact = Agni::FileProductDigest(k_Secret, k_Regular, k_Payload.size());
    if (!k_Exact || k_Exact->m_Size != k_Payload.size() ||
        k_Exact->m_Digest != Agni::ProductDigest(k_Secret, k_Payload))
    {
        std::fprintf(stderr, "products: exact-length digest mismatch\n");
        return false;
    }
    if (Agni::FileProductDigest(k_Secret, k_Regular, k_Payload.size() - 1))
    {
        std::fprintf(stderr, "products: oversized file accepted\n");
        return false;
    }
    const auto k_Zero = Agni::FileProductDigest(k_Secret, k_Empty, 0);
    if (!k_Zero || k_Zero->m_Size != 0)
    {
        std::fprintf(stderr, "products: empty file digest failed\n");
        return false;
    }
    const Fs::path k_Link = k_Dir.m_Path / "link.o";
    std::error_code linkEc;
    Fs::create_symlink(k_Regular, k_Link, linkEc);
#ifndef _WIN32
    if (linkEc)
    {
        std::fprintf(stderr, "products: create_symlink failed on POSIX\n");
        return false;
    }
#endif
    if (!linkEc && Agni::FileProductDigest(k_Secret, k_Link, k_Payload.size()))
    {
        std::fprintf(stderr, "products: symlink accepted\n");
        return false;
    }
    return true;
}

// CR-204: oversized duplicate or malformed record in previous does not block fitting entries.
[[nodiscard]]
auto CheckNextCopiesBudget() -> bool
{
    const auto k_Secret = Agni::HashBytes("copies-secret");
    const size_t k_Bound = Agni::CopiesSizeBound(0);
    const auto k_B1 = Agni::HashBytes("base-1");
    const auto k_B2 = Agni::HashBytes("base-2");
    const auto k_B3 = Agni::HashBytes("base-3");
    const auto k_B4 = Agni::HashBytes("base-4");
    const std::vector<Agni::CopyRecord> k_Current = {{k_B1, {"a"}}};
    const std::vector<Agni::CopyRecord> k_Previous = {
        {k_B1, {std::string(k_Bound, 'x')}},
        {k_B3, {std::string(k_Bound, 'z'), "a"}},
        {k_B2, {"b"}},
        {k_B4, {"c"}},
    };
    const auto k_Next = Agni::NextCopies(k_Current, &k_Previous, 0);
    if (!k_Next || k_Next->size() != 3 || (*k_Next)[0].m_Base != k_B1 ||
        (*k_Next)[0].m_Callees != std::vector<std::string>{"a"} || (*k_Next)[1].m_Base != k_B2 ||
        (*k_Next)[2].m_Base != k_B4)
    {
        std::fprintf(stderr, "copies: fitting historical entry dropped\n");
        return false;
    }
    const std::string k_Wire = Agni::FormatCopies(k_Secret, *k_Next);
    if (k_Wire.size() > k_Bound || !Agni::ParseCopies(k_Secret, k_Wire, k_Bound))
    {
        std::fprintf(stderr, "copies: formatted result exceeded bound or failed parse\n");
        return false;
    }
    return true;
}

#ifdef _WIN32
auto CurrentUserSidString() -> std::optional<std::wstring>
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
    {
        return std::nullopt;
    }
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<unsigned char> buffer(size);
    const bool k_Ok = size != 0 && GetTokenInformation(token, TokenUser, buffer.data(), size, &size);
    CloseHandle(token);
    if (!k_Ok || buffer.size() < sizeof(TOKEN_USER))
    {
        return std::nullopt;
    }
    TOKEN_USER user{};
    std::memcpy(&user, buffer.data(), sizeof(user));
    LPWSTR text = nullptr;
    if (user.User.Sid == nullptr || !ConvertSidToStringSidW(user.User.Sid, &text))
    {
        return std::nullopt;
    }
    std::wstring result = text;
    LocalFree(text);
    return result;
}

auto ApplySddl(const Fs::path& file, const std::wstring& sddl, SECURITY_INFORMATION extraFlag) -> bool
{
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr))
    {
        return false;
    }
    const std::unique_ptr<void, decltype(&LocalFree)> k_Guard(sd, &LocalFree);
    BOOL present = FALSE;
    PACL dacl = nullptr;
    BOOL defaulted = FALSE;
    if (!GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted))
    {
        return false;
    }
    std::wstring wide = file.wstring();
    return SetNamedSecurityInfoW(wide.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | extraFlag, nullptr, nullptr,
                                 dacl, nullptr) == ERROR_SUCCESS;
}
#endif

// CR-195, CR-196, CR-197: DACL validation and serialized creation/repair convergence.
[[nodiscard]]
auto CheckKeyFileSecurity() -> bool
{
    const TempDirGuard k_Dir("keyfile");
    const std::string k_Bytes(32, 'K');

    // CR-195: owner-only DACL (Windows) / mode (POSIX) on synthetic key files.
    {
        const Fs::path k_KeyDir = k_Dir.m_Path / "dacl";
        const Fs::path k_KeyPath = k_KeyDir / "cache-key";
        std::error_code ec;
        Fs::create_directories(k_KeyDir, ec);
        if (!WriteBinary(k_KeyPath, k_Bytes))
        {
            std::fprintf(stderr, "keyfile: synthetic write failed\n");
            return false;
        }
        const SecretEnvGuard k_Env(k_KeyPath);
#ifdef _WIN32
        const auto k_Sid = CurrentUserSidString();
        if (!k_Sid)
        {
            std::fprintf(stderr, "keyfile: cannot read current user SID\n");
            return false;
        }
        const std::wstring k_Approved = L"O:" + *k_Sid + L"D:P(A;;FA;;;" + *k_Sid + L")";
        if (!ApplySddl(k_KeyPath, k_Approved, PROTECTED_DACL_SECURITY_INFORMATION))
        {
            std::fprintf(stderr, "keyfile: cannot apply approved SD\n");
            return false;
        }
        const auto k_Ok = Agni::LoadOrCreateCacheSecret();
        if (!k_Ok || std::memcmp(k_Ok->data(), k_Bytes.data(), k_Bytes.size()) != 0)
        {
            std::fprintf(stderr, "keyfile: approved SD rejected\n");
            return false;
        }
        for (const std::wstring& bad : {
                 L"O:" + *k_Sid + L"D:P(A;;FA;;;" + *k_Sid + L")(A;;FR;;;WD)",
                 L"O:" + *k_Sid + L"D:P(A;;FA;;;" + *k_Sid + L")(A;;FA;;;BU)",
             })
        {
            if (!ApplySddl(k_KeyPath, bad, PROTECTED_DACL_SECURITY_INFORMATION))
            {
                std::fprintf(stderr, "keyfile: cannot apply broad SD\n");
                return false;
            }
            if (Agni::LoadOrCreateCacheSecret())
            {
                std::fprintf(stderr, "keyfile: overly broad SD accepted\n");
                return false;
            }
        }
        // Unprotected DACL must fail closed.
        if (!ApplySddl(k_KeyPath, L"O:" + *k_Sid + L"D:(A;;FA;;;" + *k_Sid + L")",
                       UNPROTECTED_DACL_SECURITY_INFORMATION))
        {
            std::fprintf(stderr, "keyfile: cannot apply unprotected SD\n");
            return false;
        }
        if (Agni::LoadOrCreateCacheSecret())
        {
            std::fprintf(stderr, "keyfile: unprotected SD accepted\n");
            return false;
        }
        // NULL DACL must fail closed.
        std::wstring wide = k_KeyPath.wstring();
        if (SetNamedSecurityInfoW(wide.data(), SE_FILE_OBJECT,
                                  DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                  nullptr, nullptr) != ERROR_SUCCESS)
        {
            std::fprintf(stderr, "keyfile: cannot apply null DACL\n");
            return false;
        }
        if (Agni::LoadOrCreateCacheSecret())
        {
            std::fprintf(stderr, "keyfile: null DACL accepted\n");
            return false;
        }
        (void)ApplySddl(k_KeyPath, k_Approved, PROTECTED_DACL_SECURITY_INFORMATION);
#else
        if (::chmod(k_KeyDir.c_str(), 0700U) != 0 || ::chmod(k_KeyPath.c_str(), 0600U) != 0)
        {
            std::fprintf(stderr, "keyfile: chmod failed\n");
            return false;
        }
        const auto k_Ok = Agni::LoadOrCreateCacheSecret();
        if (!k_Ok || std::memcmp(k_Ok->data(), k_Bytes.data(), k_Bytes.size()) != 0)
        {
            std::fprintf(stderr, "keyfile: 0600 key rejected\n");
            return false;
        }
        if (::chmod(k_KeyPath.c_str(), 0644U) != 0 || Agni::LoadOrCreateCacheSecret())
        {
            std::fprintf(stderr, "keyfile: 0644 key accepted\n");
            return false;
        }
#endif
    }

    // CR-196 & CR-197: concurrent creation and concurrent repair must converge on one generation.
    const auto k_CheckRace = [](const Fs::path& keyPath, const char* label) -> bool
    {
        const SecretEnvGuard k_Env(keyPath);
        constexpr size_t k_Threads = 8;
        std::vector<std::optional<Agni::Digest>> results(k_Threads);
        {
            std::vector<std::thread> threads;
            threads.reserve(k_Threads);
            for (size_t i = 0; i < k_Threads; ++i)
            {
                threads.emplace_back(
                    [&, i]
                    {
                        const auto k_Loaded = Agni::LoadOrCreateCacheSecret();
                        if (k_Loaded)
                        {
                            results[i] = *k_Loaded;
                        }
                    });
            }
            for (auto& thread : threads)
            {
                thread.join();
            }
        }
        const std::string k_OnDisk = ReadBinary(keyPath);
        if (k_OnDisk.size() != 32)
        {
            std::fprintf(stderr, "keyfile %s: on-disk key size != 32\n", label);
            return false;
        }
        for (const auto& res : results)
        {
            if (!res || std::memcmp(res->data(), k_OnDisk.data(), 32) != 0)
            {
                std::fprintf(stderr, "keyfile %s: racers diverged\n", label);
                return false;
            }
        }
        size_t entries = 0;
        for (const auto& entry : Fs::directory_iterator(keyPath.parent_path()))
        {
            (void)entry;
            ++entries;
        }
        if (entries != 1)
        {
            std::fprintf(stderr, "keyfile %s: leftover files beside key\n", label);
            return false;
        }
        return true;
    };

    if (!k_CheckRace(k_Dir.m_Path / "race-create" / "cache-key", "create"))
    {
        return false;
    }
    const Fs::path k_RepairKey = k_Dir.m_Path / "race-repair" / "cache-key";
    {
        const SecretEnvGuard k_Env(k_RepairKey);
        if (!Agni::LoadOrCreateCacheSecret())
        {
            std::fprintf(stderr, "keyfile repair setup failed\n");
            return false;
        }
    }
    if (!WriteBinary(k_RepairKey, "short"))
    {
        std::fprintf(stderr, "keyfile repair seed failed\n");
        return false;
    }
    return k_CheckRace(k_RepairKey, "repair");
}
} // namespace

auto main() -> int
{
    if (!CheckFormats() || !CheckSnapshotKeys() || !CheckReadRegularCacheFile() || !CheckInstanceVerdictBounds() ||
        !CheckFileProductDigest() || !CheckNextCopiesBudget() || !CheckKeyFileSecurity())
    {
        return 1;
    }
    const Agni::Program k_Program;
    const auto k_Decoded = Agni::DecodeMemoType(k_Program, "N3:i32");
    if (!k_Decoded || *k_Decoded != Agni::Type{"i32"} || Agni::EncodeMemoType(k_Program, *k_Decoded) != "N3:i32")
    {
        std::fprintf(stderr, "type identity\n");
        return 1;
    }
    for (const char* invalid : {"", "N3:i3", "N3:i32!", "N0:", "N999999999999999999999999:i32"})
    {
        if (Agni::DecodeMemoType(k_Program, invalid))
        {
            std::fprintf(stderr, "invalid type identity accepted\n");
            return 1;
        }
    }
    return 0;
}
