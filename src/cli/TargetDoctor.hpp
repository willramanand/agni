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
inline constexpr std::string_view k_ReasonAndroidNdkMissing = "android_ndk_missing";
inline constexpr std::string_view k_ReasonAndroidNdkRevision = "android_ndk_revision";
inline constexpr std::string_view k_ReasonAndroidApiConflict = "android_api_conflict";
inline constexpr std::string_view k_ReasonAndroidAbiMismatch = "android_abi_mismatch";
inline constexpr std::string_view k_ReasonAndroidRuntimeMissing = "android_runtime_missing";
inline constexpr std::string_view k_ReasonAndroidRuntimeAbi = "android_runtime_abi";
inline constexpr std::string_view k_ReasonAndroidLinkInput = "android_link_input";
inline constexpr std::string_view k_ReasonAndroidPageAlignment = "android_page_alignment";
inline constexpr std::string_view k_ReasonAndroidOperationUnsupported = "android_operation_unsupported";
inline constexpr std::string_view k_ReasonAndroidRunnerRequired = "android_runner_required";

enum class CapabilityStatus
{
    Unprobed,
    Installed,
    Verified,
    Unsupported
};

[[nodiscard]]
auto CapabilityStatusName(CapabilityStatus status) noexcept -> std::string_view;

enum class SdkSource
{
    None,
    Cli,
    Env,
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
};

struct TargetDoctorReport
{
    int m_Schema = 2;
    std::string m_Host;
    std::string m_HostOs;
    std::string m_Target;
    std::string m_Triple;
    TargetProvider m_Provider = TargetProvider::Unavailable;
    CapabilityStatus m_CapabilityStatus = CapabilityStatus::Unprobed;
    int m_AndroidApi = 0;
    std::string m_NdkSource = "none";
    std::filesystem::path m_NdkPath;
    std::string m_NdkRevision;
    std::string m_NdkHostTag;
    bool m_NdkVerified = false;
    bool m_Check = false;
    bool m_Objects = false;
    TargetLinkSupport m_Link;
    TargetExecutionSupport m_Execution;
    std::vector<TargetReason> m_Reasons;
    SdkSelectionInfo m_Sdk;
    std::vector<TargetToolInfo> m_Tools;
    std::vector<std::string> m_RuntimeVariants;
    TargetVerifyStatus m_Verify;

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

// Precedence: CLI (`explicitSdkPath`) > `AGNI_TARGET_SDK` env (foreign targets only;
// never implicitly switches a host target) > conventional `<prefix>/share/agni/targets/<profile>/`.
[[nodiscard]]
auto ResolveSdkSelection(const TargetDescription& target, std::string_view explicitSdkPath) -> SdkSelectionInfo;

// Full target inspection aligned with §4.2 doctor output. When `verify` is true,
// checks `files.json` SHA256 digests and runs a real link probe in a private temp dir.
// For Android targets, performs a shared-only PIC probe (no main / no executable test).
[[nodiscard]]
auto InspectTarget(const TargetDescription& target, std::string_view explicitSdkPath, bool verify,
                   bool probeVersions = true, std::string_view explicitNdkPath = {}, int androidApi = 0)
    -> TargetDoctorReport;

// Builds a §4.2 JSON report for an unknown target profile.
[[nodiscard]]
auto UnknownTargetDoctorReport(std::string_view targetName, std::string_view explicitSdkPath, bool verify)
    -> TargetDoctorReport;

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

// Entry point for `agni target doctor --target <profile> [--target-sdk PATH] [--verify] [--format json|human]`.
// Always emits a single valid JSON document on stdout when `--format json` is requested.
[[nodiscard]]
auto RunTargetCommand(std::span<const char* const> arguments) -> int;

} // namespace Agni::Cli
