#include "driver/link/ToolchainResolver.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "DiagnosticRender.hpp"
#include "NativeTools.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"

namespace Agni
{
namespace
{

namespace Fs = std::filesystem;

constexpr size_t k_MaxSdkManifestBytes = size_t{4} * 1024 * 1024;
constexpr size_t k_MaxSdkInventoryBytes = size_t{16} * 1024 * 1024;
constexpr size_t k_MaxSdkFileBytes = size_t{256} * 1024 * 1024;

[[nodiscard]]
auto MakeResolverError(TargetErrorReason reason, std::string message, std::string_view target = {},
                       std::string detail = {}) -> std::unexpected<TargetError>
{
    return std::unexpected(TargetError{reason, std::move(message), std::string(target), std::move(detail)});
}

[[nodiscard]]
auto BoundedReadErrorReason(BoundedRead::Status status) noexcept -> TargetErrorReason
{
    switch (status)
    {
    case BoundedRead::Status::Ok:
    case BoundedRead::Status::TooLarge:
    case BoundedRead::Status::NotRegular:
    case BoundedRead::Status::Unreadable:
    case BoundedRead::Status::Outside:
    case BoundedRead::Status::HardLink:
        return TargetErrorReason::SysrootIncomplete;
    }
    return TargetErrorReason::SysrootIncomplete;
}

[[nodiscard]]
auto ReadSdkFile(const Fs::path& canonicalRoot, std::string_view relPath, size_t maxBytes, std::string_view role,
                 std::string_view targetName) -> std::expected<std::string, TargetError>
{
    const Fs::path k_Full = canonicalRoot / Fs::path(relPath);
    const auto k_NoLinks = TryRequireNoLinks(canonicalRoot, Fs::path(relPath), role);
    if (!k_NoLinks)
    {
        return MakeResolverError(TargetErrorReason::SysrootIncomplete,
                                 std::string(role) + " rejected link traversal: " + k_NoLinks.error(), targetName,
                                 std::string(relPath));
    }
    auto read = ReadBoundedConfined(k_Full, maxBytes, canonicalRoot);
    if (read.m_Status != BoundedRead::Status::Ok)
    {
        return MakeResolverError(BoundedReadErrorReason(read.m_Status),
                                 "cannot safely read " + std::string(role) + " '" + std::string(relPath) + "'",
                                 targetName, std::string(relPath));
    }
    return std::move(read.m_Text);
}

[[nodiscard]]
auto VerifyDirectoryExistsConfined(const Fs::path& canonicalRoot, std::string_view relPath, std::string_view role,
                                   std::string_view targetName) -> std::expected<void, TargetError>
{
    const auto k_NoLinks = TryRequireNoLinks(canonicalRoot, Fs::path(relPath), role);
    if (!k_NoLinks)
    {
        return MakeResolverError(TargetErrorReason::SysrootIncomplete,
                                 std::string(role) + " rejected link traversal: " + k_NoLinks.error(), targetName,
                                 std::string(relPath));
    }
    std::error_code ec;
    const Fs::path k_Full = canonicalRoot / Fs::path(relPath);
    const auto k_Status = Fs::symlink_status(k_Full, ec);
    if (ec || !Fs::is_directory(k_Status))
    {
        return MakeResolverError(TargetErrorReason::SysrootIncomplete,
                                 "required SDK directory missing: " + std::string(role) + " '" + std::string(relPath) +
                                     "'",
                                 targetName, std::string(relPath));
    }
    return {};
}

[[nodiscard]]
auto IsPathUnderRoot(const Fs::path& canonicalRoot, const Fs::path& candidate) -> bool
{
    auto rootIt = canonicalRoot.begin();
    auto candIt = candidate.begin();
    for (; rootIt != canonicalRoot.end(); ++rootIt, ++candIt)
    {
        if (candIt == candidate.end() || *rootIt != *candIt)
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]]
auto ComputeHostStamp(const HostContext& host) -> std::string
{
    std::string payload;
    payload.append("host|");
    payload.append(host.m_HostProfile);
    payload.push_back('|');
    payload.append(host.m_HostOs);
    payload.push_back('|');
    payload.append(host.m_HostArch);
    payload.push_back('|');
    payload.append(host.m_LlvmVersion);
    payload.push_back('|');
    payload.append(host.m_HostLinkerPath);
    payload.push_back('|');
    payload.append(host.m_HostArchiverPath);
    return Sha256Hex(payload);
}

void AppendField(std::string& out, std::string_view value)
{
    out += std::to_string(value.size());
    out.push_back(':');
    out.append(value);
    out.push_back('\n');
}

} // namespace

auto MakeHostContext(const TargetDescription& host) -> HostContext
{
    HostContext ctx;
    if (host.m_Name != nullptr)
    {
        ctx.m_HostProfile = host.m_Name;
    }
    if (host.m_Os != nullptr)
    {
        ctx.m_HostOs = host.m_Os;
    }
    if (host.m_Arch != nullptr)
    {
        ctx.m_HostArch = host.m_Arch;
    }
#ifdef _WIN32
    ctx.m_CaseInsensitiveFs = true;
#else
    ctx.m_CaseInsensitiveFs = ctx.m_HostOs == "windows";
#endif
    if (const auto k_Runner = TryAgniEnv("TARGET_RUNNER"); k_Runner && *k_Runner && !(*k_Runner)->empty())
    {
        ctx.m_ExplicitRunner = **k_Runner;
    }
    if (const auto k_RunnerTarget = TryAgniEnv("TARGET_RUNNER_TARGET");
        k_RunnerTarget && *k_RunnerTarget && !(*k_RunnerTarget)->empty())
    {
        ctx.m_ExplicitRunnerTarget = **k_RunnerTarget;
    }
    return ctx;
}

auto ComputeSdkProvenanceStamp(const TargetSdkManifest& manifest, std::string_view manifestSha256,
                               std::string_view inventorySha256) -> std::string
{
    std::string payload;
    AppendField(payload, "agni-target-sdk-stamp-v1");
    AppendField(payload, std::to_string(manifest.m_Schema));
    AppendField(payload, manifest.m_Profile);
    AppendField(payload, manifest.m_Triple);
    AppendField(payload, manifest.m_Abi);
    AppendField(payload, manifest.m_Libc);
    AppendField(payload, manifest.m_Cpu);
    AppendField(payload, manifest.m_RuntimeAbi);
    AppendField(payload, manifest.m_Interpreter);
    if (manifest.m_Schema == k_TargetSdkSchemaVersionV2)
    {
        AppendField(payload, manifest.m_Environment);
        AppendField(payload, manifest.m_ObjectFormat);
        AppendField(payload, manifest.m_LinkRecipe);
    }
    AppendField(payload, manifestSha256);
    AppendField(payload, inventorySha256);

    std::vector<const TargetSdkRuntimeVariant*> sortedVariants;
    sortedVariants.reserve(manifest.m_RuntimeVariants.size());
    for (const auto& variant : manifest.m_RuntimeVariants)
    {
        sortedVariants.push_back(&variant);
    }
    std::sort(sortedVariants.begin(), sortedVariants.end(),
              [](const TargetSdkRuntimeVariant* left, const TargetSdkRuntimeVariant* right)
              {
                  return left->m_Name < right->m_Name;
              });
    for (const auto* variant : sortedVariants)
    {
        AppendField(payload, variant->m_Name);
        AppendField(payload, variant->m_Path);
        AppendField(payload, variant->m_Sha256);
        AppendField(payload, variant->m_IsPic ? "pic" : "nopic");
    }
    AppendField(payload, manifest.m_Builtins.m_Path);
    AppendField(payload, manifest.m_Builtins.m_Sha256);
    AppendField(payload, manifest.m_Builtins.m_IsPic ? "pic" : "nopic");
    return Sha256Hex(payload);
}

auto CheckSdkStamp(const VerifiedTargetSdk& sdk, std::string_view recordedStamp) -> std::expected<void, TargetError>
{
    if (recordedStamp.empty() || sdk.m_ProvenanceStamp != recordedStamp)
    {
        return MakeResolverError(TargetErrorReason::SdkChanged,
                                 "target SDK provenance stamp changed for '" + sdk.m_Manifest.m_Profile + "'",
                                 sdk.m_Manifest.m_Profile, sdk.m_ProvenanceStamp);
    }
    return {};
}

auto LoadAndVerifyTargetSdk(const std::filesystem::path& sdkRoot, const TargetDescription& target,
                            std::optional<RuntimeVariantKind> requiredVariant, std::string_view expectedRuntimeAbi,
                            bool verifyAllFiles) -> std::expected<VerifiedTargetSdk, TargetError>
{
    const std::string_view k_TargetName = target.m_Name != nullptr ? target.m_Name : "";
    if (sdkRoot.empty())
    {
        return MakeResolverError(TargetErrorReason::SdkMissing, "target SDK directory path is empty", k_TargetName);
    }

    std::error_code ec;
    if (!Fs::exists(sdkRoot, ec) || ec || !Fs::is_directory(sdkRoot, ec) || ec)
    {
        return MakeResolverError(TargetErrorReason::SdkMissing,
                                 "target SDK directory does not exist: '" + sdkRoot.string() + "'", k_TargetName,
                                 sdkRoot.string());
    }
    const Fs::path k_CanonicalRoot = Fs::canonical(sdkRoot, ec);
    if (ec)
    {
        return MakeResolverError(TargetErrorReason::SdkMissing,
                                 "cannot canonicalize target SDK directory: '" + sdkRoot.string() + "'", k_TargetName,
                                 sdkRoot.string());
    }

    const auto k_ManifestText =
        ReadSdkFile(k_CanonicalRoot, "target-sdk.json", k_MaxSdkManifestBytes, "target SDK manifest", k_TargetName);
    if (!k_ManifestText)
    {
        return std::unexpected(k_ManifestText.error());
    }
    const std::string k_ManifestSha = Sha256Hex(*k_ManifestText);

    auto manifest = ParseTargetSdkManifest(*k_ManifestText);
    if (!manifest)
    {
        return std::unexpected(manifest.error());
    }

    const auto k_PreCheck = ValidateManifestForTarget(*manifest, target, requiredVariant, expectedRuntimeAbi, nullptr);
    if (!k_PreCheck)
    {
        return std::unexpected(k_PreCheck.error());
    }

    const auto k_InventoryText = ReadSdkFile(k_CanonicalRoot, manifest->m_InventoryPath, k_MaxSdkInventoryBytes,
                                             "target SDK inventory", k_TargetName);
    if (!k_InventoryText)
    {
        return std::unexpected(k_InventoryText.error());
    }
    const std::string k_InventorySha = Sha256Hex(*k_InventoryText);
    if (!manifest->m_InventorySha256.empty() && manifest->m_InventorySha256 != k_InventorySha)
    {
        return MakeResolverError(TargetErrorReason::SdkChanged,
                                 "target SDK inventory digest does not match manifest inventorySha256", k_TargetName,
                                 k_InventorySha);
    }

    auto inventory = ParseTargetSdkInventory(*k_InventoryText);
    if (!inventory)
    {
        return std::unexpected(inventory.error());
    }

    const auto k_PostCheck =
        ValidateManifestForTarget(*manifest, target, requiredVariant, expectedRuntimeAbi, &(*inventory));
    if (!k_PostCheck)
    {
        return std::unexpected(k_PostCheck.error());
    }

    const auto k_SysrootOk =
        VerifyDirectoryExistsConfined(k_CanonicalRoot, manifest->m_Sysroot, "sysroot", k_TargetName);
    if (!k_SysrootOk)
    {
        return std::unexpected(k_SysrootOk.error());
    }
    for (const auto& inc : manifest->m_IncludeRoots)
    {
        const auto k_IncOk = VerifyDirectoryExistsConfined(k_CanonicalRoot, inc, "include root", k_TargetName);
        if (!k_IncOk)
        {
            return std::unexpected(k_IncOk.error());
        }
    }
    for (const auto& lib : manifest->m_LibraryRoots)
    {
        const auto k_LibOk = VerifyDirectoryExistsConfined(k_CanonicalRoot, lib, "library root", k_TargetName);
        if (!k_LibOk)
        {
            return std::unexpected(k_LibOk.error());
        }
    }

    const auto k_CheckSelectedFile = [&](std::string_view relPath) -> bool
    {
        if (verifyAllFiles)
        {
            return true;
        }
        if (relPath == manifest->m_Builtins.m_Path)
        {
            return true;
        }
        if (requiredVariant)
        {
            if (const auto* rv = FindManifestRuntimeVariant(*manifest, *requiredVariant);
                rv != nullptr && relPath == rv->m_Path)
            {
                return true;
            }
        }
        return false;
    };
    for (const auto& entry : inventory->m_Entries)
    {
        if (entry.m_Kind == "file")
        {
            if (!k_CheckSelectedFile(entry.m_Path))
            {
                continue;
            }
            const auto k_Bytes =
                ReadSdkFile(k_CanonicalRoot, entry.m_Path, k_MaxSdkFileBytes, "SDK inventory file", k_TargetName);
            if (!k_Bytes)
            {
                return std::unexpected(k_Bytes.error());
            }
            if (k_Bytes->size() != entry.m_SizeBytes)
            {
                return MakeResolverError(TargetErrorReason::SdkChanged,
                                         "SDK file size mismatch for '" + entry.m_Path + "'", k_TargetName,
                                         entry.m_Path);
            }
            const std::string k_ActualSha = Sha256Hex(*k_Bytes);
            if (k_ActualSha != entry.m_Sha256)
            {
                return MakeResolverError(TargetErrorReason::SdkChanged,
                                         "SDK file digest mismatch for '" + entry.m_Path + "'", k_TargetName,
                                         entry.m_Path);
            }
        }
        else if (entry.m_Kind == "symlink")
        {
            const auto k_ResolvedRel = ValidateSymlinkTargetInsideRoot(entry.m_Path, entry.m_LinkTarget);
            if (!k_ResolvedRel)
            {
                return std::unexpected(k_ResolvedRel.error());
            }
            const Fs::path k_LinkPath = k_CanonicalRoot / Fs::path(entry.m_Path);
            const Fs::path k_RelParent = Fs::path(entry.m_Path).parent_path();
            if (!k_RelParent.empty())
            {
                const auto k_ParentNoLinks = TryRequireNoLinks(k_CanonicalRoot, k_RelParent, "SDK symlink parent");
                if (!k_ParentNoLinks)
                {
                    return MakeResolverError(TargetErrorReason::SysrootIncomplete,
                                             "SDK symlink parent rejected link traversal: " + k_ParentNoLinks.error(),
                                             k_TargetName, entry.m_Path);
                }
            }
            const auto k_LinkStatus = Fs::symlink_status(k_LinkPath, ec);
            if (ec || k_LinkStatus.type() == Fs::file_type::not_found)
            {
                return MakeResolverError(TargetErrorReason::SysrootIncomplete,
                                         "SDK symlink entry missing on disk: '" + entry.m_Path + "'", k_TargetName,
                                         entry.m_Path);
            }
            if (k_LinkStatus.type() != Fs::file_type::symlink)
            {
                return MakeResolverError(TargetErrorReason::SysrootIncomplete,
                                         "SDK symlink entry is not a symlink on disk: '" + entry.m_Path + "'",
                                         k_TargetName, entry.m_Path);
            }
            const Fs::path k_RawTarget = Fs::read_symlink(k_LinkPath, ec);
            if (ec || k_RawTarget.is_absolute())
            {
                return MakeResolverError(TargetErrorReason::SysrootIncomplete,
                                         "SDK symlink target escapes root or is unreadable: '" + entry.m_Path + "'",
                                         k_TargetName, entry.m_Path);
            }
            if (k_RawTarget.generic_string() != entry.m_LinkTarget)
            {
                return MakeResolverError(TargetErrorReason::SdkChanged,
                                         "SDK symlink target mismatch for '" + entry.m_Path + "'", k_TargetName,
                                         k_RawTarget.generic_string());
            }
            const Fs::path k_CanonicalTarget = Fs::canonical(k_LinkPath, ec);
            if (ec || !IsPathUnderRoot(k_CanonicalRoot, k_CanonicalTarget))
            {
                return MakeResolverError(TargetErrorReason::SysrootIncomplete,
                                         "SDK symlink resolves outside SDK root: '" + entry.m_Path + "'", k_TargetName,
                                         entry.m_Path);
            }
        }
    }

    VerifiedTargetSdk verified;
    verified.m_Root = k_CanonicalRoot;
    verified.m_ManifestSha256 = k_ManifestSha;
    verified.m_InventorySha256 = k_InventorySha;
    verified.m_ProvenanceStamp = ComputeSdkProvenanceStamp(*manifest, k_ManifestSha, k_InventorySha);
    verified.m_Manifest = std::move(*manifest);
    verified.m_Inventory = std::move(*inventory);
    return verified;
}

auto ResolveToolchain(const TargetRequest& request, const HostContext& host, std::string_view expectedRuntimeAbi)
    -> std::expected<ResolvedToolchain, TargetError>
{
    const auto* target = FindTarget(request.m_TargetProfile);
    if (target == nullptr)
    {
        return MakeResolverError(TargetErrorReason::TargetUnknown,
                                 "unknown target profile '" + request.m_TargetProfile + "'", request.m_TargetProfile);
    }

    const auto k_Requirements = DeriveToolchainRequirements(request);
    if (!k_Requirements)
    {
        return std::unexpected(k_Requirements.error());
    }

    const auto k_CpuCheck = ValidateTargetCpuRequest(*target, host, request.m_Cpu, request.m_TargetFeatureChanges);
    if (!k_CpuCheck)
    {
        return std::unexpected(k_CpuCheck.error());
    }

    std::string bundledSdkPath;
    if (request.m_SdkPath.empty() && NativeTools::ToolchainModeName() != "system")
    {
        const Fs::path k_BundledTargets = NativeTools::BundledTargetsRoot();
        if (!k_BundledTargets.empty() && target->m_Name != nullptr)
        {
            const Fs::path k_Candidate = k_BundledTargets / target->m_Name;
            std::error_code sdkEc;
            if (Fs::is_regular_file(k_Candidate / "target-sdk.json", sdkEc) && !sdkEc)
            {
                bundledSdkPath = k_Candidate.string();
            }
        }
    }
    const auto k_SdkSel = SelectSdk(*target, host, *k_Requirements, request.m_SdkPath, bundledSdkPath);
    if (!k_SdkSel)
    {
        return std::unexpected(k_SdkSel.error());
    }

    const bool k_HasExplicitRunner =
        !request.m_RunnerPath.empty() ||
        (!host.m_ExplicitRunner.empty() && host.m_ExplicitRunnerTarget == request.m_TargetProfile);
    const bool k_HasExternalSdk = k_SdkSel->m_Mode == SdkSelectionMode::ExternalDirectory;

    ResolvedToolchain resolved;
    resolved.m_Requirements = *k_Requirements;
    resolved.m_Sdk = *k_SdkSel;
    resolved.m_Semantics = DeriveTargetSemantics(*target, host, k_HasExternalSdk, k_HasExplicitRunner);
    resolved.m_IsCrossCompile = !resolved.m_Semantics.m_IsHost;
    resolved.m_LinkerKind = "none";

    // Pure Check: no SDK, no LLVM, no linker, no runtime, no runner.
    if (request.m_Operation == BuildOperation::Check)
    {
        return resolved;
    }

    // Codegen check for EmitObj and beyond.
    if (k_Requirements->m_NeedsLlvmCodegen && !host.m_HasLlvmCodegen)
    {
        return MakeResolverError(TargetErrorReason::ToolMissing, "LLVM codegen backend is unavailable",
                                 request.m_TargetProfile, "llvm");
    }

    // EmitObj: no SDK, no runtime, no linker, no runner.
    if (request.m_Operation == BuildOperation::EmitObj)
    {
        return resolved;
    }

    if (k_SdkSel->m_Mode == SdkSelectionMode::HostEmbedded)
    {
        if (k_Requirements->m_NeedsRuntimeObject && !host.m_HasHostRuntime)
        {
            return MakeResolverError(TargetErrorReason::RuntimeVariantMissing,
                                     "embedded host runtime is unavailable for '" + request.m_TargetProfile + "'",
                                     request.m_TargetProfile,
                                     std::string(RuntimeVariantName(k_Requirements->m_RuntimeVariant)));
        }
        if (k_Requirements->m_RequiresAddressSanitizer && !host.m_HasHostAsan)
        {
            return MakeResolverError(TargetErrorReason::RuntimeVariantMissing,
                                     "ASan runtime variant is unavailable for host target '" + request.m_TargetProfile +
                                         "'",
                                     request.m_TargetProfile, "ASAN");
        }
        if (k_Requirements->m_RequiresThreadSanitizer && !host.m_HasHostTsan)
        {
            return MakeResolverError(TargetErrorReason::RuntimeVariantMissing,
                                     "TSan runtime variant is unavailable for host target '" + request.m_TargetProfile +
                                         "'",
                                     request.m_TargetProfile, "TSAN");
        }
        if (k_Requirements->m_NeedsLinker && !host.m_HasHostLinker)
        {
            return MakeResolverError(TargetErrorReason::ToolMissing,
                                     "host linker is unavailable for '" + request.m_TargetProfile + "'",
                                     request.m_TargetProfile, "linker");
        }
        if (k_Requirements->m_NeedsArchiver && !host.m_HasHostArchiver)
        {
            return MakeResolverError(TargetErrorReason::ToolMissing,
                                     "host archiver is unavailable for '" + request.m_TargetProfile + "'",
                                     request.m_TargetProfile, "archiver");
        }
        if (k_Requirements->m_NeedsSharedLink && !host.m_HasHostSharedLink)
        {
            return MakeResolverError(TargetErrorReason::UnsupportedMode,
                                     "shared library linking is not configured for host target '" +
                                         request.m_TargetProfile + "'",
                                     request.m_TargetProfile, "shared");
        }
        resolved.m_Runtime.m_Variant = k_Requirements->m_RuntimeVariant;
        resolved.m_Runtime.m_FromExternalSdk = false;
        resolved.m_Runtime.m_IsPic = resolved.m_Semantics.m_NeedsPic;
        resolved.m_LinkerKind = k_Requirements->m_NeedsLinker ? "host" : "none";
        resolved.m_LinkerPath = host.m_HostLinkerPath;
        resolved.m_ArchiverPath = host.m_HostArchiverPath;
        resolved.m_Interpreter = resolved.m_Semantics.m_DefaultElfInterpreter;
        resolved.m_SdkStamp = ComputeHostStamp(host);
    }
    else if (k_SdkSel->m_Mode == SdkSelectionMode::ExternalDirectory)
    {
        auto verified =
            LoadAndVerifyTargetSdk(k_SdkSel->m_RootPath, *target, k_Requirements->m_RuntimeVariant, expectedRuntimeAbi);
        if (!verified)
        {
            return std::unexpected(verified.error());
        }
        const auto* variant = FindManifestRuntimeVariant(verified->m_Manifest, k_Requirements->m_RuntimeVariant);
        if (variant == nullptr)
        {
            return MakeResolverError(TargetErrorReason::RuntimeVariantMissing,
                                     "target SDK does not provide runtime variant '" +
                                         std::string(RuntimeVariantName(k_Requirements->m_RuntimeVariant)) + "'",
                                     request.m_TargetProfile,
                                     std::string(RuntimeVariantName(k_Requirements->m_RuntimeVariant)));
        }
        if (k_Requirements->m_NeedsPicRuntime && !variant->m_IsPic)
        {
            return MakeResolverError(TargetErrorReason::RuntimeVariantMissing,
                                     "target SDK runtime variant '" + variant->m_Name +
                                         "' is not PIC as required by artifact kind",
                                     request.m_TargetProfile, variant->m_Name);
        }
        if (k_Requirements->m_NeedsPicRuntime && !verified->m_Manifest.m_Builtins.m_IsPic)
        {
            return MakeResolverError(TargetErrorReason::RuntimeVariantMissing,
                                     "target SDK builtins archive is not PIC as required by artifact kind",
                                     request.m_TargetProfile, "builtins");
        }
        if (k_Requirements->m_NeedsLinker && !host.m_HasHostLinker)
        {
            return MakeResolverError(TargetErrorReason::ToolMissing,
                                     "cross-capable linker is unavailable for '" + request.m_TargetProfile + "'",
                                     request.m_TargetProfile, "linker");
        }
        if (k_Requirements->m_NeedsArchiver && !host.m_HasHostArchiver)
        {
            return MakeResolverError(TargetErrorReason::ToolMissing,
                                     "archiver is unavailable for '" + request.m_TargetProfile + "'",
                                     request.m_TargetProfile, "archiver");
        }

        resolved.m_Sdk.m_RootPath = verified->m_Root.generic_string();
        resolved.m_Sdk.m_ManifestPath = (verified->m_Root / "target-sdk.json").generic_string();
        resolved.m_Sdk.m_InventoryPath = (verified->m_Root / verified->m_Manifest.m_InventoryPath).generic_string();
        resolved.m_Runtime.m_Variant = variant->m_Kind;
        resolved.m_Runtime.m_FromExternalSdk = true;
        resolved.m_Runtime.m_IsPic = variant->m_IsPic;
        resolved.m_Runtime.m_ObjectPath = (verified->m_Root / variant->m_Path).generic_string();
        resolved.m_Runtime.m_BuiltinsPath =
            (verified->m_Root / verified->m_Manifest.m_Builtins.m_Path).generic_string();
        resolved.m_Runtime.m_ObjectSha256 = variant->m_Sha256;
        resolved.m_Runtime.m_BuiltinsSha256 = verified->m_Manifest.m_Builtins.m_Sha256;
        resolved.m_Runtime.m_RuntimeAbi = verified->m_Manifest.m_RuntimeAbi;
        resolved.m_SysrootPath = (verified->m_Root / verified->m_Manifest.m_Sysroot).generic_string();
        resolved.m_Interpreter = verified->m_Manifest.m_Interpreter;
        for (const auto& inc : verified->m_Manifest.m_IncludeRoots)
        {
            resolved.m_IncludeRoots.push_back((verified->m_Root / inc).generic_string());
        }
        for (const auto& lib : verified->m_Manifest.m_LibraryRoots)
        {
            resolved.m_LibraryRoots.push_back((verified->m_Root / lib).generic_string());
        }
        resolved.m_LinkerKind = k_Requirements->m_NeedsLinker ? "external" : "none";
        resolved.m_LinkerPath = host.m_HostLinkerPath;
        resolved.m_ArchiverPath = host.m_HostArchiverPath;
        resolved.m_SdkStamp = verified->m_ProvenanceStamp;
        resolved.m_Semantics.m_LinkSupport = LinkSupport::ExternalSdk;
    }

    if (k_Requirements->m_NeedsRunner)
    {
        const auto k_ExecPlan = PlanExecutionPure(resolved.m_Semantics, host, request.m_OutputPath,
                                                  request.m_RunnerPath, resolved.m_SysrootPath, resolved.m_Interpreter);
        if (!k_ExecPlan)
        {
            return std::unexpected(k_ExecPlan.error());
        }
        resolved.m_Semantics.m_ExecutionSupport = k_ExecPlan->m_Mode;
    }

    return resolved;
}

auto PlanArtifact(const ResolvedToolchain& toolchain, const HostContext& host, const TargetRequest& request)
    -> std::expected<ArtifactPlan, TargetError>
{
    return PlanArtifactPure(toolchain.m_Semantics, toolchain.m_Requirements, request, host.m_CaseInsensitiveFs);
}

auto PlanExecution(const ResolvedToolchain& toolchain, const HostContext& host, std::string_view executablePath,
                   std::string_view explicitRunner) -> std::expected<ExecutionPlan, TargetError>
{
    return PlanExecutionPure(toolchain.m_Semantics, host, executablePath, explicitRunner, toolchain.m_SysrootPath,
                             toolchain.m_Interpreter);
}

} // namespace Agni
