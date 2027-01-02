#include "cli/TargetDoctor.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "cli/TargetStore.hpp"
#include "DiagnosticRender.hpp"
#include "NativeTools.hpp"
#include "config.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "Target.hpp"

namespace Agni::Cli
{
namespace
{
namespace Fs = std::filesystem;
using Agni::Protocol::Json;
using SteadyClock = std::chrono::steady_clock;

constexpr unsigned k_ToolProbeTimeoutMs = 10000U;
constexpr std::size_t k_MaxManifestBytes = std::size_t{8} * 1024 * 1024;
constexpr std::size_t k_MaxProbeObjectBytes = std::size_t{256} * 1024 * 1024;
constexpr std::size_t k_MaxProbeStderrBytes = 65536U;
constexpr std::string_view k_DoctorProbeGuardEnv = "AGNI_DOCTOR_PROBE";
constexpr int k_ExpectedProbeExitCode = 42;
constexpr std::string_view k_AgniProbeSource = "module main;\n"
                                               "import std::math;\n"
                                               "fn main(): i32 {\n"
                                               "    if (math::PI > 3.0) { return 42; }\n"
                                               "    return 1;\n"
                                               "}\n";

#ifdef _WIN32
constexpr bool k_IsWindowsHost = true;
constexpr char k_PathListSep = ';';
#else
constexpr bool k_IsWindowsHost = false;
constexpr char k_PathListSep = ':';
#endif

auto ElapsedMsSince(SteadyClock::time_point start) noexcept -> std::int64_t
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - start).count();
}

struct TempDirGuard
{
    Fs::path m_Path;
    TempDirGuard() = default;
    explicit TempDirGuard(Fs::path p) : m_Path(std::move(p))
    {
    }
    TempDirGuard(const TempDirGuard&) = delete;
    auto operator=(const TempDirGuard&) -> TempDirGuard& = delete;
    ~TempDirGuard()
    {
        if (!m_Path.empty())
        {
            std::error_code ec;
            Fs::remove_all(m_Path, ec);
        }
    }
};

auto MakeTempProbeDir() -> Fs::path
{
    std::error_code ec;
    const auto k_Base = Fs::temp_directory_path(ec);
    if (ec)
    {
        return {};
    }
    const auto k_Now = SteadyClock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 32; ++attempt)
    {
        const auto k_Candidate =
            k_Base / ("agni-target-doctor-" + std::to_string(k_Now) + "-" + std::to_string(attempt));
        if (Fs::create_directory(k_Candidate, ec) && !ec)
        {
            return k_Candidate;
        }
    }
    return {};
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

auto TrimExcerpt(std::string_view s, std::size_t maxLen = 512) -> std::string
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n'))
    {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
    {
        s.remove_suffix(1);
    }
    if (s.size() > maxLen)
    {
        s = s.substr(0, maxLen);
    }
    return std::string(s);
}

auto TrimLine(std::string_view s) -> std::string
{
    const auto k_Nl = s.find_first_of("\r\n");
    if (k_Nl != std::string_view::npos)
    {
        s = s.substr(0, k_Nl);
    }
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
    {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
    {
        s.remove_suffix(1);
    }
    return std::string(s);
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

auto IsWindowsReservedSegment(std::string_view segment) -> bool
{
    if (segment.empty())
    {
        return true;
    }
    if (segment.back() == ' ' || segment.back() == '.')
    {
        return true;
    }
    for (const char k_Ch : segment)
    {
        const unsigned char k_U = static_cast<unsigned char>(k_Ch);
        if (k_U < 0x20 || k_Ch == '<' || k_Ch == '>' || k_Ch == ':' || k_Ch == '"' || k_Ch == '|' || k_Ch == '?' ||
            k_Ch == '*')
        {
            return true;
        }
    }
    const auto k_Dot = segment.find('.');
    const std::string k_Stem = ToLowerAscii(k_Dot == std::string_view::npos ? segment : segment.substr(0, k_Dot));
    static constexpr std::array<std::string_view, 22> k_Reserved = {
        "con",  "prn",  "aux",  "nul",  "com1", "com2", "com3", "com4", "com5", "com6", "com7",
        "com8", "com9", "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"};
    return std::find(k_Reserved.begin(), k_Reserved.end(), k_Stem) != k_Reserved.end();
}

auto IsSafeSdkRelativePath(std::string_view rel) -> bool
{
    if (rel.empty())
    {
        return false;
    }
    if (rel.front() == '/' || rel.front() == '\\')
    {
        return false;
    }
    if (rel.size() >= 2 && std::isalpha(static_cast<unsigned char>(rel[0])) && rel[1] == ':')
    {
        return false;
    }
    std::size_t pos = 0;
    while (pos <= rel.size())
    {
        const std::size_t k_Next = rel.find_first_of("/\\", pos);
        const std::string_view k_Seg =
            k_Next == std::string_view::npos ? rel.substr(pos) : rel.substr(pos, k_Next - pos);
        if (k_Seg.empty() || k_Seg == "." || k_Seg == ".." || IsWindowsReservedSegment(k_Seg))
        {
            return false;
        }
        if (k_Next == std::string_view::npos)
        {
            break;
        }
        pos = k_Next + 1;
    }
    return true;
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

auto ExpectedElfMachine(const TargetDescription& target) -> std::optional<std::uint16_t>
{
    const std::string_view k_Os = target.m_Os;
    const std::string_view k_Arch = target.m_Arch;
    if (k_Os != "linux")
    {
        return std::nullopt;
    }
    if (k_Arch == "aarch64")
    {
        return 0xB7U; // EM_AARCH64
    }
    if (k_Arch == "x86_64")
    {
        return 0x3EU; // EM_X86_64
    }
    return std::nullopt;
}

auto ExpectedPeMachine(const TargetDescription& target) -> std::optional<std::uint16_t>
{
    const std::string_view k_Os = target.m_Os;
    const std::string_view k_Arch = target.m_Arch;
    if (k_Os != "windows")
    {
        return std::nullopt;
    }
    if (k_Arch == "x86_64")
    {
        return 0x8664U; // IMAGE_FILE_MACHINE_AMD64
    }
    if (k_Arch == "aarch64")
    {
        return 0xAA64U; // IMAGE_FILE_MACHINE_ARM64
    }
    return std::nullopt;
}

auto ReadU16Le(std::string_view bytes, std::size_t offset) -> std::uint16_t
{
    const auto k_Lo = static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[offset]));
    const auto k_Hi = static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[offset + 1]));
    return static_cast<std::uint16_t>(k_Lo | static_cast<std::uint16_t>(k_Hi << 8U));
}

auto ReadU32Le(std::string_view bytes, std::size_t offset) -> std::uint32_t
{
    return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset])) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 1])) << 8U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 2])) << 16U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 3])) << 24U);
}

auto CheckBinaryMachineFile(const Fs::path& path, const TargetDescription& target, std::string& detail) -> bool
{
    if (const auto k_ExpectedElf = ExpectedElfMachine(target))
    {
        const auto k_Read = ReadBounded(path, k_MaxProbeObjectBytes);
        if (k_Read.m_Status != BoundedRead::Status::Ok)
        {
            detail = "cannot read ELF file: " + path.string();
            return false;
        }
        const auto& bytes = k_Read.m_Text;
        if (bytes.size() < 20 || bytes[0] != '\x7F' || bytes[1] != 'E' || bytes[2] != 'L' || bytes[3] != 'F')
        {
            detail = "not an ELF file: " + path.string();
            return false;
        }
        const auto k_Class = static_cast<unsigned char>(bytes[4]);
        const auto k_Data = static_cast<unsigned char>(bytes[5]);
        if (k_Class != 2 || k_Data != 1)
        {
            detail = "expected ELF64 little-endian: " + path.string();
            return false;
        }
        const auto k_Machine = ReadU16Le(bytes, 18);
        if (k_Machine != *k_ExpectedElf)
        {
            detail = "ELF e_machine mismatch in " + path.string() + ": got " + std::to_string(k_Machine) +
                     ", expected " + std::to_string(*k_ExpectedElf);
            return false;
        }
        detail = "ELF64 e_machine=" + std::to_string(k_Machine);
        return true;
    }
    if (const auto k_ExpectedPe = ExpectedPeMachine(target))
    {
        const auto k_Read = ReadBounded(path, k_MaxProbeObjectBytes);
        if (k_Read.m_Status != BoundedRead::Status::Ok)
        {
            detail = "cannot read PE file: " + path.string();
            return false;
        }
        const auto& bytes = k_Read.m_Text;
        if (bytes.size() < 0x40 || bytes[0] != 'M' || bytes[1] != 'Z')
        {
            detail = "not a PE executable (missing MZ header): " + path.string();
            return false;
        }
        const std::size_t k_PeOffset = static_cast<std::size_t>(ReadU32Le(bytes, 0x3C));
        if (k_PeOffset > bytes.size() || bytes.size() - k_PeOffset < 6)
        {
            detail = "truncated PE header in " + path.string();
            return false;
        }
        if (bytes[k_PeOffset] != 'P' || bytes[k_PeOffset + 1] != 'E' || bytes[k_PeOffset + 2] != '\0' ||
            bytes[k_PeOffset + 3] != '\0')
        {
            detail = "invalid PE signature in " + path.string();
            return false;
        }
        const auto k_Machine = ReadU16Le(bytes, k_PeOffset + 4);
        if (k_Machine != *k_ExpectedPe)
        {
            detail = "PE Machine mismatch in " + path.string() + ": got " + std::to_string(k_Machine) + ", expected " +
                     std::to_string(*k_ExpectedPe);
            return false;
        }
        detail = "PE Machine=" + std::to_string(k_Machine);
        return true;
    }
    detail = "machine header check not applicable for " + std::string(target.m_Os);
    return true;
}

auto FindInPath(std::span<const std::string_view> names) -> std::string
{
    const auto k_PathEnv = TryEnvironmentValue("PATH");
    if (!k_PathEnv || !*k_PathEnv || (*k_PathEnv)->empty())
    {
        return {};
    }
    const std::string_view k_PathList(**k_PathEnv);
    std::size_t pos = 0;
    while (pos <= k_PathList.size())
    {
        const std::size_t k_Next = k_PathList.find(k_PathListSep, pos);
        const std::string_view k_Dir =
            k_Next == std::string_view::npos ? k_PathList.substr(pos) : k_PathList.substr(pos, k_Next - pos);
        if (!k_Dir.empty())
        {
            for (const auto k_Name : names)
            {
                std::error_code ec;
                const Fs::path k_Candidate = Fs::path(k_Dir) / std::string(k_Name);
                if (Fs::is_regular_file(k_Candidate, ec) && !ec)
                {
                    return k_Candidate.string();
                }
            }
        }
        if (k_Next == std::string_view::npos)
        {
            break;
        }
        pos = k_Next + 1;
    }
    return {};
}

auto ProbeToolVersion(const std::string& toolPath) -> std::string
{
    if (toolPath.empty())
    {
        return {};
    }
    const auto k_Out = TryCaptureProcess({toolPath, "--version"}, 4096, false, k_ToolProbeTimeoutMs);
    if (!k_Out || k_Out->m_ExitCode != 0)
    {
        return {};
    }
    return TrimLine(k_Out->m_Out.empty() ? k_Out->m_Err : k_Out->m_Out);
}

auto ResolveTool(const std::string& logicalName, std::span<const std::string_view> candidateNames, const Json* sdkTools,
                 const Fs::path& sdkRootCanon, bool probeVersion) -> TargetToolInfo
{
    TargetToolInfo info;
    info.m_Name = logicalName;
    const auto k_Mode = NativeTools::ToolchainModeName();
    const char* envKey = nullptr;
    const char* bundledRole = nullptr;
    if (logicalName == "clang")
    {
        envKey = "AGNI_CLANG";
        bundledRole = "clang";
    }
    else if (logicalName == "ld.lld")
    {
        envKey = "AGNI_LLD";
        bundledRole = "lldElf";
    }
    else if (logicalName == "lld")
    {
        envKey = "AGNI_LLD";
        bundledRole = k_IsWindowsHost ? "lldCoff" : "lldElf";
    }
    else if (logicalName == "llvm-ar")
    {
        envKey = "AGNI_LLVM_AR";
        bundledRole = "ar";
    }
    else if (logicalName == "llvm-symbolizer")
    {
        envKey = "AGNI_LLVM_SYMBOLIZER";
        bundledRole = "symbolizer";
    }
    if (envKey != nullptr && NativeTools::IsExplicitEnvSet(envKey))
    {
        Fs::path explicitPath;
        if (logicalName == "clang")
        {
            explicitPath = NativeTools::Clang();
        }
        else if (logicalName == "ld.lld")
        {
            explicitPath = NativeTools::GnuLinker(false);
        }
        else if (logicalName == "lld")
        {
            explicitPath = NativeTools::Linker();
        }
        else if (logicalName == "llvm-ar")
        {
            explicitPath = NativeTools::GnuArchiver();
        }
        else if (logicalName == "llvm-symbolizer")
        {
            explicitPath = NativeTools::Symbolizer();
        }
        if (!explicitPath.empty())
        {
            info.m_Path = PathToUtf8(explicitPath);
            info.m_Provenance = "custom";
            info.m_Version = probeVersion ? ProbeToolVersion(info.m_Path) : std::string("unprobed");
            return info;
        }
        info.m_Provenance = "missing";
        return info;
    }
    if (k_Mode == "bundled" && bundledRole != nullptr)
    {
        if (const Fs::path k_Bundled = NativeTools::BundledTool(bundledRole); !k_Bundled.empty())
        {
            info.m_Path = PathToUtf8(k_Bundled);
            info.m_Provenance = "bundled";
            info.m_Version =
                probeVersion ? ProbeToolVersion(info.m_Path) : (std::string("manifest:") + AGNI_LLVM_VERSION);
            return info;
        }
        info.m_Provenance = "missing";
        return info;
    }
    if (k_Mode == "invalid" && bundledRole != nullptr)
    {
        info.m_Provenance = "missing";
        return info;
    }
    if (sdkTools && sdkTools->IsObject())
    {
        if (const auto* configured = sdkTools->StringAt(logicalName); configured && !configured->empty())
        {
            Fs::path p = Utf8ToPath(*configured);
            std::error_code ec;
            if (!p.is_absolute())
            {
                if (IsSafeSdkRelativePath(*configured) && IsConfinedUnderRoot(sdkRootCanon, sdkRootCanon / p, true))
                {
                    p = sdkRootCanon / p;
                }
                else
                {
                    p.clear();
                }
            }
            if (!p.empty() && Fs::is_regular_file(p, ec) && !ec)
            {
                info.m_Path = PathToUtf8(p);
                info.m_Provenance = "sdk";
                info.m_Version = probeVersion ? ProbeToolVersion(info.m_Path) : std::string("unprobed");
                return info;
            }
        }
    }
    if (const auto k_Exe = TryExecutablePath(); k_Exe && k_Exe->has_parent_path())
    {
        const auto k_ExeDir = k_Exe->parent_path();
        for (const auto k_Name : candidateNames)
        {
            std::error_code ec;
            const auto k_Candidate = k_ExeDir / std::string(k_Name);
            if (Fs::is_regular_file(k_Candidate, ec) && !ec)
            {
                info.m_Path = PathToUtf8(k_Candidate);
                info.m_Provenance = "compiler_dir";
                info.m_Version = probeVersion ? ProbeToolVersion(info.m_Path) : std::string("unprobed");
                return info;
            }
        }
    }
    if (const auto k_Found = FindInPath(candidateNames); !k_Found.empty())
    {
        info.m_Path = k_Found;
        info.m_Provenance = "path";
        info.m_Version = probeVersion ? ProbeToolVersion(info.m_Path) : std::string("unprobed");
        return info;
    }
    const std::string_view k_ConfiguredClang = AGNI_CLANG_PATH;
    if (!k_ConfiguredClang.empty())
    {
        const auto k_LlvmBinDir = Utf8ToPath(k_ConfiguredClang).parent_path();
        if (!k_LlvmBinDir.empty())
        {
            for (const auto k_Name : candidateNames)
            {
                std::error_code ec;
                const auto k_Candidate = k_LlvmBinDir / std::string(k_Name);
                if (Fs::is_regular_file(k_Candidate, ec) && !ec)
                {
                    info.m_Path = PathToUtf8(k_Candidate);
                    info.m_Provenance = "configured_llvm";
                    info.m_Version = probeVersion ? ProbeToolVersion(info.m_Path) : std::string("unprobed");
                    return info;
                }
            }
        }
    }
    info.m_Provenance = "missing";
    return info;
}

auto FindTool(const std::vector<TargetToolInfo>& tools, std::string_view name) -> const TargetToolInfo*
{
    for (const auto& t : tools)
    {
        if (t.m_Name == name)
        {
            return &t;
        }
    }
    return nullptr;
}

auto ReadStringArray(const Json& obj, std::string_view key, std::vector<std::string>& out, bool requireSafeRel,
                     std::string& error) -> bool
{
    const auto* arr = obj.Get(key);
    if (!arr || !arr->IsArray())
    {
        error = "missing or non-array field '" + std::string(key) + "'";
        return false;
    }
    std::set<std::string> lowerSeen;
    for (const auto& item : arr->Items())
    {
        if (!item.IsString() || item.Text().empty())
        {
            error = "field '" + std::string(key) + "' must contain non-empty strings";
            return false;
        }
        if (requireSafeRel)
        {
            if (!IsSafeSdkRelativePath(item.Text()))
            {
                error = "unsafe path in '" + std::string(key) + "': " + item.Text();
                return false;
            }
            if (!lowerSeen.insert(ToLowerAscii(item.Text())).second)
            {
                error = "case-colliding path in '" + std::string(key) + "': " + item.Text();
                return false;
            }
        }
        out.push_back(item.Text());
    }
    return true;
}

void AddReason(TargetDoctorReport& report, std::string_view operation, std::string_view reason, std::string detail = {})
{
    report.m_Reasons.push_back({std::string(operation), std::string(reason), std::move(detail)});
}

void AddOrReplaceStage(TargetVerifyStatus& verify, TargetProbeStage stage)
{
    for (auto& existing : verify.m_Stages)
    {
        if (existing.m_Name == stage.m_Name)
        {
            existing = std::move(stage);
            return;
        }
    }
    verify.m_Stages.push_back(std::move(stage));
}

auto DefaultHostPrefixDir() -> Fs::path
{
    const auto k_Exe = TryExecutablePath();
    if (!k_Exe || !k_Exe->has_parent_path())
    {
        return {};
    }
    const auto k_ExeDir = k_Exe->parent_path();
    return (k_ExeDir.filename() == "bin" && k_ExeDir.has_parent_path()) ? k_ExeDir.parent_path() : k_ExeDir;
}

void InspectPortableHostManifest(TargetDoctorReport& report, const Fs::path& prefixDir, bool verifyInventory)
{
    if (prefixDir.empty())
    {
        return;
    }
    const Fs::path k_ToolchainPath = prefixDir / "toolchain.json";
    std::error_code ec;
    if (!Fs::is_regular_file(k_ToolchainPath, ec) || ec)
    {
        return;
    }
    const auto k_Read = ReadBounded(k_ToolchainPath, k_MaxManifestBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        if (verifyInventory)
        {
            AddReason(report, "verify", k_ReasonSdkChanged, "cannot read toolchain.json");
            AddOrReplaceStage(report.m_Verify, {"inventory", ProbeStatus::Failed, 0, std::string(k_ReasonSdkChanged),
                                                "cannot read toolchain.json", "re-extract portable archive"});
            report.m_Verify.m_FilesVerified = false;
        }
        return;
    }
    const auto k_Parsed = Agni::Protocol::TryParseJson(k_Read.m_Text);
    if (!k_Parsed.m_Value || !k_Parsed.m_Value->IsObject())
    {
        if (verifyInventory)
        {
            AddReason(report, "verify", k_ReasonSdkChanged, "invalid toolchain.json");
            AddOrReplaceStage(report.m_Verify, {"inventory", ProbeStatus::Failed, 0, std::string(k_ReasonSdkChanged),
                                                "invalid toolchain.json", "re-extract portable archive"});
            report.m_Verify.m_FilesVerified = false;
        }
        return;
    }
    const auto& doc = *k_Parsed.m_Value;
    if (const auto* id = doc.StringAt("id"))
    {
        report.m_ToolchainId = *id;
    }
    if (const auto* mode = doc.StringAt("mode"))
    {
        report.m_HostMode = *mode;
    }
    std::string invRel = "host-files.json";
    std::string expectedInvSha;
    if (const auto* inv = doc.Get("inventory"); inv && inv->IsObject())
    {
        if (const auto* p = inv->StringAt("path"); p && !p->empty())
        {
            invRel = *p;
        }
        if (const auto* sha = inv->StringAt("sha256"))
        {
            expectedInvSha = ToLowerAscii(*sha);
        }
    }
    if (!verifyInventory)
    {
        return;
    }
    const auto k_Start = SteadyClock::now();
    if (!IsSafeSdkRelativePath(invRel))
    {
        AddReason(report, "verify", k_ReasonSysrootIncomplete, "unsafe host inventory path: " + invRel);
        AddOrReplaceStage(report.m_Verify, {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start),
                                            std::string(k_ReasonSysrootIncomplete),
                                            "unsafe host inventory path: " + invRel, "re-extract portable archive"});
        report.m_Verify.m_FilesVerified = false;
        return;
    }
    const Fs::path k_RootCanon = Fs::weakly_canonical(prefixDir, ec);
    const Fs::path k_InvPath = k_RootCanon / Fs::path(invRel);
    if (ec || !IsConfinedUnderRoot(k_RootCanon, k_InvPath, false))
    {
        AddReason(report, "verify", k_ReasonSdkChanged, invRel + " missing or escapes host root");
        AddOrReplaceStage(report.m_Verify,
                          {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start), std::string(k_ReasonSdkChanged),
                           invRel + " missing or escapes host root", "re-extract portable archive"});
        report.m_Verify.m_FilesVerified = false;
        return;
    }
    const auto k_InvRead = ReadBounded(k_InvPath, k_MaxManifestBytes);
    if (k_InvRead.m_Status != BoundedRead::Status::Ok)
    {
        AddReason(report, "verify", k_ReasonSdkChanged, "cannot read " + invRel);
        AddOrReplaceStage(report.m_Verify,
                          {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start), std::string(k_ReasonSdkChanged),
                           "cannot read " + invRel, "re-extract portable archive"});
        report.m_Verify.m_FilesVerified = false;
        return;
    }
    const std::string k_ActualInvSha = Sha256Hex(k_InvRead.m_Text);
    report.m_InventoryId = k_ActualInvSha;
    if (!expectedInvSha.empty() && k_ActualInvSha != expectedInvSha)
    {
        AddReason(report, "verify", k_ReasonSdkChanged, invRel + " SHA-256 mismatch against toolchain.json");
        AddOrReplaceStage(report.m_Verify,
                          {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start), std::string(k_ReasonSdkChanged),
                           invRel + " SHA-256 mismatch against toolchain.json", "re-extract portable archive"});
        report.m_Verify.m_FilesVerified = false;
        return;
    }
    const auto k_InvJson = Agni::Protocol::TryParseJson(k_InvRead.m_Text);
    if (!k_InvJson.m_Value || !k_InvJson.m_Value->IsObject())
    {
        AddReason(report, "verify", k_ReasonSdkChanged, invRel + " is not a valid JSON object");
        AddOrReplaceStage(report.m_Verify,
                          {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start), std::string(k_ReasonSdkChanged),
                           invRel + " is not a valid JSON object", "re-extract portable archive"});
        report.m_Verify.m_FilesVerified = false;
        return;
    }
    const auto* files = k_InvJson.m_Value->Get("files");
    if (!files || !files->IsArray())
    {
        AddReason(report, "verify", k_ReasonSdkChanged, invRel + " missing 'files' array");
        AddOrReplaceStage(report.m_Verify,
                          {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start), std::string(k_ReasonSdkChanged),
                           invRel + " missing 'files' array", "re-extract portable archive"});
        report.m_Verify.m_FilesVerified = false;
        return;
    }
    std::size_t checked = 0;
    for (const auto& entry : files->Items())
    {
        if (!entry.IsObject())
        {
            continue;
        }
        const auto* rel = entry.StringAt("path");
        const auto* sha = entry.StringAt("sha256");
        if (!rel || !sha || !IsSafeSdkRelativePath(*rel))
        {
            AddReason(report, "verify", k_ReasonSdkChanged, "malformed entry in " + invRel);
            AddOrReplaceStage(report.m_Verify, {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start),
                                                std::string(k_ReasonSdkChanged), "malformed entry in " + invRel,
                                                "re-extract portable archive"});
            report.m_Verify.m_FilesVerified = false;
            return;
        }
        const Fs::path k_File = k_RootCanon / Fs::path(*rel);
        if (!IsConfinedUnderRoot(k_RootCanon, k_File, false))
        {
            AddReason(report, "verify", k_ReasonSdkChanged, "missing or escaped host file: " + *rel);
            AddOrReplaceStage(report.m_Verify,
                              {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start),
                               std::string(k_ReasonSdkChanged), "missing or escaped host file: " + *rel,
                               "re-extract portable archive"});
            report.m_Verify.m_FilesVerified = false;
            return;
        }
        std::uint64_t actualSize = 0;
        const auto k_ActualSha = Sha256FileHex(k_File, actualSize);
        if (!k_ActualSha)
        {
            AddReason(report, "verify", k_ReasonSdkChanged, "cannot read host file: " + *rel);
            AddOrReplaceStage(report.m_Verify, {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start),
                                                std::string(k_ReasonSdkChanged), "cannot read host file: " + *rel,
                                                "re-extract portable archive"});
            report.m_Verify.m_FilesVerified = false;
            return;
        }
        if (const auto k_Sz = entry.IntegerAt("size"); k_Sz && static_cast<std::uint64_t>(*k_Sz) != actualSize)
        {
            AddReason(report, "verify", k_ReasonSdkChanged, "size mismatch for host file: " + *rel);
            AddOrReplaceStage(report.m_Verify, {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start),
                                                std::string(k_ReasonSdkChanged), "size mismatch for host file: " + *rel,
                                                "re-extract portable archive"});
            report.m_Verify.m_FilesVerified = false;
            return;
        }
        if (*k_ActualSha != ToLowerAscii(*sha))
        {
            AddReason(report, "verify", k_ReasonSdkChanged, "SHA-256 mismatch for host file: " + *rel);
            AddOrReplaceStage(report.m_Verify,
                              {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start),
                               std::string(k_ReasonSdkChanged), "SHA-256 mismatch for host file: " + *rel,
                               "re-extract portable archive"});
            report.m_Verify.m_FilesVerified = false;
            return;
        }
        ++checked;
    }
    report.m_Verify.m_FilesVerified = true;
    AddOrReplaceStage(report.m_Verify, {"inventory",
                                        ProbeStatus::Passed,
                                        ElapsedMsSince(k_Start),
                                        {},
                                        "verified " + std::to_string(checked) + " host file(s) from " + invRel,
                                        {}});
}

void VerifyFilesInventory(TargetDoctorReport& report, const Fs::path& sdkRootCanon)
{
    const auto k_Start = SteadyClock::now();
    const std::string k_InvRel =
        report.m_Sdk.m_Inventory.empty() ? std::string("files.json") : report.m_Sdk.m_Inventory;
    if (!IsSafeSdkRelativePath(k_InvRel))
    {
        AddReason(report, "verify", k_ReasonSysrootIncomplete, "unsafe inventory path: " + k_InvRel);
        report.m_Verify.m_FilesVerified = false;
        AddOrReplaceStage(report.m_Verify,
                          {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start),
                           std::string(k_ReasonSysrootIncomplete), "unsafe inventory path: " + k_InvRel,
                           "re-import a valid target SDK bundle"});
        return;
    }
    const Fs::path k_FilesJsonPath = sdkRootCanon / Fs::path(k_InvRel);
    std::error_code ec;
    if (!Fs::exists(Fs::symlink_status(k_FilesJsonPath, ec)) || ec)
    {
        AddReason(report, "verify", k_ReasonSdkChanged, k_InvRel + " inventory is missing from SDK root");
        report.m_Verify.m_FilesVerified = false;
        AddOrReplaceStage(report.m_Verify,
                          {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start), std::string(k_ReasonSdkChanged),
                           k_InvRel + " inventory is missing from SDK root", "re-import a valid target SDK bundle"});
        return;
    }
    if (!IsConfinedUnderRoot(sdkRootCanon, k_FilesJsonPath, false))
    {
        AddReason(report, "verify", k_ReasonSysrootIncomplete, k_InvRel + " escapes SDK root or is a symlink");
        report.m_Verify.m_FilesVerified = false;
        AddOrReplaceStage(report.m_Verify,
                          {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start),
                           std::string(k_ReasonSysrootIncomplete), k_InvRel + " escapes SDK root or is a symlink",
                           "re-import a valid target SDK bundle"});
        return;
    }
    const auto k_Read = ReadBounded(k_FilesJsonPath, k_MaxManifestBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        AddReason(report, "verify", k_ReasonSdkChanged, "cannot read files.json inventory");
        report.m_Verify.m_FilesVerified = false;
        AddOrReplaceStage(report.m_Verify,
                          {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start), std::string(k_ReasonSdkChanged),
                           "cannot read " + k_InvRel, "re-import a valid target SDK bundle"});
        return;
    }
    report.m_InventoryId = Sha256Hex(k_Read.m_Text);
    const auto k_Parsed = Agni::Protocol::TryParseJson(k_Read.m_Text);
    if (!k_Parsed.m_Value || !k_Parsed.m_Value->IsObject())
    {
        AddReason(report, "verify", k_ReasonSdkChanged, "files.json is not a valid JSON object");
        report.m_Verify.m_FilesVerified = false;
        AddOrReplaceStage(report.m_Verify,
                          {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start), std::string(k_ReasonSdkChanged),
                           "files.json is not a valid JSON object", "re-import a valid target SDK bundle"});
        return;
    }
    std::string dupKey;
    if (HasDuplicateKeys(*k_Parsed.m_Value, dupKey))
    {
        AddReason(report, "verify", k_ReasonSdkChanged, "files.json contains duplicate key '" + dupKey + "'");
        report.m_Verify.m_FilesVerified = false;
        AddOrReplaceStage(report.m_Verify,
                          {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start), std::string(k_ReasonSdkChanged),
                           "files.json contains duplicate key '" + dupKey + "'",
                           "re-import a valid target SDK bundle"});
        return;
    }
    const auto k_Schema = k_Parsed.m_Value->IntegerAt("schema");
    if (!k_Schema || *k_Schema != 1)
    {
        AddReason(report, "verify", k_ReasonSdkChanged, "files.json must have schema = 1");
        report.m_Verify.m_FilesVerified = false;
        AddOrReplaceStage(report.m_Verify,
                          {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start), std::string(k_ReasonSdkChanged),
                           "files.json must have schema = 1", "re-import a valid target SDK bundle"});
        return;
    }
    const auto* files = k_Parsed.m_Value->Get("files");
    if (!files || !files->IsArray() || files->Items().empty())
    {
        AddReason(report, "verify", k_ReasonSdkChanged, "files.json must contain a non-empty 'files' array");
        report.m_Verify.m_FilesVerified = false;
        AddOrReplaceStage(report.m_Verify,
                          {"inventory", ProbeStatus::Failed, ElapsedMsSince(k_Start), std::string(k_ReasonSdkChanged),
                           "files.json must contain a non-empty 'files' array", "re-import a valid target SDK bundle"});
        return;
    }
    std::set<std::string> lowerPaths;
    bool allOk = true;
    std::string firstErr;
    for (const auto& entry : files->Items())
    {
        if (!entry.IsObject())
        {
            const std::string k_Msg = "files.json entry must be an object";
            AddReason(report, "verify", k_ReasonSdkChanged, k_Msg);
            if (firstErr.empty())
            {
                firstErr = k_Msg;
            }
            allOk = false;
            continue;
        }
        const auto* relPath = entry.StringAt("path");
        const auto* expectedSha = entry.StringAt("sha256");
        const auto* kind = entry.StringAt("kind");
        if (!relPath || !expectedSha || !kind || *kind != "file" || !IsSafeSdkRelativePath(*relPath))
        {
            const std::string k_Msg = "files.json entry has invalid path, sha256, or kind (expected \"file\")";
            AddReason(report, "verify", k_ReasonSdkChanged, k_Msg);
            if (firstErr.empty())
            {
                firstErr = k_Msg;
            }
            allOk = false;
            continue;
        }
        if (!lowerPaths.insert(ToLowerAscii(*relPath)).second)
        {
            const std::string k_Msg = "files.json case collision: " + *relPath;
            AddReason(report, "verify", k_ReasonSysrootIncomplete, k_Msg);
            if (firstErr.empty())
            {
                firstErr = k_Msg;
            }
            allOk = false;
            continue;
        }
        ++report.m_Sdk.m_FilesChecked;
        const Fs::path k_File = sdkRootCanon / Fs::path(*relPath);
        if (!IsConfinedUnderRoot(sdkRootCanon, k_File, false))
        {
            const std::string k_Msg = "file missing or escaped SDK root: " + *relPath;
            AddReason(report, "verify", k_ReasonSdkChanged, k_Msg);
            if (firstErr.empty())
            {
                firstErr = k_Msg;
            }
            allOk = false;
            continue;
        }
        std::uint64_t actualSize = 0;
        const auto k_ActualSha = Sha256FileHex(k_File, actualSize);
        if (!k_ActualSha)
        {
            const std::string k_Msg = "cannot read SDK file: " + *relPath;
            AddReason(report, "verify", k_ReasonSdkChanged, k_Msg);
            if (firstErr.empty())
            {
                firstErr = k_Msg;
            }
            allOk = false;
            continue;
        }
        if (const auto k_ExpectedSize = entry.IntegerAt("size");
            k_ExpectedSize && static_cast<std::uint64_t>(*k_ExpectedSize) != actualSize)
        {
            const std::string k_Msg = "size mismatch for SDK file: " + *relPath;
            AddReason(report, "verify", k_ReasonSdkChanged, k_Msg);
            if (firstErr.empty())
            {
                firstErr = k_Msg;
            }
            allOk = false;
            continue;
        }
        if (ToLowerAscii(*expectedSha) != *k_ActualSha)
        {
            const std::string k_Msg = "SHA256 mismatch for SDK file: " + *relPath;
            AddReason(report, "verify", k_ReasonSdkChanged, k_Msg);
            if (firstErr.empty())
            {
                firstErr = k_Msg;
            }
            allOk = false;
            continue;
        }
        ++report.m_Sdk.m_FilesOk;
    }
    report.m_Verify.m_FilesVerified = allOk;
    report.m_Sdk.m_Verified = allOk;
    AddOrReplaceStage(report.m_Verify,
                      {"inventory", allOk ? ProbeStatus::Passed : ProbeStatus::Failed, ElapsedMsSince(k_Start),
                       allOk ? std::string{} : std::string(k_ReasonSdkChanged),
                       allOk ? ("verified " + std::to_string(report.m_Sdk.m_FilesOk) + "/" +
                                std::to_string(report.m_Sdk.m_FilesChecked) + " SDK file(s)")
                             : firstErr,
                       allOk ? std::string{} : "re-import or repair target SDK bundle"});
}

// Runs the real Agni compile -> link -> machine_check -> run probe inside a neutral
// private temporary directory with isolated caches, daemon disabled, and recursion guard.
void RunAgniPipelineProbe(TargetDoctorReport& report, const TargetDescription& target,
                          const DoctorVerifyOptions& options, bool isHost)
{
    const auto k_Guard = TryEnvironmentValue(std::string(k_DoctorProbeGuardEnv).c_str());
    if (k_Guard && *k_Guard && **k_Guard == "1")
    {
        AddOrReplaceStage(report.m_Verify, {"compile",
                                            ProbeStatus::Skipped,
                                            0,
                                            "recursive_probe_guard",
                                            "already executing inside AGNI_DOCTOR_PROBE=1",
                                            {}});
        AddOrReplaceStage(report.m_Verify, {"link",
                                            ProbeStatus::Skipped,
                                            0,
                                            "recursive_probe_guard",
                                            "already executing inside AGNI_DOCTOR_PROBE=1",
                                            {}});
        AddOrReplaceStage(report.m_Verify, {"machine_check",
                                            ProbeStatus::Skipped,
                                            0,
                                            "recursive_probe_guard",
                                            "already executing inside AGNI_DOCTOR_PROBE=1",
                                            {}});
        AddOrReplaceStage(report.m_Verify, {"run",
                                            ProbeStatus::Skipped,
                                            0,
                                            "recursive_probe_guard",
                                            "already executing inside AGNI_DOCTOR_PROBE=1",
                                            {}});
        report.m_Verify.m_LinkProbe = "skipped";
        report.m_Verify.m_Detail = "skipped recursive probe under AGNI_DOCTOR_PROBE=1";
        return;
    }

    Fs::path agniExe = options.m_AgniExecutable;
    if (agniExe.empty())
    {
        if (const auto k_Self = TryExecutablePath(); k_Self)
        {
            agniExe = *k_Self;
        }
    }
    std::error_code ec;
    if (agniExe.empty() || !Fs::is_regular_file(agniExe, ec) || ec)
    {
        AddOrReplaceStage(report.m_Verify,
                          {"compile", ProbeStatus::Unavailable, 0, std::string(k_ReasonToolMissing),
                           "cannot locate running agni executable", "invoke via installed agni binary"});
        AddOrReplaceStage(report.m_Verify,
                          {"link", ProbeStatus::Unavailable, 0, std::string(k_ReasonToolMissing),
                           "cannot locate running agni executable", "invoke via installed agni binary"});
        AddOrReplaceStage(report.m_Verify,
                          {"machine_check", ProbeStatus::Skipped, 0, std::string(k_ReasonToolMissing), {}, {}});
        AddOrReplaceStage(report.m_Verify, {"run", ProbeStatus::Skipped, 0, std::string(k_ReasonToolMissing), {}, {}});
        report.m_Verify.m_LinkProbe = "failed";
        report.m_Verify.m_Detail = "cannot locate running agni executable for probe";
        AddReason(report, "verify", k_ReasonToolMissing, report.m_Verify.m_Detail);
        return;
    }

    const Fs::path k_ProbeDir = MakeTempProbeDir();
    if (k_ProbeDir.empty())
    {
        AddOrReplaceStage(report.m_Verify, {"compile", ProbeStatus::Failed, 0, std::string(k_ReasonUnsupportedMode),
                                            "failed to create temp directory", "check TEMP/TMPDIR permissions"});
        AddOrReplaceStage(report.m_Verify, {"link", ProbeStatus::Failed, 0, std::string(k_ReasonUnsupportedMode),
                                            "failed to create temp directory", "check TEMP/TMPDIR permissions"});
        report.m_Verify.m_LinkProbe = "failed";
        report.m_Verify.m_Detail = "failed to create private temp directory for doctor probe";
        AddReason(report, "verify", k_ReasonUnsupportedMode, report.m_Verify.m_Detail);
        return;
    }
    const TempDirGuard k_Cleanup(k_ProbeDir);

    const Fs::path k_HomeDir = k_ProbeDir / "home";
    const Fs::path k_StdCacheDir = k_ProbeDir / "std-cache";
    const Fs::path k_PartCacheDir = k_ProbeDir / "parts";
    const Fs::path k_WorkDir = k_ProbeDir / "work";
    const Fs::path k_ObjDir = k_ProbeDir / "obj";
    Fs::create_directories(k_HomeDir, ec);
    Fs::create_directories(k_StdCacheDir, ec);
    Fs::create_directories(k_PartCacheDir, ec);
    Fs::create_directories(k_WorkDir, ec);
    Fs::create_directories(k_ObjDir, ec);

    const Fs::path k_Src = k_WorkDir / "probe.agni";
    const Fs::path k_Exe = k_WorkDir / (std::string_view(target.m_Os) == "windows" ? "probe.exe" : "probe");
    if (const auto k_Wr = TryWriteWholeFile(k_Src, k_AgniProbeSource); !k_Wr)
    {
        AddOrReplaceStage(report.m_Verify,
                          {"compile", ProbeStatus::Failed, 0, std::string(k_ReasonOutputConflict),
                           "cannot write probe source: " + k_Wr.error(), "check TEMP/TMPDIR permissions"});
        report.m_Verify.m_LinkProbe = "failed";
        report.m_Verify.m_Detail = "cannot write probe source: " + k_Wr.error();
        return;
    }

    // Inherit explicit toolchain overrides (e.g. AGNI_LLD / AGNI_CLANG / AGNI_LLVM_LIBRARY)
    // so deliberately broken/disabled tools MUST fail the real link probe.
    const std::vector<std::pair<std::string, std::string>> k_ProbeEnv = {
        {"AGNI_HOME", PathToUtf8(k_HomeDir)},
        {"AGNI_STD_CACHE", PathToUtf8(k_StdCacheDir)},
        {"AGNI_PARTITION_CACHE", PathToUtf8(k_PartCacheDir)},
        {"AGNI_DAEMON", "off"},
        {std::string(k_DoctorProbeGuardEnv), "1"},
    };

    const auto k_AppendTargetArgs = [&](std::vector<std::string>& args)
    {
        args.emplace_back("--target");
        args.push_back(target.m_Name);
        if (!report.m_Sdk.m_Path.empty())
        {
            args.emplace_back("--target-sdk");
            args.push_back(PathToUtf8(report.m_Sdk.m_Path));
        }
    };

    // 1. Compile stage (real LLVM-backed release object emission).
    const auto k_CompileStart = SteadyClock::now();
    std::vector<std::string> compileArgs = {
        PathToUtf8(agniExe), "build",        PathToUtf8(k_Src),          "--release", "--backend=llvm",
        "--emit-obj",        "--cache-root", PathToUtf8(k_PartCacheDir), "-o",        PathToUtf8(k_ObjDir),
    };
    k_AppendTargetArgs(compileArgs);
    const auto k_CompileRes = TryCaptureProcess(compileArgs, k_MaxProbeStderrBytes, false, options.m_BuildTimeoutMs,
                                                nullptr, nullptr, &k_ProbeEnv);
    const auto k_CompileMs = ElapsedMsSince(k_CompileStart);
    if (!k_CompileRes || k_CompileRes->m_ExitCode != 0)
    {
        const std::string k_Err =
            k_CompileRes ? TrimExcerpt(k_CompileRes->m_Err.empty() ? k_CompileRes->m_Out : k_CompileRes->m_Err)
                         : k_CompileRes.error();
        const std::string k_Combined =
            k_CompileRes ? (k_CompileRes->m_Out + "\n" + k_CompileRes->m_Err) : k_CompileRes.error();
        const std::string k_Reason = k_Combined.find("E9000") != std::string::npos
                                         ? std::string(k_ReasonToolMissing)
                                         : std::string(k_ReasonSysrootIncomplete);
        AddOrReplaceStage(report.m_Verify, {"compile", ProbeStatus::Failed, k_CompileMs, k_Reason, k_Err,
                                            "inspect compiler/LLVM configuration and run with --format json"});
        AddOrReplaceStage(report.m_Verify,
                          {"link", ProbeStatus::Skipped, 0, k_Reason, "skipped because compile stage failed", {}});
        AddOrReplaceStage(
            report.m_Verify,
            {"machine_check", ProbeStatus::Skipped, 0, k_Reason, "skipped because compile stage failed", {}});
        AddOrReplaceStage(report.m_Verify,
                          {"run", ProbeStatus::Skipped, 0, k_Reason, "skipped because compile stage failed", {}});
        report.m_Verify.m_LinkProbe = "failed";
        report.m_Verify.m_Detail = "compile probe failed: " + k_Err;
        AddReason(report, "verify", k_Reason, report.m_Verify.m_Detail);
        return;
    }
    AddOrReplaceStage(report.m_Verify,
                      {"compile", ProbeStatus::Passed, k_CompileMs, {}, "std::math release LLVM emit-obj ok", {}});

    // 2. Link stage (real LLVM-backed release executable build + link).
    const auto k_LinkStart = SteadyClock::now();
    std::vector<std::string> linkArgs = {
        PathToUtf8(agniExe),        "build", PathToUtf8(k_Src), "--release", "--backend=llvm", "--cache-root",
        PathToUtf8(k_PartCacheDir), "-o",    PathToUtf8(k_Exe),
    };
    k_AppendTargetArgs(linkArgs);
    const auto k_LinkRes = TryCaptureProcess(linkArgs, k_MaxProbeStderrBytes, false, options.m_BuildTimeoutMs, nullptr,
                                             nullptr, &k_ProbeEnv);
    const auto k_LinkMs = ElapsedMsSince(k_LinkStart);
    if (!k_LinkRes || k_LinkRes->m_ExitCode != 0 || !Fs::is_regular_file(k_Exe, ec) || ec)
    {
        const std::string k_Err =
            k_LinkRes ? TrimExcerpt(k_LinkRes->m_Err.empty() ? k_LinkRes->m_Out : k_LinkRes->m_Err) : k_LinkRes.error();
        const std::string k_Combined = k_LinkRes ? (k_LinkRes->m_Out + "\n" + k_LinkRes->m_Err) : k_LinkRes.error();
        const std::string k_Reason =
            (k_Combined.find("E9000") != std::string::npos || k_Combined.find("lld") != std::string::npos ||
             k_Combined.find("linker") != std::string::npos)
                ? std::string(k_ReasonToolMissing)
                : std::string(k_ReasonSysrootIncomplete);
        report.m_Link.m_Executable = false;
        AddOrReplaceStage(report.m_Verify, {"link", ProbeStatus::Failed, k_LinkMs, k_Reason, k_Err,
                                            "verify linker (ld.lld/lld-link), runtime library, and target SDK"});
        AddOrReplaceStage(
            report.m_Verify,
            {"machine_check", ProbeStatus::Skipped, 0, k_Reason, "skipped because link stage failed", {}});
        AddOrReplaceStage(report.m_Verify,
                          {"run", ProbeStatus::Skipped, 0, k_Reason, "skipped because link stage failed", {}});
        report.m_Verify.m_LinkProbe = "failed";
        report.m_Verify.m_Detail = "link probe failed: " + k_Err;
        AddReason(report, "link.executable", k_Reason, report.m_Verify.m_Detail);
        return;
    }
    AddOrReplaceStage(report.m_Verify, {"link", ProbeStatus::Passed, k_LinkMs, {}, "linked release executable", {}});

    // 3. Machine header check (ELF64 e_machine or PE32+ Machine).
    const auto k_MachStart = SteadyClock::now();
    std::string machineDetail;
    const bool k_MachOk = CheckBinaryMachineFile(k_Exe, target, machineDetail);
    const auto k_MachMs = ElapsedMsSince(k_MachStart);
    if (!k_MachOk)
    {
        report.m_Link.m_Executable = false;
        AddOrReplaceStage(report.m_Verify,
                          {"machine_check", ProbeStatus::Failed, k_MachMs, std::string(k_ReasonWrongMachine),
                           machineDetail, "verify target SDK and linker architecture match " + report.m_Target});
        AddOrReplaceStage(report.m_Verify, {"run",
                                            ProbeStatus::Skipped,
                                            0,
                                            std::string(k_ReasonWrongMachine),
                                            "skipped because machine_check failed",
                                            {}});
        report.m_Verify.m_LinkProbe = "failed";
        report.m_Verify.m_Detail = machineDetail;
        AddReason(report, "link.executable", k_ReasonWrongMachine, machineDetail);
        return;
    }
    AddOrReplaceStage(report.m_Verify, {"machine_check", ProbeStatus::Passed, k_MachMs, {}, machineDetail, {}});
    if (report.m_Verify.m_LinkProbe != "failed")
    {
        report.m_Verify.m_LinkProbe = "passed";
    }

    // 4. Execution stage (local execution when CanRunOnHost(target); explicit runner otherwise).
    const auto k_RunStart = SteadyClock::now();
    if (isHost)
    {
        const auto k_RunRes =
            TryCaptureProcess({PathToUtf8(k_Exe)}, k_MaxProbeStderrBytes, false, options.m_RunTimeoutMs, nullptr,
                              nullptr, &k_ProbeEnv, nullptr, false, true);
        const auto k_RunMs = ElapsedMsSince(k_RunStart);
        if (!k_RunRes)
        {
            AddOrReplaceStage(report.m_Verify,
                              {"run", ProbeStatus::Failed, k_RunMs, std::string(k_ReasonUnsupportedMode),
                               k_RunRes.error(), "check OS loader, runtime DLLs, and antivirus policy"});
            report.m_Verify.m_Detail = "native probe execution failed: " + k_RunRes.error();
            AddReason(report, "execution", k_ReasonUnsupportedMode, report.m_Verify.m_Detail);
            return;
        }
        if (k_RunRes->m_ExitCode != k_ExpectedProbeExitCode)
        {
            const std::string k_Detail = "expected exit code 42, got " + std::to_string(k_RunRes->m_ExitCode) +
                                         (k_RunRes->m_Err.empty() ? "" : (": " + TrimExcerpt(k_RunRes->m_Err)));
            AddOrReplaceStage(report.m_Verify,
                              {"run", ProbeStatus::Failed, k_RunMs, std::string(k_ReasonUnsupportedMode), k_Detail,
                               "inspect runtime execution failure"});
            report.m_Verify.m_Detail = k_Detail;
            AddReason(report, "execution", k_ReasonUnsupportedMode, k_Detail);
            return;
        }
        AddOrReplaceStage(report.m_Verify,
                          {"run", ProbeStatus::Passed, k_RunMs, {}, "native std::math probe exited with 42", {}});
        report.m_Verify.m_Detail = "compile, link, machine_check, and native run (exit 42) passed";
        return;
    }

    // Foreign target execution.
    std::string runner = options.m_RunnerPath;
    if (runner.empty())
    {
        if (const auto* qemu = FindTool(report.m_Tools, "qemu-aarch64"); qemu && !qemu->m_Path.empty())
        {
            runner = qemu->m_Path;
        }
    }
    if (runner.empty())
    {
        if (options.m_RunRequested)
        {
            AddOrReplaceStage(report.m_Verify,
                              {"run", ProbeStatus::Failed, ElapsedMsSince(k_RunStart),
                               std::string(k_ReasonRunnerMissing), "execution requested but no runner configured",
                               "pass --runner PATH or omit run requirement"});
            report.m_Verify.m_Detail = "foreign execution requested without configured runner";
            AddReason(report, "execution", k_ReasonRunnerMissing, report.m_Verify.m_Detail);
        }
        else
        {
            AddOrReplaceStage(report.m_Verify,
                              {"run", ProbeStatus::Skipped, ElapsedMsSince(k_RunStart),
                               std::string(k_ReasonRunnerMissing), "foreign target has no configured runner",
                               "pass --runner PATH to execute foreign probe"});
            report.m_Verify.m_Detail = "foreign compile, link, and machine_check passed; run skipped (no runner)";
        }
        return;
    }
    std::vector<std::string> runArgs = {runner};
    const std::string k_RunnerLeaf = ToLowerAscii(PathToUtf8(Utf8ToPath(runner).filename()));
    if (k_RunnerLeaf.starts_with("qemu-") && !report.m_Sdk.m_Path.empty() && !report.m_Sdk.m_Sysroot.empty())
    {
        runArgs.emplace_back("-L");
        runArgs.push_back(PathToUtf8(report.m_Sdk.m_Path / report.m_Sdk.m_Sysroot));
    }
    runArgs.push_back(PathToUtf8(k_Exe));
    const auto k_RunRes = TryCaptureProcess(runArgs, k_MaxProbeStderrBytes, false, options.m_RunTimeoutMs, nullptr,
                                            nullptr, &k_ProbeEnv, nullptr, false, true);
    const auto k_RunMs = ElapsedMsSince(k_RunStart);
    if (!k_RunRes || k_RunRes->m_ExitCode != k_ExpectedProbeExitCode)
    {
        const std::string k_Detail =
            k_RunRes ? ("runner exited with " + std::to_string(k_RunRes->m_ExitCode) + " (expected 42)" +
                        (k_RunRes->m_Err.empty() ? "" : (": " + TrimExcerpt(k_RunRes->m_Err))))
                     : k_RunRes.error();
        AddOrReplaceStage(report.m_Verify, {"run", ProbeStatus::Failed, k_RunMs, std::string(k_ReasonUnsupportedMode),
                                            k_Detail, "verify configured runner supports " + report.m_Target});
        report.m_Verify.m_Detail = k_Detail;
        AddReason(report, "execution", k_ReasonUnsupportedMode, k_Detail);
        return;
    }
    AddOrReplaceStage(report.m_Verify,
                      {"run", ProbeStatus::Passed, k_RunMs, {}, "foreign probe via runner exited with 42", {}});
    report.m_Verify.m_Detail = "foreign compile, link, machine_check, and runner execution (exit 42) passed";
}

void RunVerifyLinkProbe(TargetDoctorReport& report, const TargetDescription& target, const Fs::path& sdkRootCanon)
{
    const auto* clang = FindTool(report.m_Tools, "clang");
    const auto* lld = FindTool(report.m_Tools, "ld.lld");
    const auto* ar = FindTool(report.m_Tools, "llvm-ar");
    if (!clang || clang->m_Path.empty())
    {
        report.m_Verify.m_LinkProbe = "failed";
        report.m_Verify.m_Detail = "clang unavailable for link probe";
        AddReason(report, "verify", k_ReasonToolMissing, report.m_Verify.m_Detail);
        return;
    }
    const Fs::path k_ProbeDir = MakeTempProbeDir();
    if (k_ProbeDir.empty())
    {
        report.m_Verify.m_LinkProbe = "failed";
        report.m_Verify.m_Detail = "failed to create private temp directory for link probe";
        AddReason(report, "verify", k_ReasonUnsupportedMode, report.m_Verify.m_Detail);
        return;
    }
    const TempDirGuard k_Cleanup(k_ProbeDir);
    const Fs::path k_Src = k_ProbeDir / "probe.c";
    const Fs::path k_Obj = k_ProbeDir / "probe.o";
    const Fs::path k_Exe = k_ProbeDir / "probe_exe";
    const Fs::path k_Dso = k_ProbeDir / "libprobe.so";
    const Fs::path k_Lib = k_ProbeDir / "libprobe.a";
    const std::string k_Source = "int agni_probe(void) { return 42; }\n"
                                 "int main(void) { return agni_probe() - 42; }\n";
    if (const auto k_Wr = TryWriteWholeFile(k_Src, k_Source); !k_Wr)
    {
        report.m_Verify.m_LinkProbe = "failed";
        report.m_Verify.m_Detail = "cannot write probe source: " + k_Wr.error();
        return;
    }
    const std::string k_Sysroot = (sdkRootCanon / report.m_Sdk.m_Sysroot).string();
    const std::vector<std::string> k_CompileArgs = {clang->m_Path,
                                                    "--no-default-config",
                                                    "--target=" + std::string(target.m_LlvmTriple),
                                                    "--sysroot=" + k_Sysroot,
                                                    "-fPIC",
                                                    "-c",
                                                    k_Src.string(),
                                                    "-o",
                                                    k_Obj.string()};
    const auto k_CompileRes = TryCaptureProcess(k_CompileArgs, k_MaxProbeStderrBytes, false, 30000);
    if (!k_CompileRes || k_CompileRes->m_ExitCode != 0)
    {
        report.m_Objects = false;
        report.m_Link = {false, false, false};
        report.m_Verify.m_LinkProbe = "failed";
        report.m_Verify.m_Detail = k_CompileRes ? TrimLine(k_CompileRes->m_Err) : k_CompileRes.error();
        AddReason(report, "objects", k_ReasonSysrootIncomplete, "compile probe failed: " + report.m_Verify.m_Detail);
        return;
    }
    std::string machineDetail;
    if (!CheckBinaryMachineFile(k_Obj, target, machineDetail))
    {
        report.m_Objects = false;
        report.m_Link = {false, false, false};
        report.m_Verify.m_LinkProbe = "failed";
        report.m_Verify.m_Detail = machineDetail;
        AddReason(report, "objects", k_ReasonWrongMachine, machineDetail);
        return;
    }
    bool allPassed = true;
    if (ar && !ar->m_Path.empty())
    {
        const auto k_ArRes = TryCaptureProcess({ar->m_Path, "rcsD", k_Lib.string(), k_Obj.string()},
                                               k_MaxProbeStderrBytes, false, 30000);
        if (!k_ArRes || k_ArRes->m_ExitCode != 0)
        {
            report.m_Link.m_Static = false;
            allPassed = false;
            AddReason(report, "link.static", k_ReasonToolMissing,
                      "llvm-ar probe failed: " + (k_ArRes ? TrimLine(k_ArRes->m_Err) : k_ArRes.error()));
        }
    }
    if (lld && !lld->m_Path.empty())
    {
        const auto k_FindCrt = [&](std::string_view name) -> std::string
        {
            std::error_code ec;
            for (const auto& libRel : report.m_Sdk.m_LibraryRoots)
            {
                const Fs::path k_Candidate = sdkRootCanon / Fs::path(libRel) / std::string(name);
                if (IsConfinedUnderRoot(sdkRootCanon, k_Candidate, true) && Fs::is_regular_file(k_Candidate, ec) && !ec)
                {
                    return k_Candidate.string();
                }
            }
            return {};
        };
        const std::string k_Scrt1 = k_FindCrt("Scrt1.o");
        const std::string k_Crti = k_FindCrt("crti.o");
        const std::string k_CrtBeginS = k_FindCrt("crtbeginS.o");
        const std::string k_CrtEndS = k_FindCrt("crtendS.o");
        const std::string k_Crtn = k_FindCrt("crtn.o");
        const bool k_HasExeCrt =
            !k_Scrt1.empty() && !k_Crti.empty() && !k_CrtBeginS.empty() && !k_CrtEndS.empty() && !k_Crtn.empty();
        const bool k_HasDsoCrt = !k_Crti.empty() && !k_CrtBeginS.empty() && !k_CrtEndS.empty() && !k_Crtn.empty();

        std::vector<std::string> exeArgs = {clang->m_Path, "--no-default-config",
                                            "--target=" + std::string(target.m_LlvmTriple), "--sysroot=" + k_Sysroot,
                                            "--ld-path=" + lld->m_Path};
        for (const auto& libRel : report.m_Sdk.m_LibraryRoots)
        {
            exeArgs.push_back("-L" + (sdkRootCanon / Fs::path(libRel)).string());
        }
        if (k_HasExeCrt)
        {
            exeArgs.emplace_back("-nostdlib");
            exeArgs.emplace_back("-pie");
            if (!report.m_Sdk.m_Interpreter.empty())
            {
                exeArgs.push_back("-Wl,-dynamic-linker," + report.m_Sdk.m_Interpreter);
            }
            exeArgs.push_back(k_Scrt1);
            exeArgs.push_back(k_Crti);
            exeArgs.push_back(k_CrtBeginS);
            exeArgs.push_back(k_Obj.string());
            exeArgs.emplace_back("-Wl,--start-group");
            exeArgs.emplace_back("-lc");
            exeArgs.emplace_back("-lgcc");
            exeArgs.emplace_back("-Wl,--end-group");
            exeArgs.push_back(k_CrtEndS);
            exeArgs.push_back(k_Crtn);
        }
        else
        {
            exeArgs.emplace_back("-pie");
            exeArgs.push_back(k_Obj.string());
        }
        exeArgs.emplace_back("-o");
        exeArgs.push_back(k_Exe.string());
        const auto k_ExeRes = TryCaptureProcess(exeArgs, k_MaxProbeStderrBytes, false, 30000);
        if (!k_ExeRes || k_ExeRes->m_ExitCode != 0)
        {
            report.m_Link.m_Executable = false;
            allPassed = false;
            AddReason(report, "link.executable", k_ReasonSysrootIncomplete,
                      "executable link probe failed: " + (k_ExeRes ? TrimLine(k_ExeRes->m_Err) : k_ExeRes.error()));
        }
        else if (!CheckBinaryMachineFile(k_Exe, target, machineDetail))
        {
            report.m_Link.m_Executable = false;
            allPassed = false;
            AddReason(report, "link.executable", k_ReasonWrongMachine, machineDetail);
        }
        std::vector<std::string> dsoArgs = {clang->m_Path, "--no-default-config",
                                            "--target=" + std::string(target.m_LlvmTriple), "--sysroot=" + k_Sysroot,
                                            "--ld-path=" + lld->m_Path};
        for (const auto& libRel : report.m_Sdk.m_LibraryRoots)
        {
            dsoArgs.push_back("-L" + (sdkRootCanon / Fs::path(libRel)).string());
        }
        if (k_HasDsoCrt)
        {
            dsoArgs.emplace_back("-nostdlib");
            dsoArgs.emplace_back("-shared");
            dsoArgs.emplace_back("-Wl,-soname,libprobe.so");
            dsoArgs.push_back(k_Crti);
            dsoArgs.push_back(k_CrtBeginS);
            dsoArgs.push_back(k_Obj.string());
            dsoArgs.emplace_back("-Wl,--start-group");
            dsoArgs.emplace_back("-lc");
            dsoArgs.emplace_back("-lgcc");
            dsoArgs.emplace_back("-Wl,--end-group");
            dsoArgs.push_back(k_CrtEndS);
            dsoArgs.push_back(k_Crtn);
        }
        else
        {
            dsoArgs.emplace_back("-shared");
            dsoArgs.emplace_back("-Wl,-soname,libprobe.so");
            dsoArgs.push_back(k_Obj.string());
        }
        dsoArgs.emplace_back("-o");
        dsoArgs.push_back(k_Dso.string());
        const auto k_DsoRes = TryCaptureProcess(dsoArgs, k_MaxProbeStderrBytes, false, 30000);
        if (!k_DsoRes || k_DsoRes->m_ExitCode != 0)
        {
            report.m_Link.m_Shared = false;
            allPassed = false;
            AddReason(report, "link.shared", k_ReasonSysrootIncomplete,
                      "shared link probe failed: " + (k_DsoRes ? TrimLine(k_DsoRes->m_Err) : k_DsoRes.error()));
        }
        else if (!CheckBinaryMachineFile(k_Dso, target, machineDetail))
        {
            report.m_Link.m_Shared = false;
            allPassed = false;
            AddReason(report, "link.shared", k_ReasonWrongMachine, machineDetail);
        }
    }
    else
    {
        report.m_Link.m_Executable = false;
        report.m_Link.m_Shared = false;
        allPassed = false;
    }
    report.m_Verify.m_LinkProbe = allPassed ? "passed" : "failed";
}

auto ComputeVerifyPassed(const TargetDoctorReport& report, bool isHost, bool runRequested) -> bool
{
    if (!report.m_Verify.m_FilesVerified)
    {
        return false;
    }
    if (report.m_Verify.m_LinkProbe != "passed")
    {
        return false;
    }
    if (!report.m_Verify.m_Stages.empty())
    {
        const auto* inv = report.m_Verify.FindStage("inventory");
        if (inv && (inv->m_Status == ProbeStatus::Failed || inv->m_Status == ProbeStatus::Unavailable))
        {
            return false;
        }
        if (const auto* compile = report.m_Verify.FindStage("compile");
            compile && compile->m_Status != ProbeStatus::Passed)
        {
            return false;
        }
        if (const auto* link = report.m_Verify.FindStage("link"); link && link->m_Status != ProbeStatus::Passed)
        {
            return false;
        }
        if (const auto* mach = report.m_Verify.FindStage("machine_check");
            mach && mach->m_Status != ProbeStatus::Passed)
        {
            return false;
        }
        if (const auto* run = report.m_Verify.FindStage("run"))
        {
            if (isHost || runRequested)
            {
                if (run->m_Status != ProbeStatus::Passed)
                {
                    return false;
                }
            }
            else if (run->m_Status == ProbeStatus::Failed || run->m_Status == ProbeStatus::Unavailable)
            {
                return false;
            }
        }
    }
    return true;
}

auto TargetCapabilitiesSummaryJson(const TargetDoctorReport& r) -> std::string
{
    std::string out = "{\"check\":";
    out += r.m_Check ? "true" : "false";
    out += ",\"objects\":";
    out += r.m_Objects ? "true" : "false";
    out += ",\"link\":{\"executable\":";
    out += r.m_Link.m_Executable ? "true" : "false";
    out += ",\"static\":";
    out += r.m_Link.m_Static ? "true" : "false";
    out += ",\"shared\":";
    out += r.m_Link.m_Shared ? "true" : "false";
    out += "},\"execution\":{\"direct\":";
    out += r.m_Execution.m_Direct ? "true" : "false";
    out += ",\"runner\":";
    out += Agni::Support::JsonString(r.m_Execution.m_Runner);
    out += "},\"sdk_required\":";
    out += (r.m_Provider != TargetProvider::HostNative) ? "true" : "false";
    out += ",\"sdk_present\":";
    out += !r.m_Sdk.m_Path.empty() && r.m_Sdk.m_Schema.has_value() ? "true" : "false";
    out += ",\"provider\":";
    out += Agni::Support::JsonString(TargetProviderName(r.m_Provider));
    out += ",\"reasons\":[";
    for (std::size_t i = 0; i < r.m_Reasons.size(); ++i)
    {
        if (i > 0)
        {
            out += ',';
        }
        out += "{\"operation\":" + Agni::Support::JsonString(r.m_Reasons[i].m_Operation) +
               ",\"reason\":" + Agni::Support::JsonString(r.m_Reasons[i].m_Reason) + '}';
    }
    out += "]}";
    return out;
}

auto FormatInstalledSdkListJson(const std::vector<InstalledSdkEntry>& entries) -> std::string
{
    std::string out = "{\"schema\":1,\"sdks\":[";
    for (std::size_t i = 0; i < entries.size(); ++i)
    {
        if (i > 0)
        {
            out += ',';
        }
        const auto& e = entries[i];
        out += "{\"profile\":" + Agni::Support::JsonString(e.m_Profile) +
               ",\"id\":" + Agni::Support::JsonString(e.m_Id) +
               ",\"manifest_id\":" + Agni::Support::JsonString(e.m_ManifestId) +
               ",\"source\":" + Agni::Support::JsonString(InstalledSdkSourceName(e.m_Source)) +
               ",\"active\":" + (e.m_Active ? "true" : "false") + ",\"verified\":" + (e.m_Verified ? "true" : "false") +
               ",\"compatible\":" + (e.m_Compatible ? "true" : "false") +
               ",\"runtime_abi\":" + Agni::Support::JsonString(e.m_RuntimeAbi) +
               ",\"toolchain_id\":" + Agni::Support::JsonString(e.m_ToolchainId) +
               ",\"triple\":" + Agni::Support::JsonString(e.m_Triple) +
               ",\"path\":" + Agni::Support::JsonString(e.m_Path.generic_string()) + '}';
    }
    out += "]}\n";
    return out;
}

auto FormatStoreErrorJson(const TargetStoreError& err) -> std::string
{
    return "{\"ok\":false,\"reason\":" + Agni::Support::JsonString(err.m_Reason) +
           ",\"detail\":" + Agni::Support::JsonString(err.m_Detail) +
           ",\"remediation\":" + Agni::Support::JsonString(err.m_Remediation) + "}\n";
}

auto WantJsonFlag(std::span<const char* const> arguments, std::size_t startIdx) -> bool
{
    for (std::size_t i = startIdx; i < arguments.size(); ++i)
    {
        const std::string_view k_Arg = arguments[i];
        if (k_Arg == "--json" || k_Arg == "--format=json" ||
            (k_Arg == "--format" && i + 1 < arguments.size() && std::string_view(arguments[i + 1]) == "json"))
        {
            return true;
        }
    }
    return false;
}

} // namespace

auto SdkSourceName(SdkSource source) noexcept -> std::string_view
{
    switch (source)
    {
    case SdkSource::None:
        return "none";
    case SdkSource::Cli:
        return "cli";
    case SdkSource::Env:
        return "env";
    case SdkSource::UserStore:
        return "user_store";
    case SdkSource::Conventional:
        return "conventional";
    }
    return "none";
}

auto TargetProviderName(TargetProvider provider) noexcept -> std::string_view
{
    switch (provider)
    {
    case TargetProvider::HostNative:
        return "host_native";
    case TargetProvider::ExternalSdk:
        return "external_sdk";
    case TargetProvider::Unavailable:
        return "unavailable";
    }
    return "unavailable";
}

auto ProbeStatusName(ProbeStatus status) noexcept -> std::string_view
{
    switch (status)
    {
    case ProbeStatus::Passed:
        return "passed";
    case ProbeStatus::Failed:
        return "failed";
    case ProbeStatus::Skipped:
        return "skipped";
    case ProbeStatus::Unavailable:
        return "unavailable";
    }
    return "unavailable";
}

auto TargetVerifyStatus::FindStage(std::string_view name) const noexcept -> const TargetProbeStage*
{
    for (const auto& s : m_Stages)
    {
        if (s.m_Name == name)
        {
            return &s;
        }
    }
    return nullptr;
}

auto TargetDoctorReport::HasReason(std::string_view reason) const -> bool
{
    return std::any_of(m_Reasons.begin(), m_Reasons.end(),
                       [reason](const TargetReason& r)
                       {
                           return r.m_Reason == reason;
                       });
}

auto TargetDoctorReport::PrimaryReasonFor(std::string_view operation) const -> const TargetReason*
{
    for (const auto& r : m_Reasons)
    {
        if (r.m_Operation == operation)
        {
            return &r;
        }
    }
    return nullptr;
}

auto TargetDoctorReport::FirstReason(std::string_view operation) const -> std::string
{
    if (!operation.empty())
    {
        if (const auto* r = PrimaryReasonFor(operation))
        {
            return r->m_Reason;
        }
    }
    if (!m_Reasons.empty())
    {
        return m_Reasons.front().m_Reason;
    }
    return {};
}

auto TargetDoctorReport::Ok(bool requireVerify) const -> bool
{
    const bool k_LinkOk = m_Link.m_Executable && m_Link.m_Static && m_Link.m_Shared;
    if (!m_Check || !m_Objects || !k_LinkOk)
    {
        return false;
    }
    if (requireVerify && !m_Verify.m_Passed)
    {
        return false;
    }
    return true;
}

auto HostOsName() noexcept -> std::string_view
{
#ifdef _WIN32
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

auto IsHostTarget(const TargetDescription& target) noexcept -> bool
{
    return Agni::IsHostTarget(target);
}

auto AllowsHostCpu(const TargetDescription& target) noexcept -> bool
{
    return Agni::IsHostTarget(target);
}

auto ConventionalTargetsRoot() -> Fs::path
{
    const auto k_Prefix = DefaultHostPrefixDir();
    if (k_Prefix.empty())
    {
        return {};
    }
    return k_Prefix / "share" / "agni" / "targets";
}

auto ConventionalTargetSdkPath(std::string_view profile) -> Fs::path
{
    const auto k_Root = ConventionalTargetsRoot();
    if (k_Root.empty())
    {
        return {};
    }
    return k_Root / std::string(profile);
}

auto ResolveSdkSelection(const TargetDescription& target, std::string_view explicitSdkPath, const Fs::path& agniHome,
                         const Fs::path& bundledTargetsDir) -> SdkSelectionInfo
{
    SdkSelectionInfo info;
    if (!explicitSdkPath.empty())
    {
        // CLI always wins and NEVER falls back to env, user store, conventional, or host native.
        info.m_Source = SdkSource::Cli;
        info.m_Path = Utf8ToPath(explicitSdkPath);
        return info;
    }
    if (!Agni::IsHostTarget(target))
    {
        // Only foreign targets honor AGNI_TARGET_SDK env.
        if (const auto k_Env = TryEnvironmentValue("AGNI_TARGET_SDK"); k_Env && *k_Env && !(*k_Env)->empty())
        {
            info.m_Source = SdkSource::Env;
            info.m_Path = Utf8ToPath(**k_Env);
            return info;
        }
    }
    const Fs::path k_Home = agniHome.empty() ? ResolveDefaultAgniHome() : agniHome;
    if (const auto k_User = ResolveActiveUserSdk(k_Home, target.m_Name))
    {
        info.m_Source = SdkSource::UserStore;
        info.m_Path = k_User->m_Path;
        info.m_Id = k_User->m_ContentId;
        return info;
    }
    const Fs::path k_Conv = bundledTargetsDir.empty() ? ConventionalTargetSdkPath(target.m_Name)
                                                      : (bundledTargetsDir / std::string(target.m_Name));
    if (!k_Conv.empty())
    {
        std::error_code ec;
        if (Agni::IsHostTarget(target))
        {
            if (Fs::is_regular_file(k_Conv / "target-sdk.json", ec) && !ec)
            {
                info.m_Source = SdkSource::Conventional;
                info.m_Path = k_Conv;
                return info;
            }
        }
        else if (Fs::exists(k_Conv, ec) && !ec)
        {
            info.m_Source = SdkSource::Conventional;
            info.m_Path = k_Conv;
            return info;
        }
    }
    info.m_Source = SdkSource::None;
    return info;
}

auto UnknownTargetDoctorReport(std::string_view targetName, std::string_view explicitSdkPath, bool verify)
    -> TargetDoctorReport
{
    TargetDoctorReport report;
    report.m_CompilerVersion = AGNI_COMPILER_VERSION;
    report.m_Host = HostTarget().m_Name;
    report.m_HostOs = std::string(HostOsName());
    report.m_Target = std::string(targetName);
    report.m_Provider = TargetProvider::Unavailable;
    report.m_Verify.m_Requested = verify;
    report.m_Remediation = "run 'agni target list' to inspect supported target profiles";
    if (!explicitSdkPath.empty())
    {
        report.m_Sdk.m_Source = SdkSource::Cli;
        report.m_Sdk.m_Path = Fs::path(explicitSdkPath);
    }
    AddReason(report, "check", k_ReasonTargetUnknown, "unknown target profile '" + report.m_Target + "'");
    AddReason(report, "objects", k_ReasonTargetUnknown);
    AddReason(report, "link.executable", k_ReasonTargetUnknown);
    AddReason(report, "link.static", k_ReasonTargetUnknown);
    AddReason(report, "link.shared", k_ReasonTargetUnknown);
    AddReason(report, "execution", k_ReasonTargetUnknown);
    return report;
}

auto InspectTarget(const TargetDescription& target, std::string_view explicitSdkPath, bool verify, bool probeVersions)
    -> TargetDoctorReport
{
    DoctorVerifyOptions options;
    options.m_Verify = verify;
    options.m_ProbeVersions = probeVersions;
    return InspectTarget(target, explicitSdkPath, options);
}

auto InspectTarget(const TargetDescription& target, std::string_view explicitSdkPath,
                   const DoctorVerifyOptions& options) -> TargetDoctorReport
{
    const auto k_TotalStart = SteadyClock::now();
    TargetDoctorReport report;
    report.m_CompilerVersion = AGNI_COMPILER_VERSION;
    report.m_Host = HostTarget().m_Name;
    report.m_HostOs = std::string(HostOsName());
    report.m_Target = target.m_Name;
    report.m_Triple = target.m_LlvmTriple;
    report.m_Verify.m_Requested = options.m_Verify;
    report.m_Sdk = ResolveSdkSelection(target, explicitSdkPath, options.m_AgniHome, options.m_BundledTargetsDir);

    const bool k_IsHost = Agni::IsHostTarget(target);
    const bool k_CanRunLocally = Agni::CanRunOnHost(target);
    const bool k_ProbeVersions = options.m_ProbeVersions || options.m_Verify;
    const Fs::path k_HostPrefix = options.m_HostPrefixDir.empty() ? DefaultHostPrefixDir() : options.m_HostPrefixDir;
    InspectPortableHostManifest(report, k_HostPrefix,
                                options.m_Verify &&
                                    (k_IsHost || k_CanRunLocally || NativeTools::ToolchainModeName() == "bundled"));

    // Host native path when no explicit --target-sdk overrides it.
    if (Agni::IsHostTarget(target) && report.m_Sdk.m_Source == SdkSource::None &&
        !NativeTools::IsBundledManifestBroken())
    {
        const bool k_NativeOk = NativeTargetAvailable(target);
        report.m_Provider = k_NativeOk ? TargetProvider::HostNative : TargetProvider::Unavailable;
        report.m_Check = true;
        report.m_Objects = true;
        report.m_Link = {k_NativeOk, k_NativeOk, k_NativeOk};
        report.m_Execution = {k_NativeOk, "none"};
        report.m_RuntimeVariants = {"O0", "O0_TRACE", "O2", "O2_TRACE"};
        static constexpr std::array<std::string_view, 1> k_ClangNames = {k_IsWindowsHost ? "clang.exe" : "clang"};
        static constexpr std::array<std::string_view, 1> k_LldNames = {k_IsWindowsHost ? "lld-link.exe" : "ld.lld"};
        static constexpr std::array<std::string_view, 1> k_ArNames = {k_IsWindowsHost ? "llvm-ar.exe" : "llvm-ar"};
        report.m_Tools.push_back(ResolveTool("clang", k_ClangNames, nullptr, {}, k_ProbeVersions));
        report.m_Tools.push_back(ResolveTool("lld", k_LldNames, nullptr, {}, k_ProbeVersions));
        report.m_Tools.push_back(ResolveTool("llvm-ar", k_ArNames, nullptr, {}, k_ProbeVersions));
        if (options.m_Verify)
        {
            if (!report.m_Verify.FindStage("inventory"))
            {
                const Fs::path k_BundledHostSdk = options.m_BundledTargetsDir.empty()
                                                      ? ConventionalTargetSdkPath(target.m_Name)
                                                      : (options.m_BundledTargetsDir / std::string(target.m_Name));
                std::error_code ec;
                if (!k_BundledHostSdk.empty() && Fs::is_regular_file(k_BundledHostSdk / "files.json", ec) && !ec)
                {
                    VerifyFilesInventory(report, Fs::weakly_canonical(k_BundledHostSdk, ec));
                }
                else
                {
                    report.m_Verify.m_FilesVerified = true;
                    AddOrReplaceStage(
                        report.m_Verify,
                        {"inventory", ProbeStatus::Skipped, 0, {}, "no host manifest inventory present", {}});
                }
            }
            if (options.m_ProbeAgniExecutable)
            {
                RunAgniPipelineProbe(report, target, options, true);
            }
            else
            {
                AddOrReplaceStage(report.m_Verify, {"compile",
                                                    ProbeStatus::Skipped,
                                                    0,
                                                    "probe_disabled",
                                                    "Agni executable probe disabled by caller",
                                                    {}});
                AddOrReplaceStage(report.m_Verify, {"link",
                                                    ProbeStatus::Skipped,
                                                    0,
                                                    "probe_disabled",
                                                    "Agni executable probe disabled by caller",
                                                    {}});
                report.m_Verify.m_LinkProbe = "skipped";
            }
            report.m_Verify.m_Passed = ComputeVerifyPassed(report, true, true);
            report.m_Verify.m_ElapsedMs = ElapsedMsSince(k_TotalStart);
        }
        return report;
    }

    // Check and object emission do not require a target SDK (§3.2).
    report.m_Check = true;
    report.m_Objects = true;
    report.m_Provider = TargetProvider::Unavailable;

    if (report.m_Sdk.m_Source == SdkSource::None || report.m_Sdk.m_Path.empty())
    {
        report.m_Remediation = "pass --target-sdk PATH, set AGNI_TARGET_SDK, or run 'agni target add " +
                               report.m_Target + " --from <bundle>'";
        AddReason(report, "link.executable", k_ReasonSdkMissing, report.m_Remediation);
        AddReason(report, "link.static", k_ReasonSdkMissing);
        AddReason(report, "link.shared", k_ReasonSdkMissing);
        AddReason(report, "execution", k_ReasonSdkMissing);
        return report;
    }

    std::error_code ec;
    if (!Fs::exists(report.m_Sdk.m_Path, ec) || ec || !Fs::is_directory(report.m_Sdk.m_Path, ec) || ec)
    {
        AddReason(report, "link.executable", k_ReasonSdkMissing,
                  "target SDK directory does not exist: " + report.m_Sdk.m_Path.string());
        AddReason(report, "link.static", k_ReasonSdkMissing);
        AddReason(report, "link.shared", k_ReasonSdkMissing);
        AddReason(report, "execution", k_ReasonSdkMissing);
        return report;
    }
    const Fs::path k_SdkRootCanon = Fs::weakly_canonical(report.m_Sdk.m_Path, ec);
    if (ec)
    {
        AddReason(report, "link.executable", k_ReasonSdkMissing,
                  "cannot canonicalize target SDK directory: " + report.m_Sdk.m_Path.string());
        AddReason(report, "link.static", k_ReasonSdkMissing);
        AddReason(report, "link.shared", k_ReasonSdkMissing);
        AddReason(report, "execution", k_ReasonSdkMissing);
        return report;
    }

    const Fs::path k_ManifestPath = k_SdkRootCanon / "target-sdk.json";
    if (!IsConfinedUnderRoot(k_SdkRootCanon, k_ManifestPath, false))
    {
        AddReason(report, "link.executable", k_ReasonSdkMissing,
                  "target-sdk.json missing or symlink outside SDK root: " + k_ManifestPath.string());
        AddReason(report, "link.static", k_ReasonSdkMissing);
        AddReason(report, "link.shared", k_ReasonSdkMissing);
        AddReason(report, "execution", k_ReasonSdkMissing);
        return report;
    }
    const auto k_ManifestRead = ReadBounded(k_ManifestPath, k_MaxManifestBytes);
    if (k_ManifestRead.m_Status != BoundedRead::Status::Ok)
    {
        AddReason(report, "link.executable", k_ReasonSdkMissing, "cannot read target-sdk.json");
        AddReason(report, "link.static", k_ReasonSdkMissing);
        AddReason(report, "link.shared", k_ReasonSdkMissing);
        AddReason(report, "execution", k_ReasonSdkMissing);
        return report;
    }
    const auto k_Parsed = Agni::Protocol::TryParseJson(k_ManifestRead.m_Text);
    if (!k_Parsed.m_Value || !k_Parsed.m_Value->IsObject())
    {
        AddReason(report, "link.executable", k_ReasonSdkMissing, "invalid target-sdk.json: " + k_Parsed.m_Error);
        AddReason(report, "link.static", k_ReasonSdkMissing);
        AddReason(report, "link.shared", k_ReasonSdkMissing);
        AddReason(report, "execution", k_ReasonSdkMissing);
        return report;
    }
    std::string dupKey;
    if (HasDuplicateKeys(*k_Parsed.m_Value, dupKey))
    {
        AddReason(report, "link.executable", k_ReasonSdkMissing,
                  "target-sdk.json contains duplicate key '" + dupKey + "'");
        AddReason(report, "link.static", k_ReasonSdkMissing);
        AddReason(report, "link.shared", k_ReasonSdkMissing);
        AddReason(report, "execution", k_ReasonSdkMissing);
        return report;
    }
    const auto& doc = *k_Parsed.m_Value;
    const auto k_Schema = doc.IntegerAt("schema");
    report.m_Sdk.m_Schema = k_Schema;
    if (!k_Schema || (*k_Schema != 1 && *k_Schema != 2))
    {
        AddReason(report, "link.executable", k_ReasonUnsupportedMode,
                  "unsupported target-sdk.json schema (expected 1 or 2)");
        AddReason(report, "link.static", k_ReasonUnsupportedMode);
        AddReason(report, "link.shared", k_ReasonUnsupportedMode);
        AddReason(report, "execution", k_ReasonUnsupportedMode);
        return report;
    }

    const auto k_GetStr = [&](std::string_view key, std::string& dst) -> bool
    {
        if (const auto* s = doc.StringAt(key); s && !s->empty())
        {
            dst = *s;
            return true;
        }
        return false;
    };
    const std::string k_UserStoreContentId =
        (report.m_Sdk.m_Source == SdkSource::UserStore) ? report.m_Sdk.m_Id : std::string{};
    (void)k_GetStr("id", report.m_Sdk.m_Id);
    (void)k_GetStr("cpu", report.m_Sdk.m_Cpu);
    (void)k_GetStr("inventory", report.m_Sdk.m_Inventory);
    const auto k_RuntimeAbi = doc.IntegerAt("runtimeAbi");
    const bool k_IsElfTarget = std::string_view(target.m_Os) == "linux";
    const auto* interpNode = doc.Get("interpreter");
    bool hasInterp = false;
    if (interpNode && interpNode->IsString())
    {
        report.m_Sdk.m_Interpreter = interpNode->Text();
        hasInterp = !k_IsElfTarget || !report.m_Sdk.m_Interpreter.empty();
    }
    else if (!k_IsElfTarget && !interpNode)
    {
        hasInterp = true;
    }
    const bool k_HasCore = k_GetStr("profile", report.m_Sdk.m_Profile) && k_GetStr("triple", report.m_Sdk.m_Triple) &&
                           k_GetStr("abi", report.m_Sdk.m_Abi) && k_GetStr("libc", report.m_Sdk.m_Libc) &&
                           k_GetStr("sysroot", report.m_Sdk.m_Sysroot) && hasInterp && k_RuntimeAbi.has_value() &&
                           *k_RuntimeAbi >= 1;
    if (!k_HasCore)
    {
        AddReason(report, "link.executable", k_ReasonSysrootIncomplete,
                  "target-sdk.json missing/invalid required fields "
                  "(profile/triple/abi/libc/sysroot/interpreter/runtimeAbi integer >= 1)");
        AddReason(report, "link.static", k_ReasonSysrootIncomplete);
        AddReason(report, "link.shared", k_ReasonSysrootIncomplete);
        AddReason(report, "execution", k_ReasonSysrootIncomplete);
        return report;
    }
    report.m_Sdk.m_RuntimeAbi = std::to_string(*k_RuntimeAbi);
    if (report.m_Sdk.m_Profile != target.m_Name || report.m_Sdk.m_Triple != target.m_LlvmTriple ||
        report.m_Sdk.m_Abi != target.m_Abi)
    {
        const std::string k_Detail = "SDK target is '" + report.m_Sdk.m_Profile + "' (" + report.m_Sdk.m_Triple +
                                     ", abi=" + report.m_Sdk.m_Abi + "), requested '" + report.m_Target + "' (" +
                                     report.m_Triple + ", abi=" + target.m_Abi + ")";
        AddReason(report, "link.executable", k_ReasonSdkTargetMismatch, k_Detail);
        AddReason(report, "link.static", k_ReasonSdkTargetMismatch, k_Detail);
        AddReason(report, "link.shared", k_ReasonSdkTargetMismatch, k_Detail);
        AddReason(report, "execution", k_ReasonSdkTargetMismatch, k_Detail);
        return report;
    }
    std::string arrErr;
    if (!ReadStringArray(doc, "includeRoots", report.m_Sdk.m_IncludeRoots, true, arrErr) ||
        !ReadStringArray(doc, "libraryRoots", report.m_Sdk.m_LibraryRoots, true, arrErr))
    {
        AddReason(report, "link.executable", k_ReasonSysrootIncomplete, arrErr);
        AddReason(report, "link.static", k_ReasonSysrootIncomplete, arrErr);
        AddReason(report, "link.shared", k_ReasonSysrootIncomplete, arrErr);
        return report;
    }
    const auto k_IsHex64 = [](std::string_view s) -> bool
    {
        return s.size() == 64 && std::all_of(s.begin(), s.end(),
                                             [](unsigned char ch)
                                             {
                                                 return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
                                                        (ch >= 'A' && ch <= 'F');
                                             });
    };
    const auto k_ValidateArtifactEntry = [&](const Json& obj, std::string_view label, std::string& outPath) -> bool
    {
        if (!obj.IsObject())
        {
            arrErr = std::string(label) + " must be an object {path,sha256,pic}";
            return false;
        }
        const auto* pathStr = obj.StringAt("path");
        const auto* shaStr = obj.StringAt("sha256");
        const auto* picVal = obj.Get("pic");
        if (!pathStr || !IsSafeSdkRelativePath(*pathStr) || !shaStr || !k_IsHex64(*shaStr) || !picVal ||
            !picVal->IsBoolean())
        {
            arrErr = std::string(label) + " requires safe relative path, 64-hex sha256, and boolean pic";
            return false;
        }
        const Fs::path k_ArtifactPath = k_SdkRootCanon / Fs::path(*pathStr);
        std::error_code artEc;
        if (!IsConfinedUnderRoot(k_SdkRootCanon, k_ArtifactPath, false) ||
            !Fs::is_regular_file(k_ArtifactPath, artEc) || artEc)
        {
            arrErr = std::string(label) + " missing or escapes SDK root: " + *pathStr;
            return false;
        }
        outPath = *pathStr;
        return true;
    };
    const auto* variants = doc.Get("runtimeVariants");
    if (!variants || !variants->IsObject() || variants->Members().empty())
    {
        AddReason(report, "link.executable", k_ReasonRuntimeVariantMissing,
                  "runtimeVariants must be a non-empty object of {path,sha256,pic}");
        AddReason(report, "link.static", k_ReasonRuntimeVariantMissing);
        AddReason(report, "link.shared", k_ReasonRuntimeVariantMissing);
        return report;
    }
    for (const auto& [k_Name, k_Entry] : variants->Members())
    {
        std::string varPath;
        if (!k_ValidateArtifactEntry(k_Entry, "runtimeVariants." + k_Name, varPath))
        {
            AddReason(report, "link.executable", k_ReasonRuntimeVariantMissing, arrErr);
            AddReason(report, "link.static", k_ReasonRuntimeVariantMissing, arrErr);
            AddReason(report, "link.shared", k_ReasonRuntimeVariantMissing, arrErr);
            return report;
        }
        report.m_Sdk.m_RuntimeVariants.push_back(k_Name);
    }
    report.m_RuntimeVariants = report.m_Sdk.m_RuntimeVariants;
    const auto* builtinsObj = doc.Get("builtins");
    if (!builtinsObj || !k_ValidateArtifactEntry(*builtinsObj, "builtins", report.m_Sdk.m_Builtins))
    {
        AddReason(report, "link.executable", k_ReasonRuntimeVariantMissing,
                  arrErr.empty() ? "missing or invalid 'builtins' object {path,sha256,pic}" : arrErr);
        AddReason(report, "link.static", k_ReasonRuntimeVariantMissing,
                  arrErr.empty() ? "missing or invalid 'builtins' object {path,sha256,pic}" : arrErr);
        AddReason(report, "link.shared", k_ReasonRuntimeVariantMissing,
                  arrErr.empty() ? "missing or invalid 'builtins' object {path,sha256,pic}" : arrErr);
        return report;
    }
    if (!IsSafeSdkRelativePath(report.m_Sdk.m_Sysroot))
    {
        AddReason(report, "link.executable", k_ReasonSysrootIncomplete, "unsafe sysroot path");
        AddReason(report, "link.static", k_ReasonSysrootIncomplete, "unsafe sysroot path");
        AddReason(report, "link.shared", k_ReasonSysrootIncomplete, "unsafe sysroot path");
        return report;
    }

    // Validate sysroot and declared roots exist inside SDK root.
    const Fs::path k_SysrootPath = k_SdkRootCanon / Fs::path(report.m_Sdk.m_Sysroot);
    bool sysrootOk =
        IsConfinedUnderRoot(k_SdkRootCanon, k_SysrootPath, false) && Fs::is_directory(k_SysrootPath, ec) && !ec;
    std::string sysrootDetail;
    if (!sysrootOk)
    {
        sysrootDetail = "sysroot directory missing or escapes SDK root: " + report.m_Sdk.m_Sysroot;
    }
    for (const auto& inc : report.m_Sdk.m_IncludeRoots)
    {
        const Fs::path k_P = k_SdkRootCanon / Fs::path(inc);
        if (!IsConfinedUnderRoot(k_SdkRootCanon, k_P, false) || !Fs::is_directory(k_P, ec) || ec)
        {
            sysrootOk = false;
            sysrootDetail = "include root missing or escapes SDK root: " + inc;
            break;
        }
    }
    for (const auto& lib : report.m_Sdk.m_LibraryRoots)
    {
        const Fs::path k_P = k_SdkRootCanon / Fs::path(lib);
        if (!IsConfinedUnderRoot(k_SdkRootCanon, k_P, false) || !Fs::is_directory(k_P, ec) || ec)
        {
            sysrootOk = false;
            sysrootDetail = "library root missing or escapes SDK root: " + lib;
            break;
        }
    }
    const Fs::path k_BuiltinsPath = k_SdkRootCanon / Fs::path(report.m_Sdk.m_Builtins);
    const bool k_BuiltinsOk =
        IsConfinedUnderRoot(k_SdkRootCanon, k_BuiltinsPath, false) && Fs::is_regular_file(k_BuiltinsPath, ec) && !ec;

    // Resolve host tools (clang, ld.lld, llvm-ar, optional qemu-aarch64).
    const Json* sdkTools = doc.Get("tools");
#ifdef _WIN32
    static constexpr std::array<std::string_view, 1> k_ClangNames = {"clang.exe"};
    static constexpr std::array<std::string_view, 1> k_LldNames = {"ld.lld.exe"};
    static constexpr std::array<std::string_view, 1> k_ArNames = {"llvm-ar.exe"};
#else
    static constexpr std::array<std::string_view, 2> k_ClangNames = {"clang", "clang-23"};
    static constexpr std::array<std::string_view, 2> k_LldNames = {"ld.lld", "ld.lld-23"};
    static constexpr std::array<std::string_view, 2> k_ArNames = {"llvm-ar", "llvm-ar-23"};
#endif
    static constexpr std::array<std::string_view, 1> k_QemuNames = {"qemu-aarch64"};
    report.m_Tools.push_back(ResolveTool("clang", k_ClangNames, sdkTools, k_SdkRootCanon, k_ProbeVersions));
    report.m_Tools.push_back(ResolveTool("ld.lld", k_LldNames, sdkTools, k_SdkRootCanon, k_ProbeVersions));
    report.m_Tools.push_back(ResolveTool("llvm-ar", k_ArNames, sdkTools, k_SdkRootCanon, k_ProbeVersions));
    if (!k_IsWindowsHost && std::string_view(target.m_Os) == "linux" && std::string_view(target.m_Arch) == "aarch64")
    {
        report.m_Tools.push_back(ResolveTool("qemu-aarch64", k_QemuNames, sdkTools, k_SdkRootCanon, k_ProbeVersions));
    }
    const auto* clangTool = FindTool(report.m_Tools, "clang");
    const auto* lldTool = FindTool(report.m_Tools, "ld.lld");
    const auto* arTool = FindTool(report.m_Tools, "llvm-ar");
    const bool k_HasClang = clangTool && !clangTool->m_Path.empty();
    const bool k_HasLld = lldTool && !lldTool->m_Path.empty();
    const bool k_HasAr = arTool && !arTool->m_Path.empty();

    report.m_Provider = TargetProvider::ExternalSdk;
    report.m_Link.m_Static = k_HasAr && k_BuiltinsOk && !report.m_RuntimeVariants.empty();
    report.m_Link.m_Executable =
        k_HasClang && k_HasLld && sysrootOk && k_BuiltinsOk && !report.m_RuntimeVariants.empty();
    report.m_Link.m_Shared = k_HasClang && k_HasLld && sysrootOk && k_BuiltinsOk && !report.m_RuntimeVariants.empty();

    if (!k_BuiltinsOk)
    {
        AddReason(report, "link.static", k_ReasonRuntimeVariantMissing,
                  "builtins archive missing or escapes SDK root: " + report.m_Sdk.m_Builtins);
        AddReason(report, "link.executable", k_ReasonRuntimeVariantMissing,
                  "builtins archive missing or escapes SDK root: " + report.m_Sdk.m_Builtins);
        AddReason(report, "link.shared", k_ReasonRuntimeVariantMissing,
                  "builtins archive missing or escapes SDK root: " + report.m_Sdk.m_Builtins);
    }
    else if (report.m_RuntimeVariants.empty())
    {
        AddReason(report, "link.static", k_ReasonRuntimeVariantMissing, "no runtime variants listed in manifest");
        AddReason(report, "link.executable", k_ReasonRuntimeVariantMissing, "no runtime variants listed in manifest");
        AddReason(report, "link.shared", k_ReasonRuntimeVariantMissing, "no runtime variants listed in manifest");
    }
    if (!k_HasAr)
    {
        AddReason(report, "link.static", k_ReasonToolMissing, "llvm-ar not found");
    }
    if (!k_HasClang)
    {
        AddReason(report, "link.executable", k_ReasonToolMissing, "clang not found");
        AddReason(report, "link.shared", k_ReasonToolMissing, "clang not found");
    }
    if (!k_HasLld)
    {
        AddReason(report, "link.executable", k_ReasonToolMissing, "ld.lld not found");
        AddReason(report, "link.shared", k_ReasonToolMissing, "ld.lld not found");
    }
    if (!sysrootOk)
    {
        AddReason(report, "link.executable", k_ReasonSysrootIncomplete, sysrootDetail);
        AddReason(report, "link.shared", k_ReasonSysrootIncomplete, sysrootDetail);
    }

    // Execution: directly runnable targets execute natively; foreign targets require explicit runner or Linux
    // qemu-user.
    if (!options.m_RunnerPath.empty())
    {
        report.m_Execution = {false, options.m_RunnerPath};
    }
    else if (k_CanRunLocally)
    {
        report.m_Execution = {true, "none"};
    }
    else
    {
#ifdef __linux__
        const auto* qemuTool = FindTool(report.m_Tools, "qemu-aarch64");
        if (std::string_view(target.m_Os) == "linux" && std::string_view(target.m_Arch) == "aarch64" && qemuTool &&
            !qemuTool->m_Path.empty())
        {
            report.m_Execution = {false, "qemu-user"};
        }
        else
        {
            report.m_Execution = {false, "none"};
            AddReason(report, "execution", k_ReasonRunnerMissing, "install qemu-aarch64 or use --no-run");
        }
#else
        report.m_Execution = {false, "none"};
        AddReason(report, "execution", k_ReasonUnsupportedMode,
                  "foreign execution unavailable on this host; use agni test --no-run --format json");
#endif
    }

    if (options.m_Verify)
    {
        std::optional<SdkReaderLease> verifyLease;
        if (report.m_Sdk.m_Source == SdkSource::UserStore && !k_UserStoreContentId.empty())
        {
            const Fs::path k_Home = options.m_AgniHome.empty() ? ResolveDefaultAgniHome() : options.m_AgniHome;
            if (auto lease = AcquireSdkReaderLease(k_Home, target.m_Name, k_UserStoreContentId); lease)
            {
                verifyLease = std::move(*lease);
            }
        }
        const auto* hostInvStage = report.m_Verify.FindStage("inventory");
        const bool k_HostInvFailed = hostInvStage != nullptr && hostInvStage->m_Status == ProbeStatus::Failed;
        const std::string k_HostInvReason = k_HostInvFailed ? hostInvStage->m_Reason : std::string{};
        const std::string k_HostInvDetail = k_HostInvFailed ? hostInvStage->m_Detail : std::string{};
        VerifyFilesInventory(report, k_SdkRootCanon);
        if (k_HostInvFailed)
        {
            report.m_Verify.m_FilesVerified = false;
            AddOrReplaceStage(report.m_Verify,
                              {"inventory", ProbeStatus::Failed, 0, k_HostInvReason, k_HostInvDetail, {}});
        }
        if (k_IsElfTarget)
        {
            if (k_HasClang && sysrootOk)
            {
                RunVerifyLinkProbe(report, target, k_SdkRootCanon);
            }
            else
            {
                report.m_Verify.m_LinkProbe = "skipped";
                report.m_Verify.m_Detail = "missing clang or incomplete sysroot";
            }
        }
        if (options.m_ProbeAgniExecutable && report.m_Verify.m_FilesVerified)
        {
            RunAgniPipelineProbe(report, target, options, k_CanRunLocally);
        }
        else if (!k_IsElfTarget && !options.m_ProbeAgniExecutable)
        {
            report.m_Verify.m_LinkProbe = "skipped";
            report.m_Verify.m_Detail = "Agni executable probe disabled by caller";
        }
        report.m_Verify.m_Passed =
            ComputeVerifyPassed(report, k_CanRunLocally, options.m_RunRequested || k_CanRunLocally);
        report.m_Verify.m_ElapsedMs = ElapsedMsSince(k_TotalStart);
    }
    return report;
}

auto FormatDoctorJson(const TargetDoctorReport& report) -> std::string
{
    return FormatTargetDoctorJson(report);
}

auto FormatDoctorText(const TargetDoctorReport& report) -> std::string
{
    return FormatTargetDoctorHuman(report);
}

auto FormatTargetDoctorJson(const TargetDoctorReport& report) -> std::string
{
    std::string out = "{\"schema\":" + std::to_string(report.m_Schema) +
                      ",\"doctor_schema\":" + std::to_string(report.m_DoctorSchema) +
                      ",\"compiler_version\":" + Agni::Support::JsonString(report.m_CompilerVersion) +
                      ",\"toolchain_id\":" + Agni::Support::JsonString(report.m_ToolchainId) +
                      ",\"host_mode\":" + Agni::Support::JsonString(report.m_HostMode) +
                      ",\"inventory_id\":" + Agni::Support::JsonString(report.m_InventoryId) +
                      ",\"host\":" + Agni::Support::JsonString(report.m_Host) +
                      ",\"host_os\":" + Agni::Support::JsonString(report.m_HostOs) +
                      ",\"target\":" + Agni::Support::JsonString(report.m_Target) +
                      ",\"triple\":" + Agni::Support::JsonString(report.m_Triple) +
                      ",\"provider\":" + Agni::Support::JsonString(TargetProviderName(report.m_Provider)) +
                      ",\"check\":" + (report.m_Check ? "true" : "false") +
                      ",\"objects\":" + (report.m_Objects ? "true" : "false") +
                      ",\"link\":{\"executable\":" + (report.m_Link.m_Executable ? "true" : "false") +
                      ",\"static\":" + (report.m_Link.m_Static ? "true" : "false") +
                      ",\"shared\":" + (report.m_Link.m_Shared ? "true" : "false") + "}" +
                      ",\"execution\":{\"direct\":" + (report.m_Execution.m_Direct ? "true" : "false") +
                      ",\"runner\":" + Agni::Support::JsonString(report.m_Execution.m_Runner) + "}" +
                      ",\"remediation\":" + Agni::Support::JsonString(report.m_Remediation) + ",\"reasons\":[";
    for (std::size_t i = 0; i < report.m_Reasons.size(); ++i)
    {
        if (i > 0)
        {
            out += ',';
        }
        out += "{\"operation\":" + Agni::Support::JsonString(report.m_Reasons[i].m_Operation) +
               ",\"reason\":" + Agni::Support::JsonString(report.m_Reasons[i].m_Reason);
        if (!report.m_Reasons[i].m_Detail.empty())
        {
            out += ",\"detail\":" + Agni::Support::JsonString(report.m_Reasons[i].m_Detail);
        }
        out += '}';
    }
    out += "],\"sdk\":{\"source\":" + Agni::Support::JsonString(SdkSourceName(report.m_Sdk.m_Source)) +
           ",\"path\":" + Agni::Support::JsonString(PathToUtf8(report.m_Sdk.m_Path)) +
           ",\"schema\":" + (report.m_Sdk.m_Schema ? std::to_string(*report.m_Sdk.m_Schema) : std::string("null")) +
           ",\"id\":" + Agni::Support::JsonString(report.m_Sdk.m_Id) +
           ",\"profile\":" + Agni::Support::JsonString(report.m_Sdk.m_Profile) +
           ",\"triple\":" + Agni::Support::JsonString(report.m_Sdk.m_Triple) +
           ",\"abi\":" + Agni::Support::JsonString(report.m_Sdk.m_Abi) +
           ",\"libc\":" + Agni::Support::JsonString(report.m_Sdk.m_Libc) +
           ",\"runtime_abi\":" + Agni::Support::JsonString(report.m_Sdk.m_RuntimeAbi) +
           ",\"verified\":" + (report.m_Sdk.m_Verified ? "true" : "false") +
           ",\"files_checked\":" + std::to_string(report.m_Sdk.m_FilesChecked) +
           ",\"files_ok\":" + std::to_string(report.m_Sdk.m_FilesOk) + "},\"tools\":[";
    for (std::size_t i = 0; i < report.m_Tools.size(); ++i)
    {
        if (i > 0)
        {
            out += ',';
        }
        const auto& t = report.m_Tools[i];
        out += "{\"name\":" + Agni::Support::JsonString(t.m_Name) + ",\"path\":" + Agni::Support::JsonString(t.m_Path) +
               ",\"version\":" + Agni::Support::JsonString(t.m_Version) +
               ",\"provenance\":" + Agni::Support::JsonString(t.m_Provenance) + '}';
    }
    out += "],\"runtime_variants\":[";
    for (std::size_t i = 0; i < report.m_RuntimeVariants.size(); ++i)
    {
        if (i > 0)
        {
            out += ',';
        }
        out += Agni::Support::JsonString(report.m_RuntimeVariants[i]);
    }
    out += "],\"verify\":{\"requested\":" + std::string(report.m_Verify.m_Requested ? "true" : "false") +
           ",\"passed\":" + (report.m_Verify.m_Passed ? "true" : "false") +
           ",\"files_verified\":" + (report.m_Verify.m_FilesVerified ? "true" : "false") +
           ",\"link_probe\":" + Agni::Support::JsonString(report.m_Verify.m_LinkProbe) +
           ",\"elapsed_ms\":" + std::to_string(report.m_Verify.m_ElapsedMs) +
           ",\"detail\":" + Agni::Support::JsonString(report.m_Verify.m_Detail) + ",\"stages\":[";
    for (std::size_t i = 0; i < report.m_Verify.m_Stages.size(); ++i)
    {
        if (i > 0)
        {
            out += ',';
        }
        const auto& s = report.m_Verify.m_Stages[i];
        out += "{\"name\":" + Agni::Support::JsonString(s.m_Name) +
               ",\"status\":" + Agni::Support::JsonString(ProbeStatusName(s.m_Status)) +
               ",\"elapsed_ms\":" + std::to_string(s.m_ElapsedMs) +
               ",\"reason\":" + Agni::Support::JsonString(s.m_Reason) +
               ",\"detail\":" + Agni::Support::JsonString(s.m_Detail) +
               ",\"remediation\":" + Agni::Support::JsonString(s.m_Remediation) + '}';
    }
    out += "]}}\n";
    return out;
}

auto FormatTargetDoctorHuman(const TargetDoctorReport& report) -> std::string
{
    std::string out;
    out += "target: " + report.m_Target + " (" + report.m_Triple + ")\n";
    out += "host: " + report.m_Host + " (" + report.m_HostOs + ")\n";
    out += "provider: " + std::string(TargetProviderName(report.m_Provider)) + "\n";
    if (!report.m_ToolchainId.empty())
    {
        out += "toolchain_id: " + report.m_ToolchainId + "\n";
    }
    if (!report.m_HostMode.empty())
    {
        out += "host_mode: " + report.m_HostMode + "\n";
    }
    if (report.m_Sdk.m_Source != SdkSource::None)
    {
        out += "sdk_source: " + std::string(SdkSourceName(report.m_Sdk.m_Source)) + " (" +
               report.m_Sdk.m_Path.generic_string() + ")\n";
    }
    out += "check: " + std::string(report.m_Check ? "yes" : "no") + ", objects: " + (report.m_Objects ? "yes" : "no") +
           "\n";
    out += "link: executable=" + std::string(report.m_Link.m_Executable ? "yes" : "no") +
           ", static=" + std::string(report.m_Link.m_Static ? "yes" : "no") +
           ", shared=" + std::string(report.m_Link.m_Shared ? "yes" : "no") + "\n";
    out += "execution: direct=" + std::string(report.m_Execution.m_Direct ? "yes" : "no") +
           ", runner=" + report.m_Execution.m_Runner + "\n";
    if (!report.m_Tools.empty())
    {
        out += "tools:\n";
        for (const auto& t : report.m_Tools)
        {
            out += "  - " + t.m_Name + ": " + (t.m_Path.empty() ? "missing" : t.m_Path) + " [" + t.m_Provenance + "]\n";
        }
    }
    if (!report.m_Reasons.empty())
    {
        out += "reasons:\n";
        for (const auto& r : report.m_Reasons)
        {
            out += "  - " + r.m_Operation + ": " + r.m_Reason;
            if (!r.m_Detail.empty())
            {
                out += " (" + r.m_Detail + ")";
            }
            out += '\n';
        }
    }
    if (report.m_Verify.m_Requested)
    {
        out += "verify: " + std::string(report.m_Verify.m_Passed ? "passed" : "failed") +
               " (files=" + (report.m_Verify.m_FilesVerified ? "ok" : "failed") +
               ", link_probe=" + report.m_Verify.m_LinkProbe +
               ", elapsed_ms=" + std::to_string(report.m_Verify.m_ElapsedMs) + ")\n";
        for (const auto& s : report.m_Verify.m_Stages)
        {
            out += "  - " + s.m_Name + ": " + std::string(ProbeStatusName(s.m_Status)) + " (" +
                   std::to_string(s.m_ElapsedMs) + "ms)";
            if (!s.m_Reason.empty())
            {
                out += " [" + s.m_Reason + "]";
            }
            if (!s.m_Detail.empty())
            {
                out += " " + s.m_Detail;
            }
            out += '\n';
            if (!s.m_Remediation.empty())
            {
                out += "    remediation: " + s.m_Remediation + '\n';
            }
        }
    }
    if (!report.m_Remediation.empty())
    {
        out += "remediation: " + report.m_Remediation + '\n';
    }
    return out;
}

auto TargetCapabilityObjectJson(const TargetDoctorReport& report) -> std::string
{
    return TargetCapabilitiesSummaryJson(report);
}

auto TargetCapabilityObjectJson(const TargetDescription& target, std::string_view explicitSdkPath) -> std::string
{
    const auto k_Report = InspectTarget(target, explicitSdkPath, false, false);
    return TargetCapabilitiesSummaryJson(k_Report);
}

auto CrossCompilationCapability(std::string_view explicitSdkPath) -> std::string
{
    for (const auto& target : TargetDescriptions())
    {
        if (Agni::IsHostTarget(target))
        {
            continue;
        }
        const auto k_Report = InspectTarget(target, explicitSdkPath, false, false);
        if (k_Report.m_Provider == TargetProvider::ExternalSdk && k_Report.m_Link.m_Executable)
        {
            return "available";
        }
    }
    return "sdk_required";
}

auto RunDoctorCommand(std::span<const char* const> arguments) -> int
{
    bool json = WantJsonFlag(arguments, 2);
    DoctorVerifyOptions options;
    std::string sdkPath;
    std::string parseError;
    for (std::size_t i = 2; i < arguments.size(); ++i)
    {
        const std::string_view k_Arg = arguments[i];
        if (k_Arg == "--verify")
        {
            options.m_Verify = true;
        }
        else if (k_Arg == "--json")
        {
            json = true;
        }
        else if (k_Arg == "--format" || k_Arg.starts_with("--format="))
        {
            std::string_view val;
            if (k_Arg == "--format")
            {
                if (i + 1 >= arguments.size())
                {
                    parseError = "missing value after --format";
                    break;
                }
                val = arguments[++i];
            }
            else
            {
                val = k_Arg.substr(9);
            }
            if (val == "json")
            {
                json = true;
            }
            else if (val == "human" || val == "text")
            {
                json = false;
            }
            else
            {
                parseError = "format must be json, text, or human";
            }
        }
        else if (k_Arg == "--target-sdk" || k_Arg.starts_with("--target-sdk="))
        {
            if (k_Arg == "--target-sdk")
            {
                if (i + 1 >= arguments.size())
                {
                    parseError = "missing value after --target-sdk";
                    break;
                }
                sdkPath = arguments[++i];
            }
            else
            {
                sdkPath = std::string(k_Arg.substr(13));
            }
        }
        else if (k_Arg == "--runner" || k_Arg.starts_with("--runner="))
        {
            if (k_Arg == "--runner")
            {
                if (i + 1 >= arguments.size())
                {
                    parseError = "missing value after --runner";
                    break;
                }
                options.m_RunnerPath = arguments[++i];
            }
            else
            {
                options.m_RunnerPath = std::string(k_Arg.substr(9));
            }
        }
        else if (parseError.empty())
        {
            parseError = "unknown doctor option: " + std::string(k_Arg);
        }
    }
    if (!parseError.empty())
    {
        auto report = UnknownTargetDoctorReport(ResolveDefaultTarget(NativeTools::BundledDefaultProfile()).m_Name,
                                                sdkPath, options.m_Verify);
        report.m_Reasons.clear();
        AddReason(report, "check", k_ReasonUnsupportedMode, parseError);
        if (json)
        {
            std::cout << FormatDoctorJson(report);
            std::cout.flush();
        }
        else
        {
            std::cerr << "error: " << parseError << '\n';
        }
        return 1;
    }
    const auto k_Report = InspectTarget(ResolveDefaultTarget(NativeTools::BundledDefaultProfile()), sdkPath, options);
    if (json)
    {
        std::cout << FormatDoctorJson(k_Report);
        std::cout.flush();
    }
    else
    {
        std::cout << FormatDoctorText(k_Report);
        std::cout.flush();
    }
    return k_Report.Ok(options.m_Verify) ? 0 : 1;
}

auto RunTargetListCommand(std::span<const char* const> arguments) -> int
{
    const bool k_Json = WantJsonFlag(arguments, 3);
    const auto k_Entries = ListLocalSdks(ResolveDefaultAgniHome(), ConventionalTargetsRoot());
    if (k_Json)
    {
        std::cout << FormatInstalledSdkListJson(k_Entries);
        std::cout.flush();
        return 0;
    }
    if (k_Entries.empty())
    {
        std::cout << "no local target SDKs installed\n";
        return 0;
    }
    for (const auto& e : k_Entries)
    {
        std::cout << e.m_Profile << "  " << e.m_Id << "  source=" << InstalledSdkSourceName(e.m_Source)
                  << "  active=" << (e.m_Active ? "yes" : "no") << "  verified=" << (e.m_Verified ? "yes" : "no")
                  << "  runtime_abi=" << e.m_RuntimeAbi << "  path=" << e.m_Path.generic_string() << '\n';
    }
    return 0;
}

auto RunTargetAddCommand(std::span<const char* const> arguments) -> int
{
    const bool k_Json = WantJsonFlag(arguments, 3);
    std::string profile;
    std::string fromBundle;
    std::string expectedAbi;
    std::string parseError;
    for (std::size_t i = 3; i < arguments.size(); ++i)
    {
        const std::string_view k_Arg = arguments[i];
        if (k_Arg == "--json" || k_Arg == "--format=json" || k_Arg == "--format=human" || k_Arg == "--format=text")
        {
            continue;
        }
        if (k_Arg == "--format")
        {
            if (i + 1 < arguments.size())
            {
                ++i;
            }
            continue;
        }
        if (k_Arg == "--from" || k_Arg.starts_with("--from="))
        {
            if (k_Arg == "--from")
            {
                if (i + 1 >= arguments.size())
                {
                    parseError = "missing value after --from";
                    break;
                }
                fromBundle = arguments[++i];
            }
            else
            {
                fromBundle = std::string(k_Arg.substr(7));
            }
        }
        else if (k_Arg == "--runtime-abi" || k_Arg.starts_with("--runtime-abi="))
        {
            if (k_Arg == "--runtime-abi")
            {
                if (i + 1 >= arguments.size())
                {
                    parseError = "missing value after --runtime-abi";
                    break;
                }
                expectedAbi = arguments[++i];
            }
            else
            {
                expectedAbi = std::string(k_Arg.substr(14));
            }
        }
        else if (!k_Arg.starts_with('-') && profile.empty())
        {
            profile = std::string(k_Arg);
        }
        else if (parseError.empty())
        {
            parseError = "unknown target add option: " + std::string(k_Arg);
        }
    }
    if (!parseError.empty() || profile.empty() || fromBundle.empty())
    {
        const TargetStoreError k_Err{std::string(k_ReasonUnsupportedMode),
                                     !parseError.empty() ? parseError
                                                         : "expected 'agni target add <profile> --from <bundle>'",
                                     "pass a valid target profile and offline bundle path"};
        if (k_Json)
        {
            std::cout << FormatStoreErrorJson(k_Err);
            std::cout.flush();
        }
        else
        {
            std::cerr << "error: " << k_Err.m_Detail << '\n';
        }
        return 1;
    }
    const auto k_Added = ImportOfflineSdkBundle(ResolveDefaultAgniHome(), profile, Fs::path(fromBundle), expectedAbi);
    if (!k_Added)
    {
        if (k_Json)
        {
            std::cout << FormatStoreErrorJson(k_Added.error());
            std::cout.flush();
        }
        else
        {
            std::cerr << "error (" << k_Added.error().m_Reason << "): " << k_Added.error().m_Detail << '\n';
            if (!k_Added.error().m_Remediation.empty())
            {
                std::cerr << "remediation: " << k_Added.error().m_Remediation << '\n';
            }
        }
        return 1;
    }
    if (k_Json)
    {
        std::cout << "{\"ok\":true,\"profile\":" << Agni::Support::JsonString(k_Added->m_Profile)
                  << ",\"id\":" << Agni::Support::JsonString(k_Added->m_Id)
                  << ",\"source\":" << Agni::Support::JsonString(InstalledSdkSourceName(k_Added->m_Source))
                  << ",\"active\":true,\"verified\":true,\"runtime_abi\":"
                  << Agni::Support::JsonString(k_Added->m_RuntimeAbi)
                  << ",\"path\":" << Agni::Support::JsonString(k_Added->m_Path.generic_string()) << "}\n";
        std::cout.flush();
    }
    else
    {
        std::cout << "installed " << k_Added->m_Profile << " (" << k_Added->m_Id << ") -> "
                  << k_Added->m_Path.generic_string() << '\n';
    }
    return 0;
}

auto RunTargetRemoveCommand(std::span<const char* const> arguments) -> int
{
    const bool k_Json = WantJsonFlag(arguments, 3);
    std::string profile;
    std::string contentId;
    bool force = false;
    std::string parseError;
    for (std::size_t i = 3; i < arguments.size(); ++i)
    {
        const std::string_view k_Arg = arguments[i];
        if (k_Arg == "--json" || k_Arg == "--format=json" || k_Arg == "--format=human" || k_Arg == "--format=text")
        {
            continue;
        }
        if (k_Arg == "--format")
        {
            if (i + 1 < arguments.size())
            {
                ++i;
            }
            continue;
        }
        if (k_Arg == "--force")
        {
            force = true;
        }
        else if (k_Arg == "--id" || k_Arg.starts_with("--id="))
        {
            if (k_Arg == "--id")
            {
                if (i + 1 >= arguments.size())
                {
                    parseError = "missing value after --id";
                    break;
                }
                contentId = arguments[++i];
            }
            else
            {
                contentId = std::string(k_Arg.substr(5));
            }
        }
        else if (!k_Arg.starts_with('-') && profile.empty())
        {
            profile = std::string(k_Arg);
        }
        else if (parseError.empty())
        {
            parseError = "unknown target remove option: " + std::string(k_Arg);
        }
    }
    if (!parseError.empty() || profile.empty())
    {
        const TargetStoreError k_Err{
            std::string(k_ReasonUnsupportedMode),
            !parseError.empty() ? parseError : "expected 'agni target remove <profile> [--id <content-id>] [--force]'",
            "pass a target profile name"};
        if (k_Json)
        {
            std::cout << FormatStoreErrorJson(k_Err);
            std::cout.flush();
        }
        else
        {
            std::cerr << "error: " << k_Err.m_Detail << '\n';
        }
        return 1;
    }
    const auto k_Removed =
        RemoveTargetSdk(ResolveDefaultAgniHome(), ConventionalTargetsRoot(), profile, contentId, force);
    if (!k_Removed)
    {
        if (k_Json)
        {
            std::cout << FormatStoreErrorJson(k_Removed.error());
            std::cout.flush();
        }
        else
        {
            std::cerr << "error (" << k_Removed.error().m_Reason << "): " << k_Removed.error().m_Detail << '\n';
            if (!k_Removed.error().m_Remediation.empty())
            {
                std::cerr << "remediation: " << k_Removed.error().m_Remediation << '\n';
            }
        }
        return 1;
    }
    if (k_Json)
    {
        std::cout << "{\"ok\":true,\"profile\":" << Agni::Support::JsonString(profile)
                  << ",\"removed_id\":" << Agni::Support::JsonString(*k_Removed) << "}\n";
        std::cout.flush();
    }
    else
    {
        std::cout << "removed " << profile << " (" << *k_Removed << ")\n";
    }
    return 0;
}

auto RunTargetCommand(std::span<const char* const> arguments) -> int
{
    const std::string_view k_Sub = arguments.size() > 2 ? std::string_view(arguments[2]) : std::string_view();
    if (k_Sub == "list")
    {
        return RunTargetListCommand(arguments);
    }
    if (k_Sub == "add")
    {
        return RunTargetAddCommand(arguments);
    }
    if (k_Sub == "remove")
    {
        return RunTargetRemoveCommand(arguments);
    }
    bool json = WantJsonFlag(arguments, 3);
    DoctorVerifyOptions options;
    std::string targetName;
    std::string sdkPath;
    std::string parseError;
    for (std::size_t i = 3; i < arguments.size(); ++i)
    {
        const std::string_view k_Arg = arguments[i];
        if (k_Arg == "--format" || k_Arg.starts_with("--format="))
        {
            std::string_view val;
            if (k_Arg == "--format")
            {
                if (i + 1 >= arguments.size())
                {
                    if (parseError.empty())
                    {
                        parseError = "missing value after --format";
                    }
                    break;
                }
                val = arguments[++i];
            }
            else
            {
                val = k_Arg.substr(9);
            }
            if (val == "json")
            {
                json = true;
            }
            else if (val == "human" || val == "text")
            {
                json = false;
            }
            else if (parseError.empty())
            {
                parseError = "format must be json or human";
            }
        }
        else if (k_Arg == "--json")
        {
            json = true;
        }
        else if (k_Arg == "--verify")
        {
            options.m_Verify = true;
        }
        else if (k_Arg == "--run")
        {
            options.m_RunRequested = true;
        }
        else if (k_Arg == "--runner" || k_Arg.starts_with("--runner="))
        {
            if (k_Arg == "--runner")
            {
                if (i + 1 >= arguments.size())
                {
                    if (parseError.empty())
                    {
                        parseError = "missing value after --runner";
                    }
                    break;
                }
                options.m_RunnerPath = arguments[++i];
            }
            else
            {
                options.m_RunnerPath = std::string(k_Arg.substr(9));
            }
        }
        else if (k_Arg == "--target" || k_Arg.starts_with("--target="))
        {
            std::string_view val;
            if (k_Arg == "--target")
            {
                if (i + 1 >= arguments.size())
                {
                    if (parseError.empty())
                    {
                        parseError = "missing value after --target";
                    }
                    break;
                }
                val = arguments[++i];
            }
            else
            {
                val = k_Arg.substr(9);
            }
            if (val.empty())
            {
                if (parseError.empty())
                {
                    parseError = "--target requires a non-empty profile name";
                }
            }
            else
            {
                targetName = std::string(val);
            }
        }
        else if (k_Arg == "--target-sdk" || k_Arg.starts_with("--target-sdk="))
        {
            std::string_view val;
            if (k_Arg == "--target-sdk")
            {
                if (i + 1 >= arguments.size())
                {
                    if (parseError.empty())
                    {
                        parseError = "missing value after --target-sdk";
                    }
                    break;
                }
                val = arguments[++i];
            }
            else
            {
                val = k_Arg.substr(13);
            }
            if (val.empty())
            {
                if (parseError.empty())
                {
                    parseError = "--target-sdk requires a non-empty directory path";
                }
            }
            else
            {
                sdkPath = std::string(val);
            }
        }
        else if (parseError.empty())
        {
            parseError = "unknown target doctor option: " + std::string(k_Arg);
        }
    }
    if (k_Sub != "doctor")
    {
        TargetDoctorReport report = UnknownTargetDoctorReport(targetName, sdkPath, options.m_Verify);
        report.m_Reasons.clear();
        AddReason(report, "check", k_ReasonUnsupportedMode, "expected 'agni target <doctor|list|add|remove> ...'");
        if (json)
        {
            std::cout << FormatDoctorJson(report);
            std::cout.flush();
        }
        else
        {
            std::cerr << "error: expected 'agni target <doctor|list|add|remove> ...'\n";
        }
        return 1;
    }
    if (!parseError.empty())
    {
        TargetDoctorReport report = UnknownTargetDoctorReport(targetName, sdkPath, options.m_Verify);
        report.m_Reasons.clear();
        AddReason(report, "check", k_ReasonUnsupportedMode, parseError);
        if (json)
        {
            std::cout << FormatDoctorJson(report);
            std::cout.flush();
        }
        else
        {
            std::cerr << "error: " << parseError << '\n';
        }
        return 1;
    }
    if (targetName.empty())
    {
        targetName = ResolveDefaultTarget(NativeTools::BundledDefaultProfile()).m_Name;
    }
    const auto* selected = FindTarget(targetName);
    if (!selected)
    {
        const auto k_Report = UnknownTargetDoctorReport(targetName, sdkPath, options.m_Verify);
        if (json)
        {
            std::cout << FormatDoctorJson(k_Report);
            std::cout.flush();
        }
        else
        {
            std::cout << FormatDoctorText(k_Report);
            std::cout.flush();
        }
        return 1;
    }
    const auto k_Report = InspectTarget(*selected, sdkPath, options);
    if (json)
    {
        std::cout << FormatDoctorJson(k_Report);
        std::cout.flush();
    }
    else
    {
        std::cout << FormatDoctorText(k_Report);
        std::cout.flush();
    }
    return k_Report.Ok(options.m_Verify) ? 0 : 1;
}

} // namespace Agni::Cli
