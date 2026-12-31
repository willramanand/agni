#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "Target.hpp"
#include "target/TargetPlan.hpp"
#include "target/TargetSdkManifest.hpp"

namespace Agni
{

struct VerifiedTargetSdk
{
    std::filesystem::path m_Root;
    TargetSdkManifest m_Manifest;
    TargetSdkInventory m_Inventory;
    std::string m_ManifestSha256;
    std::string m_InventorySha256;
    std::string m_ProvenanceStamp;
};

// Constructs a HostContext from the running host target and environment flags.
[[nodiscard]]
auto MakeHostContext(const TargetDescription& host = HostTarget()) -> HostContext;

// Loads, confines, parses, and verifies an external target SDK directory on disk.
// Rejects missing files, symlink escapes, hardlinks, digest mismatches, duplicate keys,
// wrong target tuples, missing required variants, and mismatched runtime ABIs.
[[nodiscard]]
auto LoadAndVerifyTargetSdk(const std::filesystem::path& sdkRoot, const TargetDescription& target,
                            std::optional<RuntimeVariantKind> requiredVariant = std::nullopt,
                            std::string_view expectedRuntimeAbi = "1", bool verifyAllFiles = true)
    -> std::expected<VerifiedTargetSdk, TargetError>;

// Computes a deterministic provenance stamp over a verified manifest + inventory.
[[nodiscard]]
auto ComputeSdkProvenanceStamp(const TargetSdkManifest& manifest, std::string_view manifestSha256,
                               std::string_view inventorySha256) -> std::string;

// Checks whether a previously recorded SDK stamp still matches `sdk`.
// Returns TargetErrorReason::SdkChanged on mismatch.
[[nodiscard]]
auto CheckSdkStamp(const VerifiedTargetSdk& sdk, std::string_view recordedStamp) -> std::expected<void, TargetError>;

// Full shared toolchain resolution pipeline for any operation & artifact kind.
// Pure Check needs no SDK/LLVM/linker; EmitObj needs only LLVM codegen;
// StaticLib needs PIC runtime + archiver without executable CRT;
// Exe/Shared/TestExe need runtime + target libs + linker;
// Run/TestRun additionally require an explicit compatible ExecutionPlan.
[[nodiscard]]
auto ResolveToolchain(const TargetRequest& request, const HostContext& host, std::string_view expectedRuntimeAbi = "1")
    -> std::expected<ResolvedToolchain, TargetError>;

// Plans artifact outputs and checks primary/secondary conflicts.
[[nodiscard]]
auto PlanArtifact(const ResolvedToolchain& toolchain, const HostContext& host, const TargetRequest& request)
    -> std::expected<ArtifactPlan, TargetError>;

// Plans execution: direct on host, explicit runner for foreign targets, never silent fallback.
[[nodiscard]]
auto PlanExecution(const ResolvedToolchain& toolchain, const HostContext& host, std::string_view executablePath,
                   std::string_view explicitRunner = {}) -> std::expected<ExecutionPlan, TargetError>;

} // namespace Agni
