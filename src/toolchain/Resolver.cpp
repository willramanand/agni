#include "toolchain/Resolver.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/LengthPrefix.hpp"
#include "platform/Files.hpp"
#include "target/ObjectFormat.hpp"
#include "target/TargetSdkManifest.hpp"

namespace Agni::Toolchain
{
namespace
{

constexpr size_t k_MaxSdkManifestBytes = size_t{4} * 1024 * 1024;
constexpr size_t k_MaxSdkInventoryBytes = size_t{32} * 1024 * 1024;

// Experimental portable Windows GNU/UCRT target profile (§3.1).
const TargetDescription k_WindowsX64GnuTarget = {
    "windows-x64-gnu",
    "windows",
    "x86_64",
    "win64",
    "gnu",
    "x86_64-w64-windows-gnu",
    64U,
    "e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128",
};

[[nodiscard]]
auto MakeResolveError(ToolchainErrorReason reason, std::string message, std::string_view source = {},
                      std::string_view role = {}, std::string_view detail = {}) -> std::unexpected<ToolchainError>
{
    return std::unexpected(
        ToolchainError{reason, std::move(message), std::string(source), std::string(role), std::string(detail)});
}

void AppendTag(std::string& out, std::string_view tag, std::string_view value)
{
    AppendLengthPrefixed(out, tag);
    AppendLengthPrefixed(out, value);
}

void AppendOptionalTag(std::string& out, std::string_view tag, const std::optional<std::string>& value)
{
    AppendLengthPrefixed(out, tag);
    if (!value.has_value())
    {
        out.push_back('0'); // Absent marker distinct from empty string.
        return;
    }
    out.push_back('1');
    AppendLengthPrefixed(out, *value);
}

void AppendStringOrAbsent(std::string& out, std::string_view tag, std::string_view value, bool present)
{
    AppendLengthPrefixed(out, tag);
    if (!present)
    {
        out.push_back('0');
        return;
    }
    out.push_back('1');
    AppendLengthPrefixed(out, value);
}

void AppendU64Tag(std::string& out, std::string_view tag, uint64_t value)
{
    AppendTag(out, tag, std::to_string(value));
}

void AppendI64Tag(std::string& out, std::string_view tag, int64_t value)
{
    AppendTag(out, tag, std::to_string(value));
}

void AppendToolIdentity(std::string& out, std::string_view prefix, const ResolvedTool& tool)
{
    AppendStringOrAbsent(out, std::string(prefix) + ".path", Utf8PathToString(tool.m_Path), !tool.Empty());
    AppendTag(out, std::string(prefix) + ".prov", ToolProvenanceName(tool.m_Provenance));
    AppendU64Tag(out, std::string(prefix) + ".size", tool.m_SizeBytes);
    AppendI64Tag(out, std::string(prefix) + ".mtime", tool.m_MtimeNs);
}

[[nodiscard]]
auto LinkerRoleForFlavor(LinkFlavor flavor) noexcept -> std::optional<ToolRole>
{
    switch (flavor)
    {
    case LinkFlavor::None:
        return std::nullopt;
    case LinkFlavor::ElfGnu:
        return ToolRole::LldElf;
    case LinkFlavor::CoffMsvc:
        return ToolRole::LldCoff;
    case LinkFlavor::CoffGnu:
        return ToolRole::LldMinGW;
    }
    return std::nullopt;
}

[[nodiscard]]
auto IsPureNonNativeOp(OperationKind op) noexcept -> bool
{
    return op == OperationKind::Version || op == OperationKind::Help || op == OperationKind::Fmt ||
           op == OperationKind::New;
}

[[nodiscard]]
auto IsBuildOrExecOp(OperationKind op) noexcept -> bool
{
    return op == OperationKind::Build || op == OperationKind::Run || op == OperationKind::TestBuild ||
           op == OperationKind::TestRun || op == OperationKind::Bench || op == OperationKind::Fuzz;
}

[[nodiscard]]
auto IsExecOp(OperationKind op) noexcept -> bool
{
    return op == OperationKind::Run || op == OperationKind::TestRun || op == OperationKind::Bench ||
           op == OperationKind::Fuzz;
}

[[nodiscard]]
auto FindManifestTargetBinding(const HostLayout& layout, std::string_view profile) -> const HostTargetRef*
{
    if (!layout.m_Manifest)
    {
        return nullptr;
    }
    for (const auto& k_Ref : layout.m_Manifest->m_Targets)
    {
        if (k_Ref.m_Profile == profile)
        {
            return &k_Ref;
        }
    }
    return nullptr;
}

[[nodiscard]]
auto SafeStr(const char* ptr) noexcept -> std::string_view
{
    return ptr ? std::string_view{ptr} : std::string_view{};
}

[[nodiscard]]
auto IsSameLib(std::string_view activePath, uint64_t activeSize, int64_t activeMtime, std::string_view activeProv,
               const ResolvedTool& reqTool) noexcept -> bool
{
    if (activePath.empty())
    {
        return true; // Nothing mapped for this library yet.
    }
    if (reqTool.Empty())
    {
        return true;
    }
    const std::string k_ReqPath = Utf8PathToString(reqTool.m_Path);
    return activePath == k_ReqPath && activeSize == reqTool.m_SizeBytes && activeMtime == reqTool.m_MtimeNs &&
           activeProv == ToolProvenanceName(reqTool.m_Provenance);
}

[[nodiscard]]
auto LoadSdkFromDirectory(const std::filesystem::path& rawRoot, SdkOrigin origin, std::string_view sourceLabel,
                          const TargetDescription& target, const HostLayout& layout, const ResolutionInputs& inputs,
                          std::optional<RuntimeVariantKind> requiredVariant)
    -> std::expected<ResolvedSdkInfo, ToolchainError>
{
    std::error_code ec;
    if (!rawRoot.is_absolute())
    {
        return MakeResolveError(ToolchainErrorReason::SdkInvalid,
                                "SDK path from " + std::string(sourceLabel) + " must be absolute: '" +
                                    Utf8PathToString(rawRoot) + "'",
                                sourceLabel, "sdk", Utf8PathToString(rawRoot));
    }
    const std::filesystem::path k_CanonRoot = std::filesystem::canonical(rawRoot, ec);
    if (ec || !std::filesystem::is_directory(k_CanonRoot, ec))
    {
        return MakeResolveError(ToolchainErrorReason::SdkMissing,
                                "target SDK directory from " + std::string(sourceLabel) + " missing: '" +
                                    Utf8PathToString(rawRoot) + "'",
                                sourceLabel, "sdk", Utf8PathToString(rawRoot));
    }

    const std::filesystem::path k_ManifestPath = k_CanonRoot / "target-sdk.json";
    const auto k_Read = ReadBoundedConfined(k_ManifestPath, k_MaxSdkManifestBytes, k_CanonRoot);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return MakeResolveError(ToolchainErrorReason::SdkInvalid,
                                "target SDK from " + std::string(sourceLabel) + " missing readable target-sdk.json: '" +
                                    Utf8PathToString(k_ManifestPath) + "'",
                                sourceLabel, "sdk", Utf8PathToString(k_ManifestPath));
    }
    const std::string k_ManifestSha = ComputeSha256Hex(k_Read.m_Text);

    // For bundled SDKs, verify manifest digest against host toolchain.json target binding.
    if (origin == SdkOrigin::Bundled && layout.m_Manifest)
    {
        if (const auto* k_Binding = FindManifestTargetBinding(layout, SafeStr(target.m_Name)))
        {
            if (k_ManifestSha != k_Binding->m_Sha256)
            {
                return MakeResolveError(ToolchainErrorReason::SdkMismatch,
                                        "bundled target SDK manifest sha256 mismatch for '" +
                                            std::string(SafeStr(target.m_Name)) + "'",
                                        sourceLabel, "sdk", k_ManifestSha);
            }
        }
    }

    auto parsedManifest = ParseTargetSdkManifest(k_Read.m_Text);
    if (!parsedManifest)
    {
        return MakeResolveError(ToolchainErrorReason::SdkInvalid,
                                "invalid target-sdk.json from " + std::string(sourceLabel) + ": " +
                                    parsedManifest.error().m_Message,
                                sourceLabel, "sdk", parsedManifest.error().m_Detail);
    }

    std::optional<TargetSdkInventory> parsedInventory;
    if (inputs.m_VerifySdkOnDisk)
    {
        const std::filesystem::path k_InvPath = k_CanonRoot / StringToUtf8Path(parsedManifest->m_InventoryPath);
        const auto k_InvRead = ReadBoundedConfined(k_InvPath, k_MaxSdkInventoryBytes, k_CanonRoot);
        if (k_InvRead.m_Status != BoundedRead::Status::Ok)
        {
            return MakeResolveError(ToolchainErrorReason::SdkInvalid,
                                    "target SDK inventory missing or unreadable from " + std::string(sourceLabel),
                                    sourceLabel, "sdk", parsedManifest->m_InventoryPath);
        }
        const std::string k_InvSha = ComputeSha256Hex(k_InvRead.m_Text);
        if (k_InvSha != parsedManifest->m_InventorySha256)
        {
            return MakeResolveError(ToolchainErrorReason::SdkMismatch,
                                    "target SDK inventory sha256 mismatch from " + std::string(sourceLabel),
                                    sourceLabel, "sdk", k_InvSha);
        }
        auto inv = ParseTargetSdkInventory(k_InvRead.m_Text);
        if (!inv)
        {
            return MakeResolveError(ToolchainErrorReason::SdkInvalid,
                                    "invalid target SDK inventory from " + std::string(sourceLabel) + ": " +
                                        inv.error().m_Message,
                                    sourceLabel, "sdk", inv.error().m_Detail);
        }
        parsedInventory = std::move(*inv);
    }

    if (origin == SdkOrigin::ActivatedUserStore && !inputs.m_ActivatedUserSdkId.empty() &&
        parsedManifest->m_Id != inputs.m_ActivatedUserSdkId)
    {
        return MakeResolveError(ToolchainErrorReason::SdkMismatch,
                                "activated user SDK id '" + parsedManifest->m_Id +
                                    "' does not match expected '" + inputs.m_ActivatedUserSdkId + "'",
                                sourceLabel, "sdk", parsedManifest->m_Id);
    }

    if (layout.m_Manifest)
    {
        const auto& k_HostSchemas = layout.m_Manifest->m_SdkSchemas;
        if (std::find(k_HostSchemas.begin(), k_HostSchemas.end(), parsedManifest->m_Schema) == k_HostSchemas.end())
        {
            return MakeResolveError(ToolchainErrorReason::SdkMismatch,
                                    "target SDK schema " + std::to_string(parsedManifest->m_Schema) +
                                        " is incompatible with host toolchain.json sdkSchemas",
                                    sourceLabel, "sdk", std::to_string(parsedManifest->m_Schema));
        }
        int64_t rtAbiInt = 0;
        const auto [k_Ptr, k_Ec] =
            std::from_chars(parsedManifest->m_RuntimeAbi.data(),
                            parsedManifest->m_RuntimeAbi.data() + parsedManifest->m_RuntimeAbi.size(), rtAbiInt);
        const auto& k_HostAbis = layout.m_Manifest->m_RuntimeAbis;
        if (k_Ec != std::errc{} || k_Ptr != parsedManifest->m_RuntimeAbi.data() + parsedManifest->m_RuntimeAbi.size() ||
            std::find(k_HostAbis.begin(), k_HostAbis.end(), rtAbiInt) == k_HostAbis.end())
        {
            return MakeResolveError(ToolchainErrorReason::SdkMismatch,
                                    "target SDK runtimeAbi '" + parsedManifest->m_RuntimeAbi +
                                        "' is incompatible with host toolchain.json runtimeAbis",
                                    sourceLabel, "sdk", parsedManifest->m_RuntimeAbi);
        }
    }

    const auto k_Valid = ValidateManifestForTarget(
        *parsedManifest, target, requiredVariant, inputs.m_ExpectedRuntimeAbi,
        parsedInventory ? &*parsedInventory : nullptr);
    if (!k_Valid)
    {
        const auto k_Reason = (k_Valid.error().m_Reason == TargetErrorReason::SdkTargetMismatch)
                                  ? ToolchainErrorReason::SdkMismatch
                                  : ToolchainErrorReason::SdkInvalid;
        return MakeResolveError(k_Reason,
                                "target SDK from " + std::string(sourceLabel) + " incompatible with '" +
                                    std::string(SafeStr(target.m_Name)) + "': " + k_Valid.error().m_Message,
                                sourceLabel, "sdk", k_Valid.error().m_Detail);
    }

    ResolvedSdkInfo info;
    info.m_Origin = origin;
    info.m_Root = k_CanonRoot;
    info.m_Profile = parsedManifest->m_Profile;
    info.m_SdkId = parsedManifest->m_Id;
    info.m_RuntimeAbi = parsedManifest->m_RuntimeAbi;
    info.m_ManifestSha256 = k_ManifestSha;
    info.m_InventorySha256 = parsedManifest->m_InventorySha256;
    info.m_SysrootPath = parsedManifest->m_Sysroot;
    info.m_Interpreter = parsedManifest->m_Interpreter;
    info.m_IncludeRoots = parsedManifest->m_IncludeRoots;
    info.m_LibraryRoots = parsedManifest->m_LibraryRoots;
    info.m_BuiltinsPath = parsedManifest->m_Builtins.m_Path;
    if (requiredVariant.has_value())
    {
        if (const auto* k_Var = FindManifestRuntimeVariant(*parsedManifest, *requiredVariant))
        {
            info.m_RuntimeObjectPath = k_Var->m_Path;
        }
    }
    return info;
}

} // namespace

auto LinkFlavorName(LinkFlavor flavor) noexcept -> std::string_view
{
    switch (flavor)
    {
    case LinkFlavor::None:
        return "none";
    case LinkFlavor::ElfGnu:
        return "elf-gnu";
    case LinkFlavor::CoffMsvc:
        return "coff-msvc";
    case LinkFlavor::CoffGnu:
        return "coff-gnu";
    }
    return "none";
}

auto DeriveLinkFlavor(const TargetDescription& target) noexcept -> LinkFlavor
{
    const std::string_view k_Os = SafeStr(target.m_Os);
    const std::string_view k_Abi = SafeStr(target.m_Abi);
    const std::string_view k_Env = SafeStr(target.m_Environment);
    const std::string_view k_Triple = SafeStr(target.m_LlvmTriple);
    const ObjectFormat k_Fmt = ObjectFormatForTriple(k_Triple);

    if (k_Os == "windows" || k_Fmt == ObjectFormat::Coff)
    {
        if (k_Abi == "gnu" || k_Env == "gnu" || k_Env == "ucrt")
        {
            return LinkFlavor::CoffGnu;
        }
        return LinkFlavor::CoffMsvc;
    }
    if (k_Fmt == ObjectFormat::Elf)
    {
        return LinkFlavor::ElfGnu;
    }
    return LinkFlavor::None;
}

auto OperationKindName(OperationKind op) noexcept -> std::string_view
{
    switch (op)
    {
    case OperationKind::Version:
        return "version";
    case OperationKind::Help:
        return "help";
    case OperationKind::Fmt:
        return "fmt";
    case OperationKind::New:
        return "new";
    case OperationKind::Check:
        return "check";
    case OperationKind::EmitObj:
        return "emit-obj";
    case OperationKind::Build:
        return "build";
    case OperationKind::Run:
        return "run";
    case OperationKind::TestBuild:
        return "test-build";
    case OperationKind::TestRun:
        return "test-run";
    case OperationKind::Bench:
        return "bench";
    case OperationKind::Fuzz:
        return "fuzz";
    case OperationKind::BindC:
        return "bind-c";
    }
    return "build";
}

auto SdkOriginName(SdkOrigin origin) noexcept -> std::string_view
{
    switch (origin)
    {
    case SdkOrigin::None:
        return "none";
    case SdkOrigin::CliFlag:
        return "cli-flag";
    case SdkOrigin::EnvVar:
        return "AGNI_TARGET_SDK";
    case SdkOrigin::ActivatedUserStore:
        return "activated-user-store";
    case SdkOrigin::Bundled:
        return "bundled";
    }
    return "none";
}

auto LibraryIdentity::FormatKey() const -> std::string
{
    std::string out;
    AppendStringOrAbsent(out, "llvm.path", m_LlvmPath, !m_LlvmPath.empty());
    AppendU64Tag(out, "llvm.size", m_LlvmSize);
    AppendI64Tag(out, "llvm.mtime", m_LlvmMtimeNs);
    AppendTag(out, "llvm.prov", m_LlvmProvenance);
    AppendStringOrAbsent(out, "libclang.path", m_LibclangPath, !m_LibclangPath.empty());
    AppendU64Tag(out, "libclang.size", m_LibclangSize);
    AppendI64Tag(out, "libclang.mtime", m_LibclangMtimeNs);
    AppendTag(out, "libclang.prov", m_LibclangProvenance);
    return out;
}

auto LookupTargetProfile(std::string_view profile) noexcept -> const TargetDescription*
{
    if (const TargetDescription* k_Canonical = FindTarget(profile))
    {
        return k_Canonical;
    }
    if (profile == "windows-x64-gnu")
    {
        return &k_WindowsX64GnuTarget;
    }
    return nullptr;
}

auto DeriveToolRequirements(const ToolchainRequest& request, LinkFlavor linkFlavor) noexcept
    -> std::expected<ToolRequirements, ToolchainError>
{
    ToolRequirements req;
    const OperationKind k_Op = request.m_Operation;

    // Pure non-native operations: zero LLVM, zero linker, zero SDK scan.
    if (IsPureNonNativeOp(k_Op))
    {
        return req;
    }

    auto variant = ResolveRuntimeVariant(request.m_OptLevel, request.m_TraceResources, request.m_AddressSanitizer,
                                         request.m_ThreadSanitizer);
    if (!variant)
    {
        return MakeResolveError(ToolchainErrorReason::TargetUnsupported, variant.error().m_Message, "runtime",
                                "runtime-variant", variant.error().m_Detail);
    }
    req.m_RuntimeVariant = *variant;

    if (k_Op == OperationKind::Check)
    {
        // Plain Agni check requires NO LLVM, NO linker, NO SDK scan.
        // Only C imports / C sources activate libclang + resourceDir + target includes.
        if (request.m_HasCImports)
        {
            req.m_NeedsLibclang = true;
            req.m_NeedsResourceDir = true;
            req.m_NeedsTargetIncludes = true;
            req.m_NeedsSdk = true;
        }
        if (request.m_HasCSources)
        {
            req.m_NeedsClang = true;
            req.m_NeedsResourceDir = true;
            req.m_NeedsTargetIncludes = true;
            req.m_NeedsSdk = true;
        }
        return req;
    }

    if (k_Op == OperationKind::BindC)
    {
        req.m_NeedsLibclang = true;
        req.m_NeedsResourceDir = true;
        req.m_NeedsTargetIncludes = true;
        req.m_NeedsSdk = true;
        return req;
    }

    const bool k_ForceFastOnly =
        (request.m_Backend == "fast" && request.m_OptLevel == 0 && !request.m_Lto && !request.m_AddressSanitizer &&
         !request.m_ThreadSanitizer && !request.m_Fuzzer);

    if (k_Op == OperationKind::EmitObj)
    {
        req.m_NeedsLlvm = !k_ForceFastOnly;
        if (request.m_HasCImports)
        {
            req.m_NeedsLibclang = true;
            req.m_NeedsResourceDir = true;
            req.m_NeedsTargetIncludes = true;
            req.m_NeedsSdk = true;
        }
        if (request.m_HasCSources)
        {
            req.m_NeedsClang = true;
            req.m_NeedsResourceDir = true;
            req.m_NeedsTargetIncludes = true;
            req.m_NeedsSdk = true;
        }
        return req;
    }

    if (IsBuildOrExecOp(k_Op))
    {
        req.m_NeedsLlvm = !k_ForceFastOnly;
        req.m_NeedsVendors = request.m_HasVendorDeps || !request.m_UsedVendorNames.empty();

        if (request.m_HasCImports)
        {
            req.m_NeedsLibclang = true;
            req.m_NeedsResourceDir = true;
            req.m_NeedsTargetIncludes = true;
            req.m_NeedsSdk = true;
        }
        if (request.m_HasCSources)
        {
            req.m_NeedsClang = true;
            req.m_NeedsResourceDir = true;
            req.m_NeedsTargetIncludes = true;
            req.m_NeedsSdk = true;
        }

        switch (request.m_ArtifactKind)
        {
        case ArtifactKind::None:
        case ArtifactKind::Object:
            break;
        case ArtifactKind::StaticLibrary:
            req.m_NeedsArchiver = true;
            req.m_NeedsLinker = false;
            req.m_NeedsExecutableCrt = false;
            req.m_NeedsRuntimeObject = true;
            req.m_NeedsBuiltins = true;
            req.m_NeedsPicRuntime = true;
            req.m_NeedsSdk = true;
            break;
        case ArtifactKind::SharedLibrary:
            req.m_NeedsLinker = true;
            req.m_NeedsExecutableCrt = false;
            req.m_NeedsRuntimeObject = true;
            req.m_NeedsBuiltins = true;
            req.m_NeedsPicRuntime = true;
            req.m_NeedsSharedLink = true;
            req.m_NeedsSdk = true;
            if (linkFlavor == LinkFlavor::ElfGnu || linkFlavor == LinkFlavor::CoffGnu)
            {
                req.m_NeedsClang = true;
            }
            break;
        case ArtifactKind::Executable:
        case ArtifactKind::TestExecutable:
            req.m_NeedsLinker = true;
            req.m_NeedsExecutableCrt = true;
            req.m_NeedsRuntimeObject = true;
            req.m_NeedsBuiltins = true;
            req.m_NeedsSharedLink = request.m_SharedDeps;
            req.m_NeedsSdk = true;
            // Pure Agni MSVC builds need lld-link, NOT unconditional clang.exe.
            // GNU Linux/Windows builds require clang + matching LLD + SDK + runtime.
            if (linkFlavor == LinkFlavor::ElfGnu || linkFlavor == LinkFlavor::CoffGnu)
            {
                req.m_NeedsClang = true;
            }
            break;
        }

        if (IsExecOp(k_Op))
        {
            req.m_NeedsRunner = true;
        }

        req.m_NeedsSymbolizer = request.m_NeedsSymbolizer;
        req.m_NeedsProfdata = request.m_NeedsProfile;
        req.m_NeedsCov = request.m_NeedsCoverage;
    }

    return req;
}

auto SelectTargetSdk(const TargetDescription& target, const HostLayout& layout, const ResolutionInputs& inputs,
                     std::string_view explicitCliSdkPath, std::optional<RuntimeVariantKind> requiredVariant)
    -> std::expected<ResolvedSdkInfo, ToolchainError>
{
    const std::string_view k_Profile = SafeStr(target.m_Name);

    // 1. Explicit --target-sdk CLI flag.
    if (!explicitCliSdkPath.empty())
    {
        return LoadSdkFromDirectory(StringToUtf8Path(explicitCliSdkPath), SdkOrigin::CliFlag, "--target-sdk", target,
                                    layout, inputs, requiredVariant);
    }

    // 2. Explicit AGNI_TARGET_SDK env var.
    if (const auto k_It = inputs.m_Env.find("AGNI_TARGET_SDK"); k_It != inputs.m_Env.end())
    {
        if (k_It->second.empty())
        {
            return MakeResolveError(ToolchainErrorReason::SdkInvalid,
                                    "AGNI_TARGET_SDK is set but empty (refusing silent fallback)", "AGNI_TARGET_SDK",
                                    "sdk");
        }
        auto loaded = LoadSdkFromDirectory(StringToUtf8Path(k_It->second), SdkOrigin::EnvVar, "AGNI_TARGET_SDK", target,
                                           layout, inputs, requiredVariant);
        if (!loaded)
        {
            if (inputs.m_AllowLegacyForeignEnvSdkIgnore && layout.m_Mode != ToolchainMode::Bundled &&
                loaded.error().m_Reason == ToolchainErrorReason::SdkMismatch)
            {
                // Preserve legacy non-portable host behavior when explicitly enabled.
            }
            else
            {
                return std::unexpected(loaded.error());
            }
        }
        else
        {
            return loaded;
        }
    }

    // 3. Activated user store SDK.
    if (!inputs.m_ActivatedUserSdkPath.empty())
    {
        return LoadSdkFromDirectory(inputs.m_ActivatedUserSdkPath, SdkOrigin::ActivatedUserStore,
                                    "activated-user-store", target, layout, inputs, requiredVariant);
    }

    // 4. Bundled share/agni/targets/<profile> (or manifest binding).
    if (const auto* k_Binding = FindManifestTargetBinding(layout, k_Profile))
    {
        const std::filesystem::path k_ManifestPath = layout.m_Root / StringToUtf8Path(k_Binding->m_Manifest);
        return LoadSdkFromDirectory(k_ManifestPath.parent_path(), SdkOrigin::Bundled, "bundled", target, layout, inputs,
                                    requiredVariant);
    }

    if (layout.m_Mode == ToolchainMode::Bundled)
    {
        const std::filesystem::path k_BundledDir = layout.m_TargetsRoot / StringToUtf8Path(k_Profile);
        return LoadSdkFromDirectory(k_BundledDir, SdkOrigin::Bundled, "bundled", target, layout, inputs,
                                    requiredVariant);
    }

    return MakeResolveError(ToolchainErrorReason::SdkMissing,
                            "no target SDK configured for profile '" + std::string(k_Profile) +
                                "' (pass --target-sdk or set AGNI_TARGET_SDK)",
                            "default", "sdk", k_Profile);
}

auto ComputeToolchainIdentity(const ResolvedHostToolchain& plan, const ToolchainRequest& request) -> ToolchainIdentity
{
    ToolchainIdentity id;

    // 1. Codegen layer: LLVM image, target triple, datalayout, CPU/features, backend, opt/LTO.
    AppendTag(id.m_CodegenKey, "v", "1");
    AppendTag(id.m_CodegenKey, "target", plan.m_TargetProfile);
    AppendTag(id.m_CodegenKey, "triple", SafeStr(plan.m_Target.m_LlvmTriple));
    AppendTag(id.m_CodegenKey, "datalayout", SafeStr(plan.m_Target.m_LlvmDatalayout));
    AppendTag(id.m_CodegenKey, "backend", request.m_Backend);
    AppendI64Tag(id.m_CodegenKey, "opt", request.m_OptLevel);
    AppendI64Tag(id.m_CodegenKey, "dbg", request.m_DebugLevel);
    AppendTag(id.m_CodegenKey, "lto", request.m_Lto ? "1" : "0");
    AppendStringOrAbsent(id.m_CodegenKey, "cpu", request.m_Cpu, !request.m_Cpu.empty());
    AppendU64Tag(id.m_CodegenKey, "feat_count", request.m_TargetFeatureChanges.size());
    for (const auto& k_Feat : request.m_TargetFeatureChanges)
    {
        AppendTag(id.m_CodegenKey, "feat", k_Feat);
    }
    AppendToolIdentity(id.m_CodegenKey, "llvm", plan.m_Tools.m_Llvm);

    // 2. C-header / binding layer: libclang ID, clang resource dir, target includes, triple/ABI.
    AppendTag(id.m_CHeaderKey, "v", "1");
    AppendTag(id.m_CHeaderKey, "triple", SafeStr(plan.m_Target.m_LlvmTriple));
    AppendTag(id.m_CHeaderKey, "abi", SafeStr(plan.m_Target.m_Abi));
    AppendToolIdentity(id.m_CHeaderKey, "libclang", plan.m_Tools.m_Libclang);
    AppendToolIdentity(id.m_CHeaderKey, "clang", plan.m_Tools.m_Clang);
    AppendStringOrAbsent(id.m_CHeaderKey, "resdir", Utf8PathToString(plan.m_Tools.m_ResourceDir),
                         !plan.m_Tools.m_ResourceDir.empty());
    AppendTag(id.m_CHeaderKey, "resprov", ToolProvenanceName(plan.m_Tools.m_ResourceDirProvenance));
    AppendTag(id.m_CHeaderKey, "sdk_origin", SdkOriginName(plan.m_Sdk.m_Origin));
    AppendStringOrAbsent(id.m_CHeaderKey, "sdk_root", Utf8PathToString(plan.m_Sdk.m_Root),
                         !plan.m_Sdk.m_Root.empty());
    AppendStringOrAbsent(id.m_CHeaderKey, "sdk_id", plan.m_Sdk.m_SdkId, !plan.m_Sdk.m_SdkId.empty());
    AppendStringOrAbsent(id.m_CHeaderKey, "sdk_sha", plan.m_Sdk.m_ManifestSha256, !plan.m_Sdk.m_ManifestSha256.empty());
    AppendStringOrAbsent(id.m_CHeaderKey, "sdk_inv", plan.m_Sdk.m_InventorySha256, !plan.m_Sdk.m_InventorySha256.empty());
    AppendU64Tag(id.m_CHeaderKey, "inc_count", plan.m_Sdk.m_IncludeRoots.size());
    for (const auto& k_Inc : plan.m_Sdk.m_IncludeRoots)
    {
        AppendTag(id.m_CHeaderKey, "inc", k_Inc);
    }

    // 3. Link layer: linker flavor & ID, archiver ID, SDK manifest/id, runtime ABI/variant, vendors, mode.
    AppendTag(id.m_LinkKey, "v", "1");
    AppendTag(id.m_LinkKey, "mode", ToolchainModeName(plan.m_Mode));
    AppendTag(id.m_LinkKey, "flavor", LinkFlavorName(plan.m_LinkFlavor));
    AppendTag(id.m_LinkKey, "target", plan.m_TargetProfile);
    AppendTag(id.m_LinkKey, "abi", SafeStr(plan.m_Target.m_Abi));
    AppendTag(id.m_LinkKey, "env", SafeStr(plan.m_Target.m_Environment));
    AppendTag(id.m_LinkKey, "rt_variant", RuntimeVariantName(plan.m_Required.m_RuntimeVariant));
    AppendStringOrAbsent(id.m_LinkKey, "rt_abi", plan.m_Sdk.m_RuntimeAbi, !plan.m_Sdk.m_RuntimeAbi.empty());
    AppendTag(id.m_LinkKey, "sdk_origin", SdkOriginName(plan.m_Sdk.m_Origin));
    AppendStringOrAbsent(id.m_LinkKey, "sdk_root", Utf8PathToString(plan.m_Sdk.m_Root),
                         !plan.m_Sdk.m_Root.empty());
    AppendStringOrAbsent(id.m_LinkKey, "sdk_id", plan.m_Sdk.m_SdkId, !plan.m_Sdk.m_SdkId.empty());
    AppendStringOrAbsent(id.m_LinkKey, "sdk_sha", plan.m_Sdk.m_ManifestSha256, !plan.m_Sdk.m_ManifestSha256.empty());
    AppendStringOrAbsent(id.m_LinkKey, "sdk_inv", plan.m_Sdk.m_InventorySha256, !plan.m_Sdk.m_InventorySha256.empty());
    AppendStringOrAbsent(id.m_LinkKey, "interp", plan.m_Sdk.m_Interpreter, !plan.m_Sdk.m_Interpreter.empty());
    AppendToolIdentity(id.m_LinkKey, "clang", plan.m_Tools.m_Clang);
    if (const auto k_LinkRole = LinkerRoleForFlavor(plan.m_LinkFlavor))
    {
        AppendToolIdentity(id.m_LinkKey, "linker", plan.m_Tools.Find(*k_LinkRole));
    }
    AppendToolIdentity(id.m_LinkKey, "ar", plan.m_Tools.m_Ar);
    AppendU64Tag(id.m_LinkKey, "vendor_count", request.m_UsedVendorNames.size());
    for (const auto& k_Vendor : request.m_UsedVendorNames)
    {
        AppendTag(id.m_LinkKey, "vendor", k_Vendor);
    }

    // 4. Runner layer: explicit runner path + target profile.
    AppendTag(id.m_RunnerKey, "v", "1");
    AppendTag(id.m_RunnerKey, "target", plan.m_TargetProfile);
    AppendOptionalTag(id.m_RunnerKey, "runner",
                      request.m_RunnerPath.empty() ? std::nullopt : std::optional<std::string>{request.m_RunnerPath});

    // 5. Process-bound library identity key.
    id.m_LibraryKey = plan.m_LibraryIdentity.FormatKey();

    // 6. Combined tagged length-delimited digest key.
    AppendTag(id.m_CombinedKey, "codegen", id.m_CodegenKey);
    AppendTag(id.m_CombinedKey, "cheader", id.m_CHeaderKey);
    AppendTag(id.m_CombinedKey, "link", id.m_LinkKey);
    AppendTag(id.m_CombinedKey, "runner", id.m_RunnerKey);
    AppendTag(id.m_CombinedKey, "lib", id.m_LibraryKey);

    return id;
}

auto IsWorkerCompatible(const LibraryIdentity& activeLibIdentity,
                        const ResolvedHostToolchain& requestedPlan) noexcept -> bool
{
    if (activeLibIdentity.Empty())
    {
        return true;
    }
    if (requestedPlan.m_Required.m_NeedsLlvm)
    {
        if (!IsSameLib(activeLibIdentity.m_LlvmPath, activeLibIdentity.m_LlvmSize, activeLibIdentity.m_LlvmMtimeNs,
                       activeLibIdentity.m_LlvmProvenance, requestedPlan.m_Tools.m_Llvm))
        {
            return false;
        }
    }
    if (requestedPlan.m_Required.m_NeedsLibclang)
    {
        if (!IsSameLib(activeLibIdentity.m_LibclangPath, activeLibIdentity.m_LibclangSize,
                       activeLibIdentity.m_LibclangMtimeNs, activeLibIdentity.m_LibclangProvenance,
                       requestedPlan.m_Tools.m_Libclang))
        {
            return false;
        }
    }
    return true;
}

auto ResolveToolchainPlan(const ToolchainRequest& request, const HostLayout& layout, const ResolutionInputs& inputs)
    -> std::expected<ResolvedHostToolchain, ToolchainError>
{
    ResolvedHostToolchain plan;
    plan.m_Mode = layout.m_Mode;
    plan.m_Trace.m_ModeSource = layout.m_ModeSource;

    // Resolve target profile.
    std::string targetProfile = request.m_TargetProfile;
    if (!targetProfile.empty())
    {
        plan.m_Trace.m_TargetSource =
            request.m_TargetSelectionSource.empty() ? "request" : request.m_TargetSelectionSource;
    }
    else if (layout.m_Manifest && !layout.m_Manifest->m_DefaultProfile.empty())
    {
        targetProfile = layout.m_Manifest->m_DefaultProfile;
        plan.m_Trace.m_TargetSource = "toolchain.json:defaultProfile";
    }
    else
    {
        targetProfile = std::string(SafeStr(HostTarget().m_Name));
        plan.m_Trace.m_TargetSource = "host-default";
    }

    const TargetDescription* k_TargetDesc = LookupTargetProfile(targetProfile);
    if (!k_TargetDesc)
    {
        return MakeResolveError(ToolchainErrorReason::TargetUnknown,
                                "unknown target profile: '" + targetProfile + "'", plan.m_Trace.m_TargetSource,
                                "target", targetProfile);
    }
    plan.m_Target = *k_TargetDesc;
    plan.m_TargetProfile = std::move(targetProfile);
    plan.m_LinkFlavor = DeriveLinkFlavor(plan.m_Target);
    plan.m_Trace.m_Steps.push_back("target=" + plan.m_TargetProfile + " flavor=" +
                                   std::string(LinkFlavorName(plan.m_LinkFlavor)));

    auto reqs = DeriveToolRequirements(request, plan.m_LinkFlavor);
    if (!reqs)
    {
        return std::unexpected(reqs.error());
    }
    plan.m_Required = *reqs;

    const auto k_DevPathFor = [&inputs](ToolRole role) -> std::filesystem::path
    {
        const auto k_It = inputs.m_DevToolPaths.find(role);
        return (k_It != inputs.m_DevToolPaths.end()) ? k_It->second : std::filesystem::path{};
    };

    const auto k_ResolveRole = [&](ToolRole role) -> std::expected<ResolvedTool, ToolchainError>
    {
        auto tool = ResolveHostTool(layout, role, inputs.m_Env, k_DevPathFor(role));
        if (!tool)
        {
            return std::unexpected(tool.error());
        }
        plan.m_Tools.FindMutable(role) = *tool;
        plan.m_Trace.m_Steps.push_back("tool:" + std::string(ToolRoleName(role)) + "=" +
                                       std::string(ToolProvenanceName(tool->m_Provenance)));
        return tool;
    };

    // Resolve ONLY required tools (strictly lazy).
    if (plan.m_Required.m_NeedsLlvm)
    {
        plan.m_Trace.m_CheckedLlvm = true;
        auto llvm = k_ResolveRole(ToolRole::Llvm);
        if (!llvm)
        {
            return std::unexpected(llvm.error());
        }
        plan.m_LibraryIdentity.m_LlvmPath = Utf8PathToString(llvm->m_Path);
        plan.m_LibraryIdentity.m_LlvmSize = llvm->m_SizeBytes;
        plan.m_LibraryIdentity.m_LlvmMtimeNs = llvm->m_MtimeNs;
        plan.m_LibraryIdentity.m_LlvmProvenance = std::string(ToolProvenanceName(llvm->m_Provenance));
    }

    if (plan.m_Required.m_NeedsLibclang)
    {
        auto libclang = k_ResolveRole(ToolRole::Libclang);
        if (!libclang)
        {
            return std::unexpected(libclang.error());
        }
        plan.m_LibraryIdentity.m_LibclangPath = Utf8PathToString(libclang->m_Path);
        plan.m_LibraryIdentity.m_LibclangSize = libclang->m_SizeBytes;
        plan.m_LibraryIdentity.m_LibclangMtimeNs = libclang->m_MtimeNs;
        plan.m_LibraryIdentity.m_LibclangProvenance = std::string(ToolProvenanceName(libclang->m_Provenance));
    }

    if (plan.m_Required.m_NeedsClang)
    {
        auto clang = k_ResolveRole(ToolRole::Clang);
        if (!clang)
        {
            return std::unexpected(clang.error());
        }
    }

    if (plan.m_Required.m_NeedsResourceDir)
    {
        auto resDir =
            ResolveResourceDir(layout, plan.m_Tools.m_Clang, inputs.m_DevResourceDir, plan.m_Tools.m_Libclang);
        if (!resDir)
        {
            return std::unexpected(resDir.error());
        }
        plan.m_Tools.m_ResourceDir = std::move(resDir->first);
        plan.m_Tools.m_ResourceDirProvenance = resDir->second;
        plan.m_Trace.m_Steps.push_back("resource-dir=" + std::string(ToolProvenanceName(resDir->second)));
    }

    if (plan.m_Required.m_NeedsLinker)
    {
        plan.m_Trace.m_CheckedLinker = true;
        const auto k_LinkerRole = LinkerRoleForFlavor(plan.m_LinkFlavor);
        if (!k_LinkerRole)
        {
            return MakeResolveError(ToolchainErrorReason::TargetUnsupported,
                                    "no linker flavor defined for target '" + plan.m_TargetProfile + "'", "target",
                                    "linker", plan.m_TargetProfile);
        }
        auto linker = k_ResolveRole(*k_LinkerRole);
        if (!linker)
        {
            return std::unexpected(linker.error());
        }
    }

    if (plan.m_Required.m_NeedsArchiver)
    {
        auto ar = k_ResolveRole(ToolRole::Ar);
        if (!ar)
        {
            return std::unexpected(ar.error());
        }
    }

    if (plan.m_Required.m_NeedsSymbolizer)
    {
        auto sym = k_ResolveRole(ToolRole::Symbolizer);
        if (!sym)
        {
            return std::unexpected(sym.error());
        }
    }

    if (plan.m_Required.m_NeedsProfdata)
    {
        auto prof = k_ResolveRole(ToolRole::Profdata);
        if (!prof)
        {
            return std::unexpected(prof.error());
        }
    }

    if (plan.m_Required.m_NeedsCov)
    {
        auto cov = k_ResolveRole(ToolRole::Cov);
        if (!cov)
        {
            return std::unexpected(cov.error());
        }
    }

    // Resolve target SDK only when required.
    if (plan.m_Required.m_NeedsSdk)
    {
        plan.m_Trace.m_PerformedSdkScan = true;
        const std::optional<RuntimeVariantKind> k_ReqVariant =
            plan.m_Required.m_NeedsRuntimeObject ? std::optional<RuntimeVariantKind>{plan.m_Required.m_RuntimeVariant}
                                                 : std::nullopt;
        auto sdk = SelectTargetSdk(plan.m_Target, layout, inputs, request.m_ExplicitSdkPath, k_ReqVariant);
        if (!sdk)
        {
            return std::unexpected(sdk.error());
        }
        plan.m_Trace.m_SdkSource = std::string(SdkOriginName(sdk->m_Origin));
        plan.m_Sdk = std::move(*sdk);
        plan.m_Trace.m_Steps.push_back("sdk=" + plan.m_Trace.m_SdkSource);
    }

    // Runner check for execution operations on foreign targets.
    if (plan.m_Required.m_NeedsRunner)
    {
        const bool k_IsHost = IsHostTarget(plan.m_Target);
        if (!k_IsHost && request.m_RunnerPath.empty())
        {
            return MakeResolveError(ToolchainErrorReason::RunnerMissing,
                                    "cannot run foreign target '" + plan.m_TargetProfile +
                                        "' without an explicit runner path",
                                    "request", "runner", plan.m_TargetProfile);
        }
    }

    // Build scoped subprocess environment for any child tools invoked by this plan.
    std::vector<std::filesystem::path> scopedPathPrefix;
    if (layout.m_Mode == ToolchainMode::Bundled)
    {
        if (!plan.m_Tools.m_Clang.Empty())
        {
            scopedPathPrefix.push_back(plan.m_Tools.m_Clang.m_Path.parent_path());
        }
        if (const auto k_LinkRole = LinkerRoleForFlavor(plan.m_LinkFlavor))
        {
            const auto& k_Linker = plan.m_Tools.Find(*k_LinkRole);
            if (!k_Linker.Empty())
            {
                const auto k_Dir = k_Linker.m_Path.parent_path();
                if (scopedPathPrefix.empty() || scopedPathPrefix.back() != k_Dir)
                {
                    scopedPathPrefix.push_back(k_Dir);
                }
            }
        }
        if (!plan.m_Tools.m_Ar.Empty())
        {
            const auto k_Dir = plan.m_Tools.m_Ar.m_Path.parent_path();
            if (scopedPathPrefix.empty() || scopedPathPrefix.back() != k_Dir)
            {
                scopedPathPrefix.push_back(k_Dir);
            }
        }
    }
    plan.m_SubprocessEnv = BuildScopedSubprocessEnv(inputs.m_Env, layout.m_Mode, {}, scopedPathPrefix, {});

    plan.m_Identity = ComputeToolchainIdentity(plan, request);
    return plan;
}

} // namespace Agni::Toolchain
