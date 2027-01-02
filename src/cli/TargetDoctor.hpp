#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Target.hpp"

namespace Agni::Cli
{
// Stable §4.2 reason codes aligned 1:1 with Wave 2 TargetError / ToolchainResolver.
inline constexpr std::string_view k_ReasonTargetUnknown = "target_unknown";
inline constexpr std::string_view k_ReasonCpuNativeCross = "cpu_native_cross";
inline constexpr std::string_view k_ReasonSdkMissing = "sdk_missing";
inline constexpr std::string_view k_ReasonSdkTargetMismatch = "sdk_target_mismatch";
inline constexpr std::string_view k_ReasonToolMissing = "tool_missing";
inline constexpr std::string_view k_ReasonRuntimeVariantMissing = "runtime_variant_missing";
inline constexpr std::string_view k_ReasonWrongMachine = "wrong_machine";
inline constexpr std::string_view k_ReasonSysrootIncomplete = "sysroot_incomplete";
inline constexpr std::string_view k_ReasonUnsupportedMode = "unsupported_mode";
inline constexpr std::string_view k_ReasonRunnerMissing = "runner_missing";
inline constexpr std::string_view k_ReasonSdkChanged = "sdk_changed";
inline constexpr std::string_view k_ReasonOutputConflict = "output_conflict";

enum class SdkSource
{
    None,
    Cli,
    Env,
    UserStore,
    Conventional
};

[[nodiscard]]
auto SdkSourceName(SdkSource source) noexcept -> std::string_view;

enum class TargetProvider
{
    HostNative,
    ExternalSdk,
    Unavailable
};

[[nodiscard]]
auto TargetProviderName(TargetProvider provider) noexcept -> std::string_view;

enum class ProbeStatus
{
    Passed,
    Failed,
    Skipped,
    Unavailable
};

[[nodiscard]]
auto ProbeStatusName(ProbeStatus status) noexcept -> std::string_view;

struct TargetProbeStage
{
    std::string m_Name;
    ProbeStatus m_Status = ProbeStatus::Skipped;
    std::int64_t m_ElapsedMs = 0;
    std::string m_Reason;
    std::string m_Detail;
    std::string m_Remediation;
};

struct TargetReason
{
    std::string m_Operation;
    std::string m_Reason;
    std::string m_Detail;
};

struct TargetToolInfo
{
    std::string m_Name;
    std::string m_Path;
    std::string m_Version;
    std::string m_Provenance;
};

struct SdkSelectionInfo
{
    SdkSource m_Source = SdkSource::None;
    std::filesystem::path m_Path;
    std::optional<std::int64_t> m_Schema;
    std::string m_Id;
    std::string m_Profile;
    std::string m_Triple;
    std::string m_Abi;
    std::string m_Libc;
    std::string m_Cpu;
    std::string m_Sysroot;
    std::string m_Interpreter;
    std::string m_RuntimeAbi;
    std::vector<std::string> m_IncludeRoots;
    std::vector<std::string> m_LibraryRoots;
    std::vector<std::string> m_RuntimeVariants;
    std::string m_Builtins;
    std::string m_Inventory = "files.json";
    bool m_Verified = false;
    std::size_t m_FilesChecked = 0;
    std::size_t m_FilesOk = 0;
};

struct TargetLinkSupport
{
    bool m_Executable = false;
    bool m_Static = false;
    bool m_Shared = false;
};

struct TargetExecutionSupport
{
    bool m_Direct = false;
    std::string m_Runner = "none";
};

struct TargetVerifyStatus
{
    bool m_Requested = false;
    bool m_Passed = false;
    bool m_FilesVerified = false;
    std::string m_LinkProbe = "not_run";
    std::string m_Detail;
    std::int64_t m_ElapsedMs = 0;
    std::vector<TargetProbeStage> m_Stages;

    [[nodiscard]]
    auto FindStage(std::string_view name) const noexcept -> const TargetProbeStage*;
};

struct DoctorVerifyOptions
{
    bool m_Verify = false;
    bool m_ProbeVersions = false;
    bool m_RunRequested = false;
    bool m_ProbeAgniExecutable = true;
    std::string m_RunnerPath;
    std::filesystem::path m_AgniExecutable;
    std::filesystem::path m_AgniHome;
    std::filesystem::path m_BundledTargetsDir;
    std::filesystem::path m_HostPrefixDir;
    unsigned m_BuildTimeoutMs = 60000U;
    unsigned m_RunTimeoutMs = 10000U;
};

struct TargetDoctorReport
{
    int m_Schema = 1;
    int m_DoctorSchema = 2;
    std::string m_CompilerVersion;
    std::string m_ToolchainId;
    std::string m_HostMode;
    std::string m_InventoryId;
    std::string m_Host;
    std::string m_HostOs;
    std::string m_Target;
    std::string m_Triple;
    TargetProvider m_Provider = TargetProvider::Unavailable;
    bool m_Check = false;
    bool m_Objects = false;
    TargetLinkSupport m_Link;
    TargetExecutionSupport m_Execution;
    std::vector<TargetReason> m_Reasons;
    SdkSelectionInfo m_Sdk;
    std::vector<TargetToolInfo> m_Tools;
    std::vector<std::string> m_RuntimeVariants;
    TargetVerifyStatus m_Verify;
    std::string m_Remediation;

    [[nodiscard]]
    auto HasReason(std::string_view reason) const -> bool;
    [[nodiscard]]
    auto Ok(bool requireVerify = false) const -> bool;
    [[nodiscard]]
    auto PrimaryReasonFor(std::string_view operation) const -> const TargetReason*;
    [[nodiscard]]
    auto FirstReason(std::string_view operation = {}) const -> std::string;
};

[[nodiscard]]
auto HostOsName() noexcept -> std::string_view;

[[nodiscard]]
auto IsHostTarget(const TargetDescription& target) noexcept -> bool;

[[nodiscard]]
auto AllowsHostCpu(const TargetDescription& target) noexcept -> bool;

// Returns conventional `<prefix>/share/agni/targets/<profile>/` relative to the executable.
[[nodiscard]]
auto ConventionalTargetSdkPath(std::string_view profile) -> std::filesystem::path;

// Returns conventional `<prefix>/share/agni/targets/` relative to the executable.
[[nodiscard]]
auto ConventionalTargetsRoot() -> std::filesystem::path;

// Precedence: CLI (`explicitSdkPath`) > `AGNI_TARGET_SDK` env (foreign targets only;
// never implicitly switches a host target) > active user-store SDK >
// conventional `<prefix>/share/agni/targets/<profile>/`.
[[nodiscard]]
auto ResolveSdkSelection(const TargetDescription& target, std::string_view explicitSdkPath,
                         const std::filesystem::path& agniHome = {},
                         const std::filesystem::path& bundledTargetsDir = {}) -> SdkSelectionInfo;

// Full target inspection aligned with §4.2 / Phase 10 doctor output.
[[nodiscard]]
auto InspectTarget(const TargetDescription& target, std::string_view explicitSdkPath,
                   const DoctorVerifyOptions& options) -> TargetDoctorReport;

// Legacy overload preserved for existing callers.
[[nodiscard]]
auto InspectTarget(const TargetDescription& target, std::string_view explicitSdkPath, bool verify,
                   bool probeVersions = true) -> TargetDoctorReport;

// Builds a §4.2 JSON report for an unknown target profile.
[[nodiscard]]
auto UnknownTargetDoctorReport(std::string_view targetName, std::string_view explicitSdkPath, bool verify)
    -> TargetDoctorReport;

// Versioned doctor formatters (preserving all legacy schema=1 JSON keys).
[[nodiscard]]
auto FormatDoctorJson(const TargetDoctorReport& report) -> std::string;
[[nodiscard]]
auto FormatDoctorText(const TargetDoctorReport& report) -> std::string;

[[nodiscard]]
auto FormatTargetDoctorJson(const TargetDoctorReport& report) -> std::string;

[[nodiscard]]
auto FormatTargetDoctorHuman(const TargetDoctorReport& report) -> std::string;

// Structured per-target capability object appended to `agni capabilities` `targets[]`.
[[nodiscard]]
auto TargetCapabilityObjectJson(const TargetDoctorReport& report) -> std::string;
[[nodiscard]]
auto TargetCapabilityObjectJson(const TargetDescription& target, std::string_view explicitSdkPath = {}) -> std::string;

// Dynamic top-level `cross_compilation` field derived from actual host/SDK state.
[[nodiscard]]
auto CrossCompilationCapability(std::string_view explicitSdkPath = {}) -> std::string;

// Thin default-host entry point for `agni doctor [--verify] [--format json|human|text] [--json]`.
[[nodiscard]]
auto RunDoctorCommand(std::span<const char* const> arguments) -> int;

// Target SDK lifecycle entry points.
[[nodiscard]]
auto RunTargetListCommand(std::span<const char* const> arguments) -> int;
[[nodiscard]]
auto RunTargetAddCommand(std::span<const char* const> arguments) -> int;
[[nodiscard]]
auto RunTargetRemoveCommand(std::span<const char* const> arguments) -> int;

// Entry point for `agni target <doctor|list|add|remove> ...`.
// Always emits a single valid JSON document on stdout when `--format json` is requested.
[[nodiscard]]
auto RunTargetCommand(std::span<const char* const> arguments) -> int;

} // namespace Agni::Cli
