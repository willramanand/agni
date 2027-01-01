#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "Target.hpp"
#include "target/TargetPlan.hpp"
#include "toolchain/EnvironmentFilter.hpp"
#include "toolchain/HostLayout.hpp"
#include "toolchain/HostManifest.hpp"

namespace Agni::Toolchain
{

enum class LinkFlavor : uint8_t
{
    None,
    ElfGnu,
    CoffMsvc,
    CoffGnu
};

[[nodiscard]]
auto LinkFlavorName(LinkFlavor flavor) noexcept -> std::string_view;

[[nodiscard]]
auto DeriveLinkFlavor(const TargetDescription& target) noexcept -> LinkFlavor;

enum class OperationKind : uint8_t
{
    Version,
    Help,
    Fmt,
    New,
    Check,
    EmitObj,
    Build,
    Run,
    TestBuild,
    TestRun,
    Bench,
    Fuzz,
    BindC
};

[[nodiscard]]
auto OperationKindName(OperationKind op) noexcept -> std::string_view;

enum class SdkOrigin : uint8_t
{
    None,
    CliFlag,
    EnvVar,
    ActivatedUserStore,
    Bundled
};

[[nodiscard]]
auto SdkOriginName(SdkOrigin origin) noexcept -> std::string_view;

struct ToolRequirements
{
    bool m_NeedsLlvm = false;
    bool m_NeedsLibclang = false;
    bool m_NeedsClang = false;
    bool m_NeedsResourceDir = false;
    bool m_NeedsLinker = false;
    bool m_NeedsArchiver = false;
    bool m_NeedsSdk = false;
    bool m_NeedsTargetIncludes = false;
    bool m_NeedsRuntimeObject = false;
    bool m_NeedsBuiltins = false;
    bool m_NeedsExecutableCrt = false;
    bool m_NeedsVendors = false;
    bool m_NeedsPicRuntime = false;
    bool m_NeedsSharedLink = false;
    bool m_NeedsRunner = false;
    bool m_NeedsSymbolizer = false;
    bool m_NeedsProfdata = false;
    bool m_NeedsCov = false;
    RuntimeVariantKind m_RuntimeVariant = RuntimeVariantKind::O0;
};

struct ToolchainRequest
{
    OperationKind m_Operation = OperationKind::Build;
    ArtifactKind m_ArtifactKind = ArtifactKind::Executable;
    std::string m_TargetProfile;
    std::string m_TargetSelectionSource;
    std::string m_Backend = "auto";
    int m_OptLevel = 0;
    int m_DebugLevel = 0;
    bool m_TraceResources = false;
    bool m_AddressSanitizer = false;
    bool m_ThreadSanitizer = false;
    bool m_Fuzzer = false;
    bool m_Lto = false;
    bool m_SharedDeps = false;
    bool m_HasCImports = false;
    bool m_HasCSources = false;
    bool m_HasVendorDeps = false;
    bool m_NeedsCoverage = false;
    bool m_NeedsProfile = false;
    bool m_NeedsSymbolizer = false;
    std::string m_Cpu;
    std::vector<std::string> m_TargetFeatureChanges;
    std::string m_ExplicitSdkPath;
    std::string m_RunnerPath;
    std::vector<std::string> m_UsedVendorNames;
};

struct ResolutionInputs
{
    EnvMap m_Env;
    std::filesystem::path m_ActivatedUserSdkPath;
    std::string m_ActivatedUserSdkId;
    std::string m_ExpectedRuntimeAbi = "1";
    bool m_VerifySdkOnDisk = false;
    bool m_AllowLegacyForeignEnvSdkIgnore = false;
    std::map<ToolRole, std::filesystem::path> m_DevToolPaths;
    std::filesystem::path m_DevResourceDir;
};

struct ResolvedSdkInfo
{
    SdkOrigin m_Origin = SdkOrigin::None;
    std::filesystem::path m_Root;
    std::string m_Profile;
    std::string m_SdkId;
    std::string m_RuntimeAbi;
    std::string m_ManifestSha256;
    std::string m_InventorySha256;
    std::string m_SysrootPath;
    std::string m_Interpreter;
    std::vector<std::string> m_IncludeRoots;
    std::vector<std::string> m_LibraryRoots;
    std::string m_RuntimeObjectPath;
    std::string m_BuiltinsPath;
};

struct LibraryIdentity
{
    std::string m_LlvmPath;
    uint64_t m_LlvmSize = 0;
    int64_t m_LlvmMtimeNs = 0;
    std::string m_LlvmProvenance;
    std::string m_LibclangPath;
    uint64_t m_LibclangSize = 0;
    int64_t m_LibclangMtimeNs = 0;
    std::string m_LibclangProvenance;

    [[nodiscard]]
    auto Empty() const noexcept -> bool
    {
        return m_LlvmPath.empty() && m_LibclangPath.empty();
    }

    [[nodiscard]]
    auto FormatKey() const -> std::string;

    auto operator==(const LibraryIdentity&) const -> bool = default;
};

// Tagged length-delimited cache invalidation keys separating codegen, C-header,
// link, and runner layers (§3.6).
struct ToolchainIdentity
{
    std::string m_CodegenKey;
    std::string m_CHeaderKey;
    std::string m_LinkKey;
    std::string m_RunnerKey;
    std::string m_LibraryKey;
    std::string m_CombinedKey;

    auto operator==(const ToolchainIdentity&) const -> bool = default;
};

struct ResolutionTrace
{
    std::vector<std::string> m_Steps;
    std::string m_TargetSource;
    std::string m_SdkSource;
    std::string m_ModeSource;
    bool m_PerformedSdkScan = false;
    bool m_CheckedLlvm = false;
    bool m_CheckedLinker = false;
};

struct ResolvedHostToolchain
{
    ToolchainMode m_Mode = ToolchainMode::System;
    HostToolSet m_Tools;
    TargetDescription m_Target;
    std::string m_TargetProfile;
    ToolRequirements m_Required;
    LinkFlavor m_LinkFlavor = LinkFlavor::None;
    ResolvedSdkInfo m_Sdk;
    LibraryIdentity m_LibraryIdentity;
    ToolchainIdentity m_Identity;
    ScopedSubprocessEnv m_SubprocessEnv;
    ResolutionTrace m_Trace;
};

// Looks up a target description, including `windows-x64-gnu` experimental UCRT profile.
[[nodiscard]]
auto LookupTargetProfile(std::string_view profile) noexcept -> const TargetDescription*;

// Computes exact per-operation tool requirements (§3.4).
[[nodiscard]]
auto DeriveToolRequirements(const ToolchainRequest& request, LinkFlavor linkFlavor) noexcept
    -> std::expected<ToolRequirements, ToolchainError>;

// Selects and validates a target SDK according to strict precedence:
// --target-sdk > AGNI_TARGET_SDK > activated user store SDK > bundled share/agni/targets/<profile>.
[[nodiscard]]
auto SelectTargetSdk(const TargetDescription& target, const HostLayout& layout, const ResolutionInputs& inputs,
                     std::string_view explicitCliSdkPath, std::optional<RuntimeVariantKind> requiredVariant)
    -> std::expected<ResolvedSdkInfo, ToolchainError>;

// Computes tagged length-delimited invalidation keys separating codegen, C-header, link, and runner layers.
[[nodiscard]]
auto ComputeToolchainIdentity(const ResolvedHostToolchain& plan, const ToolchainRequest& request) -> ToolchainIdentity;

// Process-bound library identity compatibility check for daemon/worker reuse (§3.6).
// Returns false if a mapped LLVM or libclang binary differs in path, provenance, size, or mtime.
[[nodiscard]]
auto IsWorkerCompatible(const LibraryIdentity& activeLibIdentity,
                        const ResolvedHostToolchain& requestedPlan) noexcept -> bool;

// Unified toolchain resolution entrypoint for direct CLI, project builds, daemon, LSP, and doctor.
[[nodiscard]]
auto ResolveToolchainPlan(const ToolchainRequest& request, const HostLayout& layout, const ResolutionInputs& inputs)
    -> std::expected<ResolvedHostToolchain, ToolchainError>;

} // namespace Agni::Toolchain
