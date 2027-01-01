#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Target.hpp"
#include "target/ObjectFormat.hpp"

namespace Agni
{

// Stable failure reason codes (§4.2).
enum class TargetErrorReason : uint8_t
{
    TargetUnknown,
    CpuNativeCross,
    SdkMissing,
    SdkTargetMismatch,
    ToolMissing,
    RuntimeVariantMissing,
    WrongMachine,
    SysrootIncomplete,
    UnsupportedMode,
    RunnerMissing,
    SdkChanged,
    OutputConflict,
    AndroidNdkMissing,
    AndroidNdkRevision,
    AndroidApiConflict,
    AndroidAbiMismatch,
    AndroidRuntimeMissing,
    AndroidRuntimeAbi,
    AndroidLinkInput,
    AndroidPageAlignment,
    AndroidOperationUnsupported,
    AndroidRunnerRequired
};

[[nodiscard]]
auto TargetErrorReasonCode(TargetErrorReason reason) noexcept -> std::string_view;

[[nodiscard]]
auto ParseTargetErrorReason(std::string_view code) noexcept -> std::optional<TargetErrorReason>;

struct TargetError
{
    TargetErrorReason m_Reason = TargetErrorReason::TargetUnknown;
    std::string m_Message;
    std::string m_Target;
    std::string m_Detail;

    [[nodiscard]]
    auto ReasonCode() const noexcept -> std::string_view
    {
        return TargetErrorReasonCode(m_Reason);
    }

    auto operator==(const TargetError&) const -> bool = default;
};

enum class BuildOperation : uint8_t
{
    Check,
    EmitObj,
    Build,
    Run,
    TestBuild,
    TestRun,
    Bench,
    Fuzz
};

enum class ArtifactKind : uint8_t
{
    None,
    Object,
    Executable,
    SharedLibrary,
    StaticLibrary,
    TestExecutable
};

enum class RuntimeVariantKind : uint8_t
{
    O0,
    O0Trace,
    O2,
    O2Trace,
    Asan,
    Tsan
};

[[nodiscard]]
auto RuntimeVariantName(RuntimeVariantKind variant) noexcept -> std::string_view;

[[nodiscard]]
auto ParseRuntimeVariant(std::string_view name) noexcept -> std::optional<RuntimeVariantKind>;

enum class SdkSelectionMode : uint8_t
{
    None,
    HostEmbedded,
    ExternalDirectory
};

struct HostContext
{
    std::string m_HostProfile;
    std::string m_HostOs;
    std::string m_HostArch;
    bool m_HasLlvmCodegen = true;
    bool m_HasHostLinker = true;
    bool m_HasHostArchiver = true;
    bool m_HasHostRuntime = true;
    bool m_HasHostAsan = false;
    bool m_HasHostTsan = false;
    bool m_HasHostSharedLink = true;
    bool m_CaseInsensitiveFs = false;
    std::string m_LlvmVersion;
    std::string m_HostLinkerPath;
    std::string m_HostArchiverPath;
    std::string m_ExplicitRunner;
    std::string m_ExplicitRunnerTarget;
};

struct TargetRequest
{
    std::string m_TargetProfile;
    BuildOperation m_Operation = BuildOperation::Build;
    ArtifactKind m_ArtifactKind = ArtifactKind::Executable;
    std::string m_Cpu;
    std::vector<std::string> m_TargetFeatureChanges;
    int m_OptLevel = 0;
    int m_DebugLevel = 0;
    bool m_TraceResources = false;
    bool m_AddressSanitizer = false;
    bool m_ThreadSanitizer = false;
    bool m_Fuzzer = false;
    bool m_SharedDeps = false;
    bool m_Lto = false;
    std::string m_SdkPath;
    std::string m_RunnerPath;
    std::string m_OutputPath;
    std::string m_ImportLibPath;
    std::string m_PdbPath;
    std::string m_HeaderPath;
};

struct TargetSemantics
{
    std::string m_Profile;
    std::string m_Os;
    std::string m_Arch;
    std::string m_Abi;
    std::string m_Environment;
    std::string m_LlvmTriple;
    std::string m_LlvmDatalayout;
    std::string m_DefaultCpu;
    ObjectFormat m_ObjectFormat = ObjectFormat::Elf;
    unsigned m_PointerBits = 0;
    bool m_IsHost = false;
    bool m_AllowsHostCpu = false;
    bool m_CanEmitObject = false;
    LinkSupport m_LinkSupport = LinkSupport::Unavailable;
    ExecutionSupport m_ExecutionSupport = ExecutionSupport::Unavailable;
    std::string m_ExecutableSuffix;
    std::string m_SharedLibraryPrefix;
    std::string m_SharedLibrarySuffix;
    std::string m_StaticLibraryPrefix;
    std::string m_StaticLibrarySuffix;
    std::string m_ObjectSuffix;
    std::string m_ImportLibrarySuffix;
    std::string m_DebugInfoFormat;
    std::string m_DefaultElfInterpreter;
    uint16_t m_ExpectedMachine = 0;
    bool m_NeedsPic = false;
    bool m_HasComdats = false;
};

struct ToolchainRequirements
{
    bool m_NeedsLlvmCodegen = false;
    bool m_NeedsSdk = false;
    bool m_NeedsSysroot = false;
    bool m_NeedsTargetLibs = false;
    bool m_NeedsLinker = false;
    bool m_NeedsArchiver = false;
    bool m_NeedsRuntimeObject = false;
    bool m_NeedsBuiltins = false;
    bool m_NeedsExecutableCrt = false;
    bool m_NeedsPicRuntime = false;
    bool m_NeedsSharedLink = false;
    bool m_NeedsRunner = false;
    bool m_RequiresAddressSanitizer = false;
    bool m_RequiresThreadSanitizer = false;
    bool m_RequiresFuzzer = false;
    RuntimeVariantKind m_RuntimeVariant = RuntimeVariantKind::O0;
};

struct SdkSelection
{
    SdkSelectionMode m_Mode = SdkSelectionMode::None;
    std::string m_RootPath;
    std::string m_TargetProfile;
    std::string m_ManifestPath;
    std::string m_InventoryPath;
};

struct RuntimeSelection
{
    RuntimeVariantKind m_Variant = RuntimeVariantKind::O0;
    bool m_FromExternalSdk = false;
    bool m_IsPic = false;
    std::string m_ObjectPath;
    std::string m_BuiltinsPath;
    std::string m_ObjectSha256;
    std::string m_BuiltinsSha256;
    std::string m_RuntimeAbi;
};

struct ResolvedToolchain
{
    TargetSemantics m_Semantics;
    ToolchainRequirements m_Requirements;
    SdkSelection m_Sdk;
    RuntimeSelection m_Runtime;
    std::string m_LinkerKind;
    std::string m_LinkerPath;
    std::string m_ArchiverPath;
    std::string m_SysrootPath;
    std::string m_Interpreter;
    std::vector<std::string> m_IncludeRoots;
    std::vector<std::string> m_LibraryRoots;
    std::string m_SdkStamp;
    bool m_IsCrossCompile = false;
};

struct ArtifactPlan
{
    ArtifactKind m_Kind = ArtifactKind::None;
    std::string m_PrimaryOutput;
    std::string m_ImportLibrary;
    std::string m_DebugSidecar;
    std::string m_HeaderOutput;
    bool m_NeedsPic = false;
    bool m_NeedsExecutableCrt = false;
    bool m_NeedsRuntimeObject = false;
    bool m_NeedsBuiltins = false;
    bool m_NeedsLinker = false;
    bool m_NeedsArchiver = false;
};

struct ExecutionPlan
{
    ExecutionSupport m_Mode = ExecutionSupport::Unavailable;
    std::string m_TargetProfile;
    std::string m_ExecutablePath;
    std::string m_RunnerPath;
    std::vector<std::string> m_RunnerPrefixArgs;
    std::string m_SysrootPath;
    std::string m_Interpreter;
};

// Derives target semantics relative to `host` without filesystem or LLVM queries.
// Also supports synthetic future target descriptors (§12.2.1).
[[nodiscard]]
auto DeriveTargetSemantics(const TargetDescription& target, const HostContext& host, bool hasVerifiedSdk = false,
                           bool hasExplicitRunner = false) noexcept -> TargetSemantics;

// Resolves the requested runtime variant without silent fallback.
[[nodiscard]]
auto ResolveRuntimeVariant(int optLevel, bool traceResources, bool addressSanitizer, bool threadSanitizer) noexcept
    -> std::expected<RuntimeVariantKind, TargetError>;

// Enforces §3.2 minimum toolchain requirements matrix for each operation & artifact kind.
[[nodiscard]]
auto DeriveToolchainRequirements(const TargetRequest& request) noexcept
    -> std::expected<ToolchainRequirements, TargetError>;

// Validates `--cpu` and `--target-feature` against `target` and `host`.
// Rejects `--cpu=native` on foreign targets with `TargetErrorReason::CpuNativeCross`.
[[nodiscard]]
auto ValidateTargetCpuRequest(const TargetDescription& target, const HostContext& host, std::string_view cpu,
                              const std::vector<std::string>& featureChanges) -> std::expected<void, TargetError>;

// Selects host embedded runtime or explicit external target SDK based on requirements.
[[nodiscard]]
auto SelectSdk(const TargetDescription& target, const HostContext& host, const ToolchainRequirements& requirements,
               std::string_view explicitSdkPath) -> std::expected<SdkSelection, TargetError>;

// Pure artifact output planning and conflict detection (case-aware for Windows).
[[nodiscard]]
auto PlanArtifactPure(const TargetSemantics& semantics, const ToolchainRequirements& requirements,
                      const TargetRequest& request, bool caseInsensitiveFs) -> std::expected<ArtifactPlan, TargetError>;

// Pure execution planning: direct on host, explicit runner for foreign targets, never silent fallback.
[[nodiscard]]
auto PlanExecutionPure(const TargetSemantics& semantics, const HostContext& host, std::string_view executablePath,
                       std::string_view explicitRunner, std::string_view sysrootPath, std::string_view interpreter)
    -> std::expected<ExecutionPlan, TargetError>;

// Checks whether a machine identifier (COFF Machine or ELF e_machine) matches `semantics`.
[[nodiscard]]
auto VerifyMachineMatchesTarget(const TargetSemantics& semantics, uint16_t observedMachine)
    -> std::expected<void, TargetError>;

} // namespace Agni
