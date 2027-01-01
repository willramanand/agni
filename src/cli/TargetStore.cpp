#include "cli/TargetStore.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "DiagnosticRender.hpp"
#include "Target.hpp"
#include "platform/Environment.hpp"
#include "platform/FileLock.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "target/TargetSdkManifest.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <csignal>
#include <cerrno>
#include <unistd.h>
#endif

namespace Agni::Cli
{
namespace
{
namespace Fs = std::filesystem;
using Agni::Protocol::Json;

constexpr std::size_t k_MaxManifestBytes = std::size_t{8} * 1024 * 1024;
constexpr unsigned k_ArchiveToolTimeoutMs = 60000U;
constexpr std::size_t k_MaxArchiveListBytes = std::size_t{16} * 1024 * 1024;
constexpr std::string_view k_ReasonTargetUnknown = "target_unknown";
constexpr std::string_view k_ReasonSdkMissing = "sdk_missing";
constexpr std::string_view k_ReasonSdkTargetMismatch = "sdk_target_mismatch";
constexpr std::string_view k_ReasonSysrootIncomplete = "sysroot_incomplete";
constexpr std::string_view k_ReasonSdkChanged = "sdk_changed";
constexpr std::string_view k_ReasonOutputConflict = "output_conflict";
constexpr std::string_view k_ReasonUnsupportedMode = "unsupported_mode";

auto NextLeaseNonce() noexcept -> std::uint64_t
{
    static std::atomic<std::uint64_t> leaseNonce{0};
    return leaseNonce.fetch_add(1, std::memory_order_relaxed);
}

auto NextStagingNonce() noexcept -> std::uint64_t
{
    static std::atomic<std::uint64_t> stagingNonce{0};
    return stagingNonce.fetch_add(1, std::memory_order_relaxed);
}

auto CurrentPid() noexcept -> std::uint64_t
{
#ifdef _WIN32
    return static_cast<std::uint64_t>(GetCurrentProcessId());
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

auto IsProcessAlive(std::uint64_t pid) noexcept -> bool
{
    if (pid == 0)
    {
        return false;
    }
#ifdef _WIN32
    HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!handle)
    {
        const DWORD k_Err = GetLastError();
        return k_Err == ERROR_ACCESS_DENIED;
    }
    DWORD exitCode = 0;
    const BOOL k_Ok = GetExitCodeProcess(handle, &exitCode);
    CloseHandle(handle);
    return k_Ok != 0 && exitCode == STILL_ACTIVE;
#else
    if (::kill(static_cast<pid_t>(pid), 0) == 0)
    {
        return true;
    }
    return errno == EPERM;
#endif
}

auto MakeError(std::string_view reason, std::string detail, std::string remediation = {})
    -> std::unexpected<TargetStoreError>
{
    return std::unexpected(TargetStoreError{std::string(reason), std::move(detail), std::move(remediation)});
}

auto ToLowerAscii(std::string_view s) -> std::string
{
    std::string out;
    out.reserve(s.size());
    for (const char k_Ch : s)
    {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(k_Ch))));
    }
    return out;
}

auto MapTargetErrorReason(TargetErrorReason reason) noexcept -> std::string_view
{
    switch (reason)
    {
    case TargetErrorReason::TargetUnknown:
        return k_ReasonTargetUnknown;
    case TargetErrorReason::CpuNativeCross:
        return "cpu_native_cross";
    case TargetErrorReason::SdkMissing:
        return k_ReasonSdkMissing;
    case TargetErrorReason::SdkTargetMismatch:
        return k_ReasonSdkTargetMismatch;
    case TargetErrorReason::ToolMissing:
        return "tool_missing";
    case TargetErrorReason::RuntimeVariantMissing:
        return "runtime_variant_missing";
    case TargetErrorReason::WrongMachine:
        return "wrong_machine";
    case TargetErrorReason::SysrootIncomplete:
        return k_ReasonSysrootIncomplete;
    case TargetErrorReason::UnsupportedMode:
        return k_ReasonUnsupportedMode;
    case TargetErrorReason::RunnerMissing:
        return "runner_missing";
    case TargetErrorReason::SdkChanged:
        return k_ReasonSdkChanged;
    case TargetErrorReason::OutputConflict:
        return k_ReasonOutputConflict;
    }
    return k_ReasonUnsupportedMode;
}

struct StagingDirGuard
{
    Fs::path m_Path;
    bool m_Dismissed = false;
    explicit StagingDirGuard(Fs::path path) : m_Path(std::move(path))
    {
    }
    StagingDirGuard(const StagingDirGuard&) = delete;
    auto operator=(const StagingDirGuard&) -> StagingDirGuard& = delete;
    ~StagingDirGuard()
    {
        if (!m_Dismissed && !m_Path.empty())
        {
            std::error_code ec;
            Fs::remove_all(m_Path, ec);
        }
    }
};

auto SdksRoot(const Fs::path& agniHome) -> Fs::path
{
    return agniHome / "sdks";
}

auto ProfileRoot(const Fs::path& agniHome, std::string_view profile) -> Fs::path
{
    return SdksRoot(agniHome) / std::string(profile);
}

auto ActiveJsonPath(const Fs::path& agniHome, std::string_view profile) -> Fs::path
{
    return ProfileRoot(agniHome, profile) / "active.json";
}

auto ProfileLockPath(const Fs::path& agniHome, std::string_view profile) -> Fs::path
{
    return ProfileRoot(agniHome, profile) / ".lock";
}

auto LeasesDir(const Fs::path& agniHome, std::string_view profile) -> Fs::path
{
    return ProfileRoot(agniHome, profile) / "leases";
}

auto StagingRoot(const Fs::path& agniHome) -> Fs::path
{
    return SdksRoot(agniHome) / ".staging";
}

auto IsConfinedUnderRoot(const Fs::path& rootCanon, const Fs::path& candidate, bool allowSymlinkLeaf) -> bool
{
    std::error_code ec;
    const auto k_Status = Fs::symlink_status(candidate, ec);
    if (ec)
    {
        return false;
    }
    if (!allowSymlinkLeaf && Fs::is_symlink(k_Status))
    {
        return false;
    }
    const auto k_Canon = Fs::weakly_canonical(candidate, ec);
    if (ec)
    {
        return false;
    }
    const auto k_Rel = k_Canon.lexically_relative(rootCanon);
    return !k_Rel.empty() && *k_Rel.begin() != "..";
}

auto CountPathDepth(std::string_view rel) noexcept -> std::size_t
{
    if (rel.empty())
    {
        return 0;
    }
    std::size_t depth = 1;
    for (const char k_Ch : rel)
    {
        if (k_Ch == '/')
        {
            ++depth;
        }
    }
    return depth;
}

auto HasDuplicateKeys(const Json& value, std::string& duplicateKey) -> bool
{
    if (value.IsObject())
    {
        std::set<std::string_view> seen;
        for (const auto& [k_Key, k_Child] : value.Members())
        {
            if (!seen.insert(k_Key).second)
            {
                duplicateKey = k_Key;
                return true;
            }
            if (HasDuplicateKeys(k_Child, duplicateKey))
            {
                return true;
            }
        }
    }
    else if (value.IsArray())
    {
        for (const auto& item : value.Items())
        {
            if (HasDuplicateKeys(item, duplicateKey))
            {
                return true;
            }
        }
    }
    return false;
}

auto ParseActiveSdkFile(const Fs::path& activePath, std::string_view profile) -> std::optional<ActiveSdkRef>
{
    std::error_code ec;
    const auto k_St = Fs::symlink_status(activePath, ec);
    if (ec || !Fs::is_regular_file(k_St) || Fs::is_symlink(k_St))
    {
        return std::nullopt;
    }
    const auto k_Read = ReadBounded(activePath, std::size_t{64} * 1024);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    const auto k_Parsed = Agni::Protocol::TryParseJson(k_Read.m_Text);
    if (!k_Parsed.m_Value || !k_Parsed.m_Value->IsObject())
    {
        return std::nullopt;
    }
    std::string dupKey;
    if (HasDuplicateKeys(*k_Parsed.m_Value, dupKey))
    {
        return std::nullopt;
    }
    const auto& doc = *k_Parsed.m_Value;
    const auto k_Schema = doc.IntegerAt("schema");
    if (!k_Schema || *k_Schema != 1)
    {
        return std::nullopt;
    }
    const auto* fileProfile = doc.StringAt("profile");
    const auto* contentId = doc.StringAt("content_id");
    if (!fileProfile || !contentId || *fileProfile != profile || !ValidateSdkContentId(*contentId))
    {
        return std::nullopt;
    }
    ActiveSdkRef ref;
    ref.m_Profile = *fileProfile;
    ref.m_ContentId = *contentId;
    if (const auto* s = doc.StringAt("toolchain_id"))
    {
        ref.m_ToolchainId = *s;
    }
    if (const auto* s = doc.StringAt("runtime_abi"))
    {
        ref.m_RuntimeAbi = *s;
    }
    if (const auto* s = doc.StringAt("id"))
    {
        ref.m_ManifestId = *s;
    }
    if (const auto* s = doc.StringAt("triple"))
    {
        ref.m_Triple = *s;
    }
    return ref;
}

auto FormatActiveJson(const ActiveSdkRef& ref) -> std::string
{
    std::string out = "{\"schema\":1";
    out += ",\"profile\":" + Agni::Support::JsonString(ref.m_Profile);
    out += ",\"content_id\":" + Agni::Support::JsonString(ref.m_ContentId);
    out += ",\"toolchain_id\":" + Agni::Support::JsonString(ref.m_ToolchainId);
    out += ",\"runtime_abi\":" + Agni::Support::JsonString(ref.m_RuntimeAbi);
    out += ",\"id\":" + Agni::Support::JsonString(ref.m_ManifestId);
    out += ",\"triple\":" + Agni::Support::JsonString(ref.m_Triple);
    out += "}\n";
    return out;
}

auto WriteActiveAtomically(const Fs::path& agniHome, const ActiveSdkRef& ref) -> std::expected<void, TargetStoreError>
{
    const Fs::path k_Active = ActiveJsonPath(agniHome, ref.m_Profile);
    const std::string k_Text = FormatActiveJson(ref);
    const auto k_Res = TryReplaceFileContents(k_Active, k_Text);
    if (!k_Res)
    {
        return MakeError(k_ReasonOutputConflict, "cannot persist active.json: " + k_Res.error(),
                         "check write permissions for " + k_Active.parent_path().string());
    }
    return {};
}

auto NormalizeArchiveEntryPath(std::string_view raw, std::size_t maxDepth)
    -> std::expected<std::string, TargetStoreError>
{
    while (!raw.empty() && (raw.back() == '\r' || raw.back() == '\n'))
    {
        raw.remove_suffix(1);
    }
    while (raw.ends_with('/'))
    {
        raw.remove_suffix(1);
    }
    if (raw.empty() || raw == ".")
    {
        return std::string{};
    }
    if (raw.starts_with("./"))
    {
        raw.remove_prefix(2);
    }
    if (raw.empty() || raw == ".")
    {
        return std::string{};
    }
    if (raw.find('\\') != std::string_view::npos)
    {
        return MakeError(k_ReasonSysrootIncomplete, "archive entry contains backslash: " + std::string(raw),
                         "repackage bundle with POSIX '/' path separators");
    }
    const auto k_Validated = ValidateSdkRelativePath(raw);
    if (!k_Validated)
    {
        return MakeError(MapTargetErrorReason(k_Validated.error().m_Reason),
                         "unsafe archive entry path: " + k_Validated.error().m_Detail,
                         "remove absolute, traversal, or reserved paths from bundle");
    }
    if (CountPathDepth(*k_Validated) > maxDepth)
    {
        return MakeError(k_ReasonSysrootIncomplete, "archive entry exceeds maximum path depth (" +
                                                        std::to_string(maxDepth) + "): " + *k_Validated);
    }
    return *k_Validated;
}

auto FindArchiveTool() -> std::string
{
    if (const auto k_Env = TryEnvironmentValue("AGNI_TAR"); k_Env && *k_Env && !(*k_Env)->empty())
    {
        const Fs::path k_Path(**k_Env);
        std::error_code ec;
        if (k_Path.is_absolute() && Fs::is_regular_file(k_Path, ec) && !ec)
        {
            return k_Path.string();
        }
        return {};
    }
#ifdef _WIN32
    constexpr char k_Sep = ';';
    constexpr std::string_view k_Name = "tar.exe";
#else
    constexpr char k_Sep = ':';
    constexpr std::string_view k_Name = "tar";
#endif
    const auto k_PathEnv = TryEnvironmentValue("PATH");
    if (k_PathEnv && *k_PathEnv)
    {
        const std::string_view k_List(**k_PathEnv);
        std::size_t pos = 0;
        while (pos <= k_List.size())
        {
            const std::size_t k_Next = k_List.find(k_Sep, pos);
            const std::string_view k_Dir =
                k_Next == std::string_view::npos ? k_List.substr(pos) : k_List.substr(pos, k_Next - pos);
            if (!k_Dir.empty())
            {
                std::error_code ec;
                const Fs::path k_Candidate = Fs::path(k_Dir) / std::string(k_Name);
                if (Fs::is_regular_file(k_Candidate, ec) && !ec)
                {
                    return k_Candidate.string();
                }
            }
            if (k_Next == std::string_view::npos)
            {
                break;
            }
            pos = k_Next + 1;
        }
    }
#ifdef _WIN32
    if (const auto k_SysRoot = TryEnvironmentValue("SystemRoot"); k_SysRoot && *k_SysRoot && !(*k_SysRoot)->empty())
    {
        std::error_code ec;
        const Fs::path k_Candidate = Fs::path(**k_SysRoot) / "System32" / "tar.exe";
        if (Fs::is_regular_file(k_Candidate, ec) && !ec)
        {
            return k_Candidate.string();
        }
    }
#endif
    return {};
}

auto EndsWithIgnoreCase(std::string_view text, std::string_view suffix) -> bool
{
    if (text.size() < suffix.size())
    {
        return false;
    }
    const std::string_view k_Tail = text.substr(text.size() - suffix.size());
    return ToLowerAscii(k_Tail) == ToLowerAscii(suffix);
}

auto TryParseTarVerboseSize(std::string_view line, std::uint64_t& outSize) -> bool
{
    // GNU tar:   "-rw-r--r-- owner/group 12345 2027-01-01 00:00 path"  -> token[2]
    // bsdtar:    "-rw-rw-r--  0 0      0        12345 Jan  1  2027 path" -> token[4]
    const auto k_NextToken = [](std::string_view s, std::size_t& pos) -> std::string_view
    {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t'))
        {
            ++pos;
        }
        const std::size_t k_Start = pos;
        while (pos < s.size() && s[pos] != ' ' && s[pos] != '\t' && s[pos] != '\r' && s[pos] != '\n')
        {
            ++pos;
        }
        return s.substr(k_Start, pos - k_Start);
    };
    const auto k_ParseU64 = [](std::string_view tok, std::uint64_t& val) -> bool
    {
        if (tok.empty())
        {
            return false;
        }
        std::uint64_t acc = 0;
        for (const char k_Ch : tok)
        {
            if (k_Ch < '0' || k_Ch > '9')
            {
                return false;
            }
            const auto k_Digit = static_cast<std::uint64_t>(k_Ch - '0');
            if (acc > (UINT64_MAX - k_Digit) / 10U)
            {
                return false;
            }
            acc = acc * 10U + k_Digit;
        }
        val = acc;
        return true;
    };
    std::size_t pos = 0;
    const auto k_Tok0 = k_NextToken(line, pos); // mode
    const auto k_Tok1 = k_NextToken(line, pos); // GNU owner/group OR bsdtar nlink
    const auto k_Tok2 = k_NextToken(line, pos); // GNU size OR bsdtar owner
    if (k_Tok0.empty() || k_Tok1.empty() || k_Tok2.empty())
    {
        return false;
    }
    if (k_Tok1.find('/') != std::string_view::npos)
    {
        return k_ParseU64(k_Tok2, outSize);
    }
    const auto k_Tok3 = k_NextToken(line, pos); // bsdtar group
    const auto k_Tok4 = k_NextToken(line, pos); // bsdtar size
    if (k_Tok3.empty() || k_Tok4.empty())
    {
        return false;
    }
    return k_ParseU64(k_Tok4, outSize);
}

auto TryParseStagingPid(std::string_view name, std::uint64_t& outPid) -> bool
{
    constexpr std::string_view k_Prefix = "import-";
    if (!name.starts_with(k_Prefix))
    {
        return false;
    }
    name.remove_prefix(k_Prefix.size());
    const std::size_t k_Dash = name.find('-');
    if (k_Dash == std::string_view::npos || k_Dash == 0)
    {
        return false;
    }
    const std::string_view k_PidStr = name.substr(0, k_Dash);
    std::uint64_t acc = 0;
    for (const char k_Ch : k_PidStr)
    {
        if (k_Ch < '0' || k_Ch > '9')
        {
            return false;
        }
        const auto k_Digit = static_cast<std::uint64_t>(k_Ch - '0');
        if (acc > (UINT64_MAX - k_Digit) / 10U)
        {
            return false;
        }
        acc = acc * 10U + k_Digit;
    }
    outPid = acc;
    return acc > 0;
}

auto ExtractArchiveToStaging(const Fs::path& archivePath, const Fs::path& extractDir, const SdkImportLimits& limits)
    -> std::expected<void, TargetStoreError>
{
    std::error_code ec;
    const auto k_Size = Fs::file_size(archivePath, ec);
    if (ec)
    {
        return MakeError(k_ReasonSdkMissing, "cannot stat bundle archive: " + archivePath.string());
    }
    if (k_Size > limits.m_MaxCompressedBytes)
    {
        return MakeError(k_ReasonUnsupportedMode, "bundle archive exceeds max compressed size (" +
                                                      std::to_string(limits.m_MaxCompressedBytes) + " bytes)");
    }
    const std::string k_Name = archivePath.filename().string();
    const bool k_IsZip = EndsWithIgnoreCase(k_Name, ".zip");
    const bool k_IsTarGz = EndsWithIgnoreCase(k_Name, ".tar.gz") || EndsWithIgnoreCase(k_Name, ".tgz");
    if (!k_IsZip && !k_IsTarGz)
    {
        return MakeError(k_ReasonUnsupportedMode,
                         "unsupported bundle format (expected directory, .tar.gz, .tgz, or .zip): " + k_Name);
    }
    const std::string k_TarExe = FindArchiveTool();
    if (k_TarExe.empty())
    {
        return MakeError("tool_missing", "tar utility unavailable for extracting SDK bundle",
                         "install tar (bsdtar/GNU tar) or pass an extracted SDK directory");
    }

    const char* listFlag = k_IsZip ? "-tf" : "-tzf";
    const char* verboseFlag = k_IsZip ? "-tvf" : "-tvzf";
    const char* extractFlag = k_IsZip ? "-xf" : "-xzf";
#ifndef _WIN32
    // On POSIX, GNU tar may not read .zip files; check tar listing first and fail explicitly.
#endif

    // 1. Pre-flight listing: validate entry count, path safety, depth, and case collisions.
    const auto k_ListRes = TryCaptureProcess({k_TarExe, listFlag, archivePath.string()}, k_MaxArchiveListBytes, false,
                                             k_ArchiveToolTimeoutMs);
    if (!k_ListRes || k_ListRes->m_ExitCode != 0)
    {
        return MakeError(k_ReasonSdkChanged,
                         "cannot list SDK bundle archive: " + (k_ListRes ? k_ListRes->m_Err : k_ListRes.error()));
    }
    if (k_ListRes->m_Truncated)
    {
        return MakeError(k_ReasonUnsupportedMode, "SDK bundle listing exceeds bounded limit");
    }
    std::set<std::string> foldedPaths;
    std::size_t entryCount = 0;
    {
        std::istringstream iss(k_ListRes->m_Out);
        std::string line;
        while (std::getline(iss, line))
        {
            if (line.empty() || line == "\r")
            {
                continue;
            }
            if (++entryCount > limits.m_MaxEntries)
            {
                return MakeError(k_ReasonUnsupportedMode, "SDK bundle exceeds maximum entry count (" +
                                                              std::to_string(limits.m_MaxEntries) + ")");
            }
            const auto k_Norm = NormalizeArchiveEntryPath(line, limits.m_MaxPathDepth);
            if (!k_Norm)
            {
                return std::unexpected(k_Norm.error());
            }
            if (!k_Norm->empty())
            {
                const std::string k_Folded = FoldPathForWindowsCollision(*k_Norm);
                if (!foldedPaths.insert(k_Folded).second)
                {
                    return MakeError(k_ReasonOutputConflict,
                                     "archive contains duplicate or case-colliding path: " + *k_Norm);
                }
            }
        }
    }

    // 2. Reject symlinks, hardlinks, FIFOs, devices AND bound uncompressed size BEFORE extracting.
    const auto k_VlistRes = TryCaptureProcess({k_TarExe, verboseFlag, archivePath.string()}, k_MaxArchiveListBytes,
                                              false, k_ArchiveToolTimeoutMs);
    if (!k_VlistRes || k_VlistRes->m_ExitCode != 0)
    {
        return MakeError(k_ReasonSdkChanged, "cannot inspect SDK bundle metadata: " +
                                                 (k_VlistRes ? k_VlistRes->m_Err : k_VlistRes.error()));
    }
    if (k_VlistRes->m_Truncated)
    {
        return MakeError(k_ReasonUnsupportedMode, "SDK bundle metadata listing exceeds bounded limit");
    }
    {
        std::istringstream iss(k_VlistRes->m_Out);
        std::string line;
        std::uint64_t preflightTotalBytes = 0;
        while (std::getline(iss, line))
        {
            if (line.empty() || line == "\r")
            {
                continue;
            }
            if (line.front() != '-' && line.front() != 'd')
            {
                return MakeError(k_ReasonSysrootIncomplete,
                                 "SDK bundle contains forbidden non-regular entry (symlink/hardlink/device)");
            }
            if (line.front() == '-')
            {
                std::uint64_t memberSize = 0;
                if (!TryParseTarVerboseSize(line, memberSize))
                {
                    return MakeError(k_ReasonUnsupportedMode,
                                     "cannot parse uncompressed size for archive entry before extraction");
                }
                if (memberSize > limits.m_MaxFileBytes)
                {
                    return MakeError(k_ReasonUnsupportedMode, "archive entry exceeds max file size before extraction");
                }
                if (preflightTotalBytes > limits.m_MaxExpandedBytes ||
                    memberSize > limits.m_MaxExpandedBytes - preflightTotalBytes)
                {
                    return MakeError(k_ReasonUnsupportedMode,
                                     "archive exceeds max expanded size limit before extraction");
                }
                preflightTotalBytes += memberSize;
            }
        }
    }

    // 3. Extract into isolated staging directory.
    Fs::create_directories(extractDir, ec);
    if (ec)
    {
        return MakeError(k_ReasonOutputConflict, "cannot create staging extraction directory: " + ec.message());
    }
    const auto k_ExtRes = TryCaptureProcess({k_TarExe, extractFlag, archivePath.string(), "-C", extractDir.string()},
                                            std::size_t{1024} * 1024, false, k_ArchiveToolTimeoutMs);
    if (!k_ExtRes || k_ExtRes->m_ExitCode != 0)
    {
        return MakeError(k_ReasonSdkChanged,
                         "failed to extract SDK bundle: " + (k_ExtRes ? k_ExtRes->m_Err : k_ExtRes.error()));
    }

    // 4. Post-extraction audit: reject any symlink/reparse point and enforce expanded size limits.
    std::uint64_t totalBytes = 0;
    std::set<std::string> extractedFolded;
    for (Fs::recursive_directory_iterator it(extractDir, Fs::directory_options::none, ec), end; !ec && it != end;
         it.increment(ec))
    {
        const Fs::path k_EntryPath = it->path();
        const auto k_St = Fs::symlink_status(k_EntryPath, ec);
        if (ec || Fs::is_symlink(k_St))
        {
            return MakeError(k_ReasonSysrootIncomplete, "extracted bundle contains forbidden symbolic link");
        }
        const auto k_Rel = k_EntryPath.lexically_relative(extractDir);
        const std::string k_RelStr = k_Rel.generic_string();
        if (!extractedFolded.insert(FoldPathForWindowsCollision(k_RelStr)).second)
        {
            return MakeError(k_ReasonOutputConflict, "extracted bundle contains case-colliding path: " + k_RelStr);
        }
        if (Fs::is_regular_file(k_St))
        {
            const auto k_FileSize = Fs::file_size(k_EntryPath, ec);
            if (ec)
            {
                return MakeError(k_ReasonSdkChanged, "cannot stat extracted file: " + k_RelStr);
            }
            if (k_FileSize > limits.m_MaxFileBytes)
            {
                return MakeError(k_ReasonUnsupportedMode, "extracted file exceeds max file size: " + k_RelStr);
            }
            if (totalBytes > limits.m_MaxExpandedBytes || k_FileSize > limits.m_MaxExpandedBytes - totalBytes)
            {
                return MakeError(k_ReasonUnsupportedMode, "extracted bundle exceeds max expanded size limit");
            }
            totalBytes += k_FileSize;
        }
        else if (!Fs::is_directory(k_St))
        {
            return MakeError(k_ReasonSysrootIncomplete, "extracted bundle contains non-regular file: " + k_RelStr);
        }
    }
    if (ec)
    {
        return MakeError(k_ReasonSdkChanged, "failed to audit extracted bundle tree: " + ec.message());
    }
    return {};
}

auto CopyDirectoryChecked(const Fs::path& srcRoot, const Fs::path& dstRoot, const SdkImportLimits& limits)
    -> std::expected<void, TargetStoreError>
{
    std::error_code ec;
    Fs::create_directories(dstRoot, ec);
    if (ec)
    {
        return MakeError(k_ReasonOutputConflict, "cannot create staging payload directory: " + ec.message());
    }
    std::set<std::string> foldedPaths;
    std::size_t entryCount = 0;
    std::uint64_t totalBytes = 0;
    for (Fs::recursive_directory_iterator it(srcRoot, Fs::directory_options::none, ec), end; !ec && it != end;
         it.increment(ec))
    {
        if (++entryCount > limits.m_MaxEntries)
        {
            return MakeError(k_ReasonUnsupportedMode, "SDK bundle directory exceeds maximum entry count");
        }
        const Fs::path k_SrcPath = it->path();
        const auto k_St = Fs::symlink_status(k_SrcPath, ec);
        if (ec || Fs::is_symlink(k_St))
        {
            return MakeError(k_ReasonSysrootIncomplete,
                             "SDK bundle directory contains forbidden symbolic link: " + k_SrcPath.string());
        }
        const std::string k_RelStr = k_SrcPath.lexically_relative(srcRoot).generic_string();
        const auto k_ValidRel = ValidateSdkRelativePath(k_RelStr);
        if (!k_ValidRel)
        {
            return MakeError(MapTargetErrorReason(k_ValidRel.error().m_Reason),
                             "unsafe path in SDK bundle: " + k_ValidRel.error().m_Detail);
        }
        if (CountPathDepth(*k_ValidRel) > limits.m_MaxPathDepth)
        {
            return MakeError(k_ReasonSysrootIncomplete, "SDK bundle path exceeds max depth: " + *k_ValidRel);
        }
        if (!foldedPaths.insert(FoldPathForWindowsCollision(*k_ValidRel)).second)
        {
            return MakeError(k_ReasonOutputConflict, "case-colliding path in SDK bundle: " + *k_ValidRel);
        }
        const Fs::path k_DstPath = dstRoot / Fs::path(*k_ValidRel);
        if (Fs::is_directory(k_St))
        {
            Fs::create_directories(k_DstPath, ec);
            if (ec)
            {
                return MakeError(k_ReasonOutputConflict, "cannot create staged directory: " + *k_ValidRel);
            }
        }
        else if (Fs::is_regular_file(k_St))
        {
            const auto k_FileSize = Fs::file_size(k_SrcPath, ec);
            if (ec)
            {
                return MakeError(k_ReasonSdkChanged, "cannot stat bundle file: " + *k_ValidRel);
            }
            if (k_FileSize > limits.m_MaxFileBytes)
            {
                return MakeError(k_ReasonUnsupportedMode, "bundle file exceeds max file size: " + *k_ValidRel);
            }
            if (totalBytes > limits.m_MaxExpandedBytes || k_FileSize > limits.m_MaxExpandedBytes - totalBytes)
            {
                return MakeError(k_ReasonUnsupportedMode, "bundle exceeds max expanded size limit");
            }
            totalBytes += k_FileSize;
            Fs::create_directories(k_DstPath.parent_path(), ec);
            if (ec)
            {
                return MakeError(k_ReasonOutputConflict, "cannot create parent directory for: " + *k_ValidRel);
            }
            Fs::copy_file(k_SrcPath, k_DstPath, Fs::copy_options::overwrite_existing, ec);
            if (ec)
            {
                return MakeError(k_ReasonOutputConflict,
                                 "cannot copy bundle file " + *k_ValidRel + ": " + ec.message());
            }
        }
        else
        {
            return MakeError(k_ReasonSysrootIncomplete, "SDK bundle contains non-regular entry: " + *k_ValidRel);
        }
    }
    if (ec)
    {
        return MakeError(k_ReasonSdkChanged, "failed scanning SDK bundle directory: " + ec.message());
    }
    return {};
}

auto LocateSdkRootInExtracted(const Fs::path& extractDir) -> std::expected<Fs::path, TargetStoreError>
{
    std::error_code ec;
    const Fs::path k_Direct = extractDir / "target-sdk.json";
    if (Fs::is_regular_file(k_Direct, ec) && !ec)
    {
        return extractDir;
    }
    std::vector<Fs::path> topDirs;
    for (Fs::directory_iterator it(extractDir, ec), end; !ec && it != end; it.increment(ec))
    {
        if (Fs::is_directory(it->symlink_status(ec)) && !ec)
        {
            topDirs.push_back(it->path());
        }
        else
        {
            // Mixed top-level files without target-sdk.json at root.
            return MakeError(k_ReasonSdkMissing, "SDK bundle is missing target-sdk.json at root");
        }
    }
    if (topDirs.size() == 1 && Fs::is_regular_file(topDirs[0] / "target-sdk.json", ec) && !ec)
    {
        return topDirs[0];
    }
    return MakeError(k_ReasonSdkMissing, "SDK bundle is missing target-sdk.json");
}

auto ParseLeasePidAndContentId(const Fs::path& leasePath, std::uint64_t& outPid, std::string& outContentId) -> bool
{
    const auto k_Read = ReadBounded(leasePath, std::size_t{4096});
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return false;
    }
    const auto k_Parsed = Agni::Protocol::TryParseJson(k_Read.m_Text);
    if (!k_Parsed.m_Value || !k_Parsed.m_Value->IsObject())
    {
        return false;
    }
    const auto k_Pid = k_Parsed.m_Value->IntegerAt("pid");
    const auto* cid = k_Parsed.m_Value->StringAt("content_id");
    if (!k_Pid || *k_Pid <= 0 || !cid || cid->empty())
    {
        return false;
    }
    outPid = static_cast<std::uint64_t>(*k_Pid);
    outContentId = *cid;
    return true;
}

auto ReadSdkMetadataQuick(const Fs::path& sdkDir, std::string& outManifestId, std::string& outRuntimeAbi,
                          std::string& outTriple, bool& outHasValidManifest) -> void
{
    outHasValidManifest = false;
    const Fs::path k_ManifestPath = sdkDir / "target-sdk.json";
    const auto k_Read = ReadBounded(k_ManifestPath, k_MaxManifestBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return;
    }
    const auto k_Parsed = ParseTargetSdkManifest(k_Read.m_Text);
    if (!k_Parsed)
    {
        return;
    }
    outManifestId = k_Parsed->m_Id;
    outRuntimeAbi = k_Parsed->m_RuntimeAbi;
    outTriple = k_Parsed->m_Triple;
    outHasValidManifest = true;
}

} // namespace

auto InstalledSdkSourceName(InstalledSdkSource source) noexcept -> std::string_view
{
    switch (source)
    {
    case InstalledSdkSource::Bundled:
        return "bundled";
    case InstalledSdkSource::UserStore:
        return "user-store";
    }
    return "user-store";
}

SdkReaderLease::~SdkReaderLease()
{
    Release();
}

SdkReaderLease::SdkReaderLease(SdkReaderLease&& other) noexcept
    : m_LeasePath(std::move(other.m_LeasePath)), m_ContentId(std::move(other.m_ContentId))
{
    other.m_LeasePath.clear();
    other.m_ContentId.clear();
}

auto SdkReaderLease::operator=(SdkReaderLease&& other) noexcept -> SdkReaderLease&
{
    if (this == &other)
    {
        return *this;
    }
    Release();
    m_LeasePath = std::move(other.m_LeasePath);
    m_ContentId = std::move(other.m_ContentId);
    other.m_LeasePath.clear();
    other.m_ContentId.clear();
    return *this;
}

void SdkReaderLease::Release() noexcept
{
    if (!m_LeasePath.empty())
    {
        std::error_code ec;
        Fs::remove(m_LeasePath, ec);
        m_LeasePath.clear();
        m_ContentId.clear();
    }
}

auto ResolveDefaultAgniHome() -> Fs::path
{
    if (const auto k_Env = TryEnvironmentValue("AGNI_HOME"); k_Env && *k_Env && !(*k_Env)->empty())
    {
        return Fs::path(**k_Env);
    }
#ifdef _WIN32
    if (const auto k_Local = TryEnvironmentValue("LOCALAPPDATA"); k_Local && *k_Local && !(*k_Local)->empty())
    {
        return Fs::path(**k_Local) / "agni";
    }
    if (const auto k_User = TryEnvironmentValue("USERPROFILE"); k_User && *k_User && !(*k_User)->empty())
    {
        return Fs::path(**k_User) / ".agni";
    }
#else
    if (const auto k_Xdg = TryEnvironmentValue("XDG_DATA_HOME"); k_Xdg && *k_Xdg && !(*k_Xdg)->empty())
    {
        return Fs::path(**k_Xdg) / "agni";
    }
    if (const auto k_Home = TryEnvironmentValue("HOME"); k_Home && *k_Home && !(*k_Home)->empty())
    {
        return Fs::path(**k_Home) / ".agni";
    }
#endif
    return {};
}

auto ValidateSdkProfileName(std::string_view profile) noexcept -> bool
{
    if (profile.empty() || profile.size() > 64)
    {
        return false;
    }
    for (const char k_Ch : profile)
    {
        const bool k_Ok = (k_Ch >= 'a' && k_Ch <= 'z') || (k_Ch >= '0' && k_Ch <= '9') || k_Ch == '-' || k_Ch == '_';
        if (!k_Ok)
        {
            return false;
        }
    }
    return true;
}

auto ValidateSdkContentId(std::string_view contentId) noexcept -> bool
{
    return IsValidSha256Hex(contentId);
}

auto ResolveActiveUserSdk(const Fs::path& agniHome, std::string_view profile, std::string_view activeToolchainId)
    -> std::optional<ActiveSdkRef>
{
    if (agniHome.empty() || !ValidateSdkProfileName(profile))
    {
        return std::nullopt;
    }
    const Fs::path k_ActiveFile = ActiveJsonPath(agniHome, profile);
    auto ref = ParseActiveSdkFile(k_ActiveFile, profile);
    if (!ref)
    {
        return std::nullopt;
    }
    if (!activeToolchainId.empty() && !ref->m_ToolchainId.empty() && ref->m_ToolchainId != activeToolchainId)
    {
        return std::nullopt;
    }
    const Fs::path k_ProfRoot = ProfileRoot(agniHome, profile);
    std::error_code ec;
    const Fs::path k_ProfCanon = Fs::weakly_canonical(k_ProfRoot, ec);
    if (ec)
    {
        return std::nullopt;
    }
    const Fs::path k_SdkDir = k_ProfCanon / ref->m_ContentId;
    if (!IsConfinedUnderRoot(k_ProfCanon, k_SdkDir, false) || !Fs::is_directory(k_SdkDir, ec) || ec)
    {
        return std::nullopt;
    }
    const Fs::path k_Manifest = k_SdkDir / "target-sdk.json";
    if (!IsConfinedUnderRoot(k_SdkDir, k_Manifest, false) || !Fs::is_regular_file(k_Manifest, ec) || ec)
    {
        return std::nullopt;
    }
    ref->m_Path = k_SdkDir;
    return ref;
}

auto ListLocalSdks(const Fs::path& agniHome, const Fs::path& bundledTargetsDir, std::string_view activeToolchainId)
    -> std::vector<InstalledSdkEntry>
{
    std::vector<InstalledSdkEntry> entries;
    std::set<std::string> profilesWithActiveUserSdk;
    std::error_code ec;

    // 1. User-installed SDK generations under `<agniHome>/sdks/<profile>/<content-id>/`.
    if (!agniHome.empty())
    {
        const Fs::path k_Root = SdksRoot(agniHome);
        if (Fs::is_directory(k_Root, ec) && !ec)
        {
            for (Fs::directory_iterator profIt(k_Root, ec), end; !ec && profIt != end; profIt.increment(ec))
            {
                const std::string k_ProfName = profIt->path().filename().string();
                if (k_ProfName.empty() || k_ProfName.front() == '.' || !ValidateSdkProfileName(k_ProfName))
                {
                    continue;
                }
                const auto k_ProfSt = Fs::symlink_status(profIt->path(), ec);
                if (ec || !Fs::is_directory(k_ProfSt) || Fs::is_symlink(k_ProfSt))
                {
                    continue;
                }
                const auto k_Active = ResolveActiveUserSdk(agniHome, k_ProfName, activeToolchainId);
                if (k_Active)
                {
                    profilesWithActiveUserSdk.insert(k_ProfName);
                }
                std::error_code innerEc;
                for (Fs::directory_iterator genIt(profIt->path(), innerEc), innerEnd; !innerEc && genIt != innerEnd;
                     genIt.increment(innerEc))
                {
                    const std::string k_GenName = genIt->path().filename().string();
                    if (!ValidateSdkContentId(k_GenName))
                    {
                        continue;
                    }
                    const auto k_GenSt = Fs::symlink_status(genIt->path(), innerEc);
                    if (innerEc || !Fs::is_directory(k_GenSt) || Fs::is_symlink(k_GenSt))
                    {
                        continue;
                    }
                    std::string manifestId;
                    std::string runtimeAbi;
                    std::string triple;
                    bool validManifest = false;
                    ReadSdkMetadataQuick(genIt->path(), manifestId, runtimeAbi, triple, validManifest);
                    InstalledSdkEntry item;
                    item.m_Profile = k_ProfName;
                    item.m_Id = k_GenName;
                    item.m_ManifestId = std::move(manifestId);
                    item.m_Source = InstalledSdkSource::UserStore;
                    item.m_Active = k_Active.has_value() && k_Active->m_ContentId == k_GenName;
                    item.m_Verified =
                        validManifest && Fs::is_regular_file(genIt->path() / "files.json", innerEc) && !innerEc;
                    item.m_Path = genIt->path();
                    item.m_RuntimeAbi = std::move(runtimeAbi);
                    item.m_Triple = std::move(triple);
                    if (item.m_Active && k_Active)
                    {
                        item.m_ToolchainId = k_Active->m_ToolchainId;
                    }
                    item.m_Compatible = activeToolchainId.empty() || item.m_ToolchainId.empty() ||
                                        item.m_ToolchainId == activeToolchainId;
                    entries.push_back(std::move(item));
                }
            }
        }
    }

    // 2. Bundled SDKs under `<bundledTargetsDir>/<profile>/`.
    ec.clear();
    if (!bundledTargetsDir.empty() && Fs::is_directory(bundledTargetsDir, ec) && !ec)
    {
        for (Fs::directory_iterator it(bundledTargetsDir, ec), end; !ec && it != end; it.increment(ec))
        {
            const std::string k_ProfName = it->path().filename().string();
            if (!ValidateSdkProfileName(k_ProfName))
            {
                continue;
            }
            std::error_code stEc;
            if (!Fs::is_directory(it->path(), stEc) || stEc)
            {
                continue;
            }
            const Fs::path k_ManifestPath = it->path() / "target-sdk.json";
            if (!Fs::is_regular_file(k_ManifestPath, stEc) || stEc)
            {
                continue;
            }
            std::string manifestId;
            std::string runtimeAbi;
            std::string triple;
            bool validManifest = false;
            ReadSdkMetadataQuick(it->path(), manifestId, runtimeAbi, triple, validManifest);
            InstalledSdkEntry item;
            item.m_Profile = k_ProfName;
            item.m_Id = manifestId.empty() ? ("bundled-" + k_ProfName) : manifestId;
            item.m_ManifestId = std::move(manifestId);
            item.m_Source = InstalledSdkSource::Bundled;
            item.m_Active = !profilesWithActiveUserSdk.contains(k_ProfName);
            item.m_Verified = validManifest && Fs::is_regular_file(it->path() / "files.json", stEc) && !stEc;
            item.m_Path = it->path();
            item.m_RuntimeAbi = std::move(runtimeAbi);
            item.m_Triple = std::move(triple);
            item.m_Compatible = true;
            entries.push_back(std::move(item));
        }
    }

    std::sort(entries.begin(), entries.end(),
              [](const InstalledSdkEntry& a, const InstalledSdkEntry& b)
              {
                  if (a.m_Profile != b.m_Profile)
                  {
                      return a.m_Profile < b.m_Profile;
                  }
                  if (a.m_Source != b.m_Source)
                  {
                      return a.m_Source == InstalledSdkSource::Bundled;
                  }
                  return a.m_Id < b.m_Id;
              });
    return entries;
}

auto VerifyAndHashSdkTree(const Fs::path& sdkDir, std::string_view profile, std::string_view expectedRuntimeAbi,
                          std::string& outContentId, std::string& outManifestId, std::string& outRuntimeAbi,
                          std::string& outTriple) -> std::expected<void, TargetStoreError>
{
    const auto* target = FindTarget(profile);
    if (!target)
    {
        return MakeError(k_ReasonTargetUnknown, "unknown target profile: " + std::string(profile),
                         "run 'agni target list' to see supported profiles");
    }
    std::error_code ec;
    if (!Fs::is_directory(sdkDir, ec) || ec)
    {
        return MakeError(k_ReasonSdkMissing, "SDK directory does not exist: " + sdkDir.string());
    }
    const Fs::path k_RootCanon = Fs::weakly_canonical(sdkDir, ec);
    if (ec)
    {
        return MakeError(k_ReasonSdkMissing, "cannot canonicalize SDK directory: " + sdkDir.string());
    }
    const Fs::path k_ManifestPath = k_RootCanon / "target-sdk.json";
    if (!IsConfinedUnderRoot(k_RootCanon, k_ManifestPath, false))
    {
        return MakeError(k_ReasonSdkMissing, "target-sdk.json missing or symlink outside SDK root");
    }
    const auto k_ManifestRead = ReadBounded(k_ManifestPath, k_MaxManifestBytes);
    if (k_ManifestRead.m_Status != BoundedRead::Status::Ok)
    {
        return MakeError(k_ReasonSdkChanged, "cannot read target-sdk.json");
    }
    const auto k_Manifest = ParseTargetSdkManifest(k_ManifestRead.m_Text);
    if (!k_Manifest)
    {
        return MakeError(MapTargetErrorReason(k_Manifest.error().m_Reason), k_Manifest.error().m_Detail,
                         "supply a valid schema 1 target-sdk.json");
    }

    const std::string k_InvRel =
        k_Manifest->m_InventoryPath.empty() ? std::string("files.json") : k_Manifest->m_InventoryPath;
    const auto k_ValidInvRel = ValidateSdkRelativePath(k_InvRel);
    if (!k_ValidInvRel)
    {
        return MakeError(k_ReasonSysrootIncomplete, "invalid inventory path in target-sdk.json: " + k_InvRel);
    }
    const Fs::path k_InvPath = k_RootCanon / Fs::path(*k_ValidInvRel);
    if (!IsConfinedUnderRoot(k_RootCanon, k_InvPath, false))
    {
        return MakeError(k_ReasonSdkChanged, k_InvRel + " missing or symlink outside SDK root");
    }
    const auto k_InvRead = ReadBounded(k_InvPath, k_MaxManifestBytes);
    if (k_InvRead.m_Status != BoundedRead::Status::Ok)
    {
        return MakeError(k_ReasonSdkChanged, "cannot read inventory file: " + k_InvRel);
    }
    if (!k_Manifest->m_InventorySha256.empty())
    {
        const std::string k_ActualInvSha = Sha256Hex(k_InvRead.m_Text);
        if (k_ActualInvSha != ToLowerAscii(k_Manifest->m_InventorySha256))
        {
            return MakeError(k_ReasonSdkChanged, "inventory SHA-256 mismatch for " + k_InvRel);
        }
    }
    const auto k_Inventory = ParseTargetSdkInventory(k_InvRead.m_Text);
    if (!k_Inventory)
    {
        return MakeError(MapTargetErrorReason(k_Inventory.error().m_Reason), k_Inventory.error().m_Detail);
    }
    const std::string_view k_AbiCheck =
        expectedRuntimeAbi.empty() ? std::string_view(k_Manifest->m_RuntimeAbi) : expectedRuntimeAbi;
    const auto k_Valid = ValidateManifestForTarget(*k_Manifest, *target, std::nullopt, k_AbiCheck, &(*k_Inventory));
    if (!k_Valid)
    {
        return MakeError(MapTargetErrorReason(k_Valid.error().m_Reason), k_Valid.error().m_Detail);
    }

    // Verify every file in inventory on disk (exact size + SHA-256 + no symlinks).
    std::set<std::string> expectedFiles;
    std::map<std::string, std::pair<std::uint64_t, std::string>> hashRecords;
    for (const auto& entry : k_Inventory->m_Entries)
    {
        if (entry.m_Kind != "file")
        {
            return MakeError(k_ReasonSysrootIncomplete,
                             "SDK inventory contains unsupported non-file entry: " + entry.m_Path);
        }
        const Fs::path k_File = k_RootCanon / Fs::path(entry.m_Path);
        if (!IsConfinedUnderRoot(k_RootCanon, k_File, false))
        {
            return MakeError(k_ReasonSdkChanged, "SDK file missing or escapes root: " + entry.m_Path);
        }
        const auto k_FileBytes = ReadBounded(k_File, std::size_t{256} * 1024 * 1024);
        if (k_FileBytes.m_Status != BoundedRead::Status::Ok)
        {
            return MakeError(k_ReasonSdkChanged, "cannot read SDK file: " + entry.m_Path);
        }
        if (entry.m_SizeBytes != k_FileBytes.m_Text.size())
        {
            return MakeError(k_ReasonSdkChanged, "SDK file size mismatch: " + entry.m_Path);
        }
        const std::string k_ActualSha = Sha256Hex(k_FileBytes.m_Text);
        if (k_ActualSha != ToLowerAscii(entry.m_Sha256))
        {
            return MakeError(k_ReasonSdkChanged, "SDK file SHA-256 mismatch: " + entry.m_Path);
        }
        expectedFiles.insert(FoldPathForWindowsCollision(entry.m_Path));
        hashRecords.emplace(entry.m_Path, std::pair{entry.m_SizeBytes, k_ActualSha});
    }

    // Reject unlisted regular files (except target-sdk.json and the inventory file itself).
    const std::string k_ManifestFolded = FoldPathForWindowsCollision("target-sdk.json");
    const std::string k_InvFolded = FoldPathForWindowsCollision(*k_ValidInvRel);
    for (Fs::recursive_directory_iterator it(k_RootCanon, Fs::directory_options::none, ec), end; !ec && it != end;
         it.increment(ec))
    {
        const auto k_St = Fs::symlink_status(it->path(), ec);
        if (ec || Fs::is_symlink(k_St))
        {
            return MakeError(k_ReasonSysrootIncomplete, "SDK tree contains forbidden symbolic link");
        }
        if (Fs::is_regular_file(k_St))
        {
            std::error_code linkEc;
            const auto k_Links = Fs::hard_link_count(it->path(), linkEc);
            if (linkEc || k_Links > 1)
            {
                return MakeError(k_ReasonSysrootIncomplete, "SDK tree contains forbidden hardlink");
            }
            const std::string k_Rel = it->path().lexically_relative(k_RootCanon).generic_string();
            const std::string k_Folded = FoldPathForWindowsCollision(k_Rel);
            if (k_Folded != k_ManifestFolded && k_Folded != k_InvFolded && !expectedFiles.contains(k_Folded))
            {
                return MakeError(k_ReasonSdkChanged, "SDK tree contains unlisted extra file: " + k_Rel);
            }
        }
        else if (!Fs::is_directory(k_St))
        {
            return MakeError(k_ReasonSysrootIncomplete, "SDK tree contains forbidden non-regular entry");
        }
    }
    if (ec)
    {
        return MakeError(k_ReasonSdkChanged, "failed auditing SDK tree: " + ec.message());
    }

    // Deterministic content-id over manifest + inventory + sorted verified file records.
    std::string digestInput = "agni-sdk-v1\n";
    digestInput += "target-sdk.json:" + std::to_string(k_ManifestRead.m_Text.size()) + ":" +
                   Sha256Hex(k_ManifestRead.m_Text) + "\n";
    digestInput +=
        *k_ValidInvRel + ":" + std::to_string(k_InvRead.m_Text.size()) + ":" + Sha256Hex(k_InvRead.m_Text) + "\n";
    for (const auto& [k_Path, k_Meta] : hashRecords)
    {
        digestInput += k_Path + ":" + std::to_string(k_Meta.first) + ":" + k_Meta.second + "\n";
    }
    outContentId = Sha256Hex(digestInput);
    outManifestId = k_Manifest->m_Id;
    outRuntimeAbi = k_Manifest->m_RuntimeAbi;
    outTriple = k_Manifest->m_Triple;
    return {};
}

auto ImportOfflineSdkBundle(const Fs::path& agniHome, std::string_view profile, const Fs::path& bundlePath,
                            std::string_view expectedRuntimeAbi, std::string_view activeToolchainId,
                            const SdkImportLimits& limits) -> std::expected<InstalledSdkEntry, TargetStoreError>
{
    if (agniHome.empty())
    {
        return MakeError(k_ReasonUnsupportedMode, "AGNI_HOME is empty; cannot import target SDK");
    }
    if (!ValidateSdkProfileName(profile) || !FindTarget(profile))
    {
        return MakeError(k_ReasonTargetUnknown, "unknown target profile: " + std::string(profile),
                         "run 'agni target list' to see supported profiles");
    }
    std::error_code ec;
    const auto k_BundleSt = Fs::symlink_status(bundlePath, ec);
    if (ec || (!Fs::is_directory(k_BundleSt) && !Fs::is_regular_file(k_BundleSt)))
    {
        return MakeError(k_ReasonSdkMissing, "SDK bundle not found: " + bundlePath.string(),
                         "pass a valid SDK directory, .tar.gz, or .zip path");
    }

    // Create unique staging directory on same volume as `<agniHome>/sdks/<profile>/`.
    const Fs::path k_StageBase = StagingRoot(agniHome);
    Fs::create_directories(k_StageBase, ec);
    if (ec)
    {
        return MakeError(k_ReasonOutputConflict, "cannot create SDK staging root: " + ec.message());
    }
    const auto k_Tick = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto k_Nonce = NextStagingNonce();
    const Fs::path k_StageDir = k_StageBase / ("import-" + std::to_string(CurrentPid()) + "-" + std::to_string(k_Tick) +
                                               "-" + std::to_string(k_Nonce));
    Fs::create_directory(k_StageDir, ec);
    if (ec)
    {
        return MakeError(k_ReasonOutputConflict, "cannot create SDK staging directory: " + ec.message());
    }
    const StagingDirGuard k_StageGuard(k_StageDir);

    const Fs::path k_ExtractDir = k_StageDir / "payload";
    if (Fs::is_directory(k_BundleSt))
    {
        if (const auto k_Copied = CopyDirectoryChecked(bundlePath, k_ExtractDir, limits); !k_Copied)
        {
            return std::unexpected(k_Copied.error());
        }
    }
    else
    {
        if (const auto k_Extracted = ExtractArchiveToStaging(bundlePath, k_ExtractDir, limits); !k_Extracted)
        {
            return std::unexpected(k_Extracted.error());
        }
    }

    const auto k_PayloadRoot = LocateSdkRootInExtracted(k_ExtractDir);
    if (!k_PayloadRoot)
    {
        return std::unexpected(k_PayloadRoot.error());
    }

    // Full manifest + SHA-256 verification BEFORE lock/activation.
    std::string contentId;
    std::string manifestId;
    std::string runtimeAbi;
    std::string triple;
    if (const auto k_Verified = VerifyAndHashSdkTree(*k_PayloadRoot, profile, expectedRuntimeAbi, contentId, manifestId,
                                                     runtimeAbi, triple);
        !k_Verified)
    {
        return std::unexpected(k_Verified.error());
    }

    // Lock per profile, re-read active pointer, coalesce identical content-id, publish atomically.
    const Fs::path k_ProfRoot = ProfileRoot(agniHome, profile);
    Fs::create_directories(k_ProfRoot, ec);
    if (ec)
    {
        return MakeError(k_ReasonOutputConflict, "cannot create profile store directory: " + ec.message());
    }
    if (const auto k_LinkCheck = TryRequireNoLinks(agniHome, Fs::path("sdks") / std::string(profile), "SDK store");
        !k_LinkCheck)
    {
        return MakeError(k_ReasonOutputConflict, k_LinkCheck.error());
    }
    auto lock = FileLock::TryAcquire(ProfileLockPath(agniHome, profile));
    if (!lock)
    {
        return MakeError(k_ReasonOutputConflict, "cannot lock SDK profile store: " + lock.error());
    }

    // Re-read active pointer under lock.
    const auto k_CurrentActive = ParseActiveSdkFile(ActiveJsonPath(agniHome, profile), profile);
    const Fs::path k_DestDir = k_ProfRoot / contentId;
    bool coalesced = false;
    if (Fs::exists(k_DestDir, ec) && !ec)
    {
        std::string existingCid;
        std::string existingMid;
        std::string existingAbi;
        std::string existingTriple;
        if (VerifyAndHashSdkTree(k_DestDir, profile, expectedRuntimeAbi, existingCid, existingMid, existingAbi,
                                 existingTriple) &&
            existingCid == contentId)
        {
            coalesced = true;
        }
        else
        {
            return MakeError(k_ReasonOutputConflict,
                             "existing SDK directory collides with content-id " + contentId + " but fails verification",
                             "remove corrupted generation with 'agni target remove " + std::string(profile) + " --id " +
                                 contentId + "'");
        }
    }

    if (!coalesced)
    {
        Fs::rename(*k_PayloadRoot, k_DestDir, ec);
        if (ec)
        {
            return MakeError(k_ReasonOutputConflict, "atomic SDK publish rename failed: " + ec.message(),
                             "ensure staging and destination reside on the same filesystem");
        }
    }

    // Atomically write active.json only if not already pointing to this exact content-id + toolchain.
    if (!k_CurrentActive || k_CurrentActive->m_ContentId != contentId ||
        k_CurrentActive->m_ToolchainId != activeToolchainId)
    {
        ActiveSdkRef newRef;
        newRef.m_Profile = std::string(profile);
        newRef.m_ContentId = contentId;
        newRef.m_ToolchainId = std::string(activeToolchainId);
        newRef.m_RuntimeAbi = runtimeAbi;
        newRef.m_ManifestId = manifestId;
        newRef.m_Triple = triple;
        if (const auto k_Wr = WriteActiveAtomically(agniHome, newRef); !k_Wr)
        {
            if (!coalesced)
            {
                std::error_code rmEc;
                Fs::remove_all(k_DestDir, rmEc);
            }
            return std::unexpected(k_Wr.error());
        }
    }

    InstalledSdkEntry result;
    result.m_Profile = std::string(profile);
    result.m_Id = contentId;
    result.m_ManifestId = manifestId;
    result.m_Source = InstalledSdkSource::UserStore;
    result.m_Active = true;
    result.m_Verified = true;
    result.m_Compatible = true;
    result.m_Path = k_DestDir;
    result.m_RuntimeAbi = runtimeAbi;
    result.m_ToolchainId = std::string(activeToolchainId);
    result.m_Triple = triple;
    return result;
}

auto ActivateTargetSdk(const Fs::path& agniHome, std::string_view profile, std::string_view contentId,
                       std::string_view activeToolchainId) -> std::expected<InstalledSdkEntry, TargetStoreError>
{
    if (agniHome.empty())
    {
        return MakeError(k_ReasonUnsupportedMode, "AGNI_HOME is empty; cannot activate target SDK");
    }
    if (!ValidateSdkProfileName(profile) || !FindTarget(profile))
    {
        return MakeError(k_ReasonTargetUnknown, "unknown target profile: " + std::string(profile));
    }
    if (!ValidateSdkContentId(contentId))
    {
        return MakeError(k_ReasonSdkMissing,
                         "invalid SDK content-id (expected 64 lowercase hex characters): " + std::string(contentId));
    }
    auto lock = FileLock::TryAcquire(ProfileLockPath(agniHome, profile));
    if (!lock)
    {
        return MakeError(k_ReasonOutputConflict, "cannot lock SDK profile store: " + lock.error());
    }
    const Fs::path k_SdkDir = ProfileRoot(agniHome, profile) / std::string(contentId);
    std::string computedCid;
    std::string manifestId;
    std::string runtimeAbi;
    std::string triple;
    if (const auto k_Verified =
            VerifyAndHashSdkTree(k_SdkDir, profile, {}, computedCid, manifestId, runtimeAbi, triple);
        !k_Verified)
    {
        return std::unexpected(k_Verified.error());
    }
    if (computedCid != contentId)
    {
        return MakeError(k_ReasonSdkChanged, "SDK content-id mismatch: directory is " + std::string(contentId) +
                                                 ", computed " + computedCid);
    }
    ActiveSdkRef ref;
    ref.m_Profile = std::string(profile);
    ref.m_ContentId = std::string(contentId);
    ref.m_ToolchainId = std::string(activeToolchainId);
    ref.m_RuntimeAbi = runtimeAbi;
    ref.m_ManifestId = manifestId;
    ref.m_Triple = triple;
    if (const auto k_Wr = WriteActiveAtomically(agniHome, ref); !k_Wr)
    {
        return std::unexpected(k_Wr.error());
    }
    InstalledSdkEntry entry;
    entry.m_Profile = std::string(profile);
    entry.m_Id = std::string(contentId);
    entry.m_ManifestId = manifestId;
    entry.m_Source = InstalledSdkSource::UserStore;
    entry.m_Active = true;
    entry.m_Verified = true;
    entry.m_Compatible = true;
    entry.m_Path = k_SdkDir;
    entry.m_RuntimeAbi = runtimeAbi;
    entry.m_ToolchainId = std::string(activeToolchainId);
    entry.m_Triple = triple;
    return entry;
}

auto AcquireSdkReaderLease(const Fs::path& agniHome, std::string_view profile, std::string_view contentId)
    -> std::expected<SdkReaderLease, TargetStoreError>
{
    if (agniHome.empty() || !ValidateSdkProfileName(profile) || !ValidateSdkContentId(contentId))
    {
        return MakeError(k_ReasonUnsupportedMode, "invalid arguments for SDK reader lease");
    }
    std::error_code ec;
    const Fs::path k_Dir = LeasesDir(agniHome, profile);
    Fs::create_directories(k_Dir, ec);
    if (ec)
    {
        return MakeError(k_ReasonOutputConflict, "cannot create leases directory: " + ec.message());
    }
    const auto k_Pid = CurrentPid();
    const auto k_Nonce = NextLeaseNonce();
    const auto k_Tick = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const Fs::path k_LeasePath =
        k_Dir / (std::to_string(k_Pid) + "-" + std::to_string(k_Tick) + "-" + std::to_string(k_Nonce) + ".lease");
    const std::string k_Payload = "{\"pid\":" + std::to_string(k_Pid) +
                                  ",\"content_id\":" + Agni::Support::JsonString(contentId) +
                                  ",\"nonce\":" + std::to_string(k_Nonce) + "}\n";
    const auto k_Wr = TryWriteWholeFile(k_LeasePath, k_Payload);
    if (!k_Wr)
    {
        return MakeError(k_ReasonOutputConflict, "cannot write SDK lease file: " + k_Wr.error());
    }
    return SdkReaderLease(k_LeasePath, std::string(contentId));
}

auto CountActiveSdkLeases(const Fs::path& agniHome, std::string_view profile, std::string_view contentId) -> std::size_t
{
    if (agniHome.empty() || !ValidateSdkProfileName(profile))
    {
        return 0;
    }
    std::error_code ec;
    const Fs::path k_Dir = LeasesDir(agniHome, profile);
    if (!Fs::is_directory(k_Dir, ec) || ec)
    {
        return 0;
    }
    std::size_t count = 0;
    for (Fs::directory_iterator it(k_Dir, ec), end; !ec && it != end; it.increment(ec))
    {
        if (it->path().extension() != ".lease")
        {
            continue;
        }
        std::uint64_t pid = 0;
        std::string leasedCid;
        if (!ParseLeasePidAndContentId(it->path(), pid, leasedCid))
        {
            continue;
        }
        if (leasedCid == contentId && IsProcessAlive(pid))
        {
            ++count;
        }
    }
    return count;
}

auto RemoveTargetSdk(const Fs::path& agniHome, const Fs::path& bundledTargetsDir, std::string_view profile,
                     std::string_view contentIdOrEmpty, bool force) -> std::expected<std::string, TargetStoreError>
{
    (void)force; // Live reader leases always protect active builds from deletion.
    if (agniHome.empty())
    {
        return MakeError(k_ReasonUnsupportedMode, "AGNI_HOME is empty; cannot remove target SDK");
    }
    if (!ValidateSdkProfileName(profile))
    {
        return MakeError(k_ReasonTargetUnknown, "invalid target profile name: " + std::string(profile));
    }
    // Check whether caller is attempting to delete a bundled SDK.
    std::error_code ec;
    const Fs::path k_BundledDir = bundledTargetsDir.empty() ? Fs::path{} : (bundledTargetsDir / std::string(profile));
    std::string bundledManifestId;
    if (!k_BundledDir.empty() && Fs::is_regular_file(k_BundledDir / "target-sdk.json", ec) && !ec)
    {
        std::string abi;
        std::string triple;
        bool valid = false;
        ReadSdkMetadataQuick(k_BundledDir, bundledManifestId, abi, triple, valid);
        if (!contentIdOrEmpty.empty() &&
            (contentIdOrEmpty == "bundled" || contentIdOrEmpty == ("bundled-" + std::string(profile)) ||
             (!bundledManifestId.empty() && contentIdOrEmpty == bundledManifestId)))
        {
            return MakeError(k_ReasonUnsupportedMode,
                             "refusing to remove bundled target SDK for '" + std::string(profile) + "'",
                             "bundled SDKs are part of the distribution and cannot be removed");
        }
    }

    const Fs::path k_ProfRoot = ProfileRoot(agniHome, profile);
    if (!Fs::is_directory(k_ProfRoot, ec) || ec)
    {
        if (!bundledManifestId.empty() ||
            (!k_BundledDir.empty() && Fs::is_regular_file(k_BundledDir / "target-sdk.json", ec) && !ec))
        {
            return MakeError(k_ReasonUnsupportedMode,
                             "refusing to remove bundled target SDK for '" + std::string(profile) + "'",
                             "no user-installed SDK exists for this profile");
        }
        return MakeError(k_ReasonSdkMissing, "no user-installed SDK found for profile '" + std::string(profile) + "'");
    }

    auto lock = FileLock::TryAcquire(ProfileLockPath(agniHome, profile));
    if (!lock)
    {
        return MakeError(k_ReasonOutputConflict, "cannot lock SDK profile store: " + lock.error());
    }

    // Collect installed user generations.
    struct Candidate
    {
        std::string m_ContentId;
        std::string m_ManifestId;
        Fs::path m_Path;
    };
    std::vector<Candidate> candidates;
    for (Fs::directory_iterator it(k_ProfRoot, ec), end; !ec && it != end; it.increment(ec))
    {
        const std::string k_Name = it->path().filename().string();
        if (!ValidateSdkContentId(k_Name))
        {
            continue;
        }
        std::error_code stEc;
        if (!Fs::is_directory(it->path(), stEc) || stEc)
        {
            continue;
        }
        std::string mid;
        std::string abi;
        std::string triple;
        bool valid = false;
        ReadSdkMetadataQuick(it->path(), mid, abi, triple, valid);
        candidates.push_back({k_Name, std::move(mid), it->path()});
    }

    if (candidates.empty())
    {
        return MakeError(k_ReasonSdkMissing, "no user-installed SDK found for profile '" + std::string(profile) + "'");
    }

    std::vector<const Candidate*> matched;
    if (contentIdOrEmpty.empty())
    {
        if (candidates.size() > 1)
        {
            std::string ids;
            for (std::size_t i = 0; i < candidates.size(); ++i)
            {
                if (i > 0)
                {
                    ids += ", ";
                }
                ids += candidates[i].m_ContentId;
            }
            return MakeError(k_ReasonOutputConflict,
                             "multiple SDK versions installed for '" + std::string(profile) + "': " + ids,
                             "pass --id <content-id> to select the exact version to remove");
        }
        matched.push_back(&candidates[0]);
    }
    else
    {
        for (const auto& c : candidates)
        {
            if (c.m_ContentId == contentIdOrEmpty || (!c.m_ManifestId.empty() && c.m_ManifestId == contentIdOrEmpty))
            {
                matched.push_back(&c);
            }
        }
        if (matched.empty())
        {
            return MakeError(k_ReasonSdkMissing, "SDK '" + std::string(contentIdOrEmpty) + "' not found for profile '" +
                                                     std::string(profile) + "'");
        }
        if (matched.size() > 1)
        {
            return MakeError(k_ReasonOutputConflict,
                             "ambiguous SDK identifier '" + std::string(contentIdOrEmpty) +
                                 "' matches multiple versions",
                             "pass the full 64-hex content-id with --id");
        }
    }

    const Candidate& chosen = *matched[0];

    // Check active reader leases; prune stale leases from dead processes.
    const Fs::path k_LeaseDir = LeasesDir(agniHome, profile);
    std::size_t liveLeases = 0;
    if (Fs::is_directory(k_LeaseDir, ec) && !ec)
    {
        for (Fs::directory_iterator it(k_LeaseDir, ec), end; !ec && it != end; it.increment(ec))
        {
            if (it->path().extension() != ".lease")
            {
                continue;
            }
            std::uint64_t pid = 0;
            std::string leasedCid;
            if (!ParseLeasePidAndContentId(it->path(), pid, leasedCid))
            {
                continue;
            }
            if (!IsProcessAlive(pid))
            {
                std::error_code rmEc;
                Fs::remove(it->path(), rmEc);
                continue;
            }
            if (leasedCid == chosen.m_ContentId)
            {
                ++liveLeases;
            }
        }
    }
    if (liveLeases > 0)
    {
        return MakeError(k_ReasonOutputConflict,
                         "SDK " + chosen.m_ContentId + " is held by " + std::to_string(liveLeases) +
                             " active build/probe lease(s)",
                         "wait for active builds to finish before removing this SDK");
    }

    // Remove active.json if it points to the generation being deleted.
    const Fs::path k_ActivePath = ActiveJsonPath(agniHome, profile);
    if (const auto k_Current = ParseActiveSdkFile(k_ActivePath, profile);
        k_Current && k_Current->m_ContentId == chosen.m_ContentId)
    {
        std::error_code rmEc;
        Fs::remove(k_ActivePath, rmEc);
        if (rmEc)
        {
            return MakeError(k_ReasonOutputConflict, "cannot clear active.json: " + rmEc.message());
        }
    }

    std::error_code rmTreeEc;
    Fs::remove_all(chosen.m_Path, rmTreeEc);
    if (rmTreeEc)
    {
        return MakeError(k_ReasonOutputConflict,
                         "failed to remove SDK directory " + chosen.m_Path.string() + ": " + rmTreeEc.message());
    }
    return chosen.m_ContentId;
}

auto CleanupInterruptedStaging(const Fs::path& agniHome) -> std::size_t
{
    if (agniHome.empty())
    {
        return 0;
    }
    std::error_code ec;
    const Fs::path k_StageRoot = StagingRoot(agniHome);
    if (!Fs::is_directory(k_StageRoot, ec) || ec)
    {
        return 0;
    }
    std::size_t removed = 0;
    for (Fs::directory_iterator it(k_StageRoot, ec), end; !ec && it != end; it.increment(ec))
    {
        const std::string k_Name = it->path().filename().string();
        std::uint64_t ownerPid = 0;
        if (TryParseStagingPid(k_Name, ownerPid) && IsProcessAlive(ownerPid))
        {
            continue;
        }
        std::error_code rmEc;
        Fs::remove_all(it->path(), rmEc);
        if (!rmEc)
        {
            ++removed;
        }
    }
    return removed;
}

} // namespace Agni::Cli
