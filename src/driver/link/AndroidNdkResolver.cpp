#include "driver/link/AndroidNdkResolver.hpp"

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
#include "platform/Environment.hpp"
#include "platform/Files.hpp"

namespace Agni
{
namespace
{

namespace Fs = std::filesystem;

constexpr size_t k_MaxNdkMetadataBytes = size_t{2} * 1024 * 1024;

#ifdef _WIN32
constexpr std::string_view k_ExeExt = ".exe";
#else
constexpr std::string_view k_ExeExt = "";
#endif

[[nodiscard]]
auto MakeNdkError(TargetErrorReason reason, std::string message, std::string_view target = {}, std::string detail = {})
    -> std::unexpected<TargetError>
{
    return std::unexpected(TargetError{reason, std::move(message), std::string(target), std::move(detail)});
}

[[nodiscard]]
auto PathToUtf8(const Fs::path& path) -> std::string
{
    const auto k_U8 = path.u8string();
    std::string out;
    out.reserve(k_U8.size());
    for (const char8_t k_Ch : k_U8)
    {
        out.push_back(static_cast<char>(k_Ch));
    }
    return out;
}

[[nodiscard]]
auto MakePathFromUtf8(std::string_view text) -> Fs::path
{
    std::u8string u8;
    u8.reserve(text.size());
    for (const char k_Ch : text)
    {
        u8.push_back(static_cast<char8_t>(k_Ch));
    }
    return Fs::path(u8);
}

void AppendStampedField(std::string& out, std::string_view tag, std::string_view value)
{
    out += std::to_string(tag.size());
    out.push_back(':');
    out.append(tag);
    out.push_back('=');
    out += std::to_string(value.size());
    out.push_back(':');
    out.append(value);
    out.push_back('\n');
}

[[nodiscard]]
auto FileMetaStamp(const Fs::path& path) -> std::string
{
    std::error_code ec;
    const auto k_Status = Fs::status(path, ec);
    if (ec || !Fs::is_regular_file(k_Status))
    {
        return "missing";
    }
    const auto k_Size = Fs::file_size(path, ec);
    if (ec)
    {
        return "unreadable";
    }
    const auto k_Time = Fs::last_write_time(path, ec);
    if (ec)
    {
        return std::to_string(k_Size);
    }
    return std::to_string(k_Size) + ":" + std::to_string(k_Time.time_since_epoch().count());
}

[[nodiscard]]
auto ReadMetadataFile(const Fs::path& path, std::string_view role, std::string_view targetName)
    -> std::expected<std::string, TargetError>
{
    std::error_code ec;
    if (!Fs::exists(path, ec) || ec || !Fs::is_regular_file(path, ec) || ec)
    {
        return MakeNdkError(TargetErrorReason::AndroidNdkMissing,
                            "Android NDK missing required " + std::string(role) + ": '" + PathToUtf8(path) + "'",
                            targetName, PathToUtf8(path));
    }
    auto read = ReadBounded(path, k_MaxNdkMetadataBytes);
    if (read.m_Status != BoundedRead::Status::Ok)
    {
        return MakeNdkError(TargetErrorReason::AndroidNdkMissing,
                            "cannot read Android NDK " + std::string(role) + ": '" + PathToUtf8(path) + "'", targetName,
                            PathToUtf8(path));
    }
    return std::move(read.m_Text);
}

[[nodiscard]]
auto RequireTool(const Fs::path& binDir, std::string_view baseName, std::string_view targetName)
    -> std::expected<Fs::path, TargetError>
{
    const std::string k_Name = std::string(baseName) + std::string(k_ExeExt);
    Fs::path candidate = binDir / MakePathFromUtf8(k_Name);
    std::error_code ec;
    if (!Fs::is_regular_file(candidate, ec) || ec)
    {
        return MakeNdkError(TargetErrorReason::AndroidNdkMissing,
                            "Android NDK tool missing: '" + k_Name + "' in '" + PathToUtf8(binDir) + "'", targetName,
                            PathToUtf8(candidate));
    }
    return candidate;
}

[[nodiscard]]
auto OptionalTool(const Fs::path& binDir, std::string_view baseName) -> Fs::path
{
    const std::string k_Name = std::string(baseName) + std::string(k_ExeExt);
    Fs::path candidate = binDir / MakePathFromUtf8(k_Name);
    std::error_code ec;
    if (Fs::is_regular_file(candidate, ec) && !ec)
    {
        return candidate;
    }
    return {};
}

[[nodiscard]]
auto FindClangResourceDir(const Fs::path& toolchainRoot, std::string_view targetName)
    -> std::expected<Fs::path, TargetError>
{
    const Fs::path k_ClangLibDir = toolchainRoot / "lib" / "clang";
    std::error_code ec;
    if (!Fs::is_directory(k_ClangLibDir, ec) || ec)
    {
        return MakeNdkError(TargetErrorReason::AndroidNdkMissing,
                            "Android NDK clang resource directory missing: '" + PathToUtf8(k_ClangLibDir) + "'",
                            targetName, PathToUtf8(k_ClangLibDir));
    }
    std::vector<Fs::path> candidates;
    for (const auto& entry : Fs::directory_iterator(k_ClangLibDir, ec))
    {
        if (ec)
        {
            break;
        }
        std::error_code itemEc;
        if (entry.is_directory(itemEc) && !itemEc && Fs::is_directory(entry.path() / "include", itemEc) && !itemEc)
        {
            candidates.push_back(entry.path());
        }
    }
    if (candidates.empty())
    {
        return MakeNdkError(TargetErrorReason::AndroidNdkMissing,
                            "no valid clang resource directory with include/ under '" + PathToUtf8(k_ClangLibDir) + "'",
                            targetName, PathToUtf8(k_ClangLibDir));
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const Fs::path& lhs, const Fs::path& rhs)
              {
                  return PathToUtf8(lhs.filename()) < PathToUtf8(rhs.filename());
              });
    return candidates.back();
}

[[nodiscard]]
auto ResolveHostOsName(std::string_view requested) noexcept -> std::string_view
{
    if (!requested.empty())
    {
        return requested;
    }
    return HostTarget().m_Os;
}

[[nodiscard]]
auto ResolveHostArchName(std::string_view requested) noexcept -> std::string_view
{
    if (!requested.empty())
    {
        return requested;
    }
    return HostTarget().m_Arch;
}

[[nodiscard]]
auto ComputeNdkStamp(const Fs::path& ndkRoot, const AndroidNdkSourceProperties& props, std::string_view abisText,
                     std::string_view platformsText, std::string_view hostTag, std::string_view abi, int apiLevel,
                     const Fs::path& clangPath, const Fs::path& lldPath, const Fs::path& arPath,
                     const Fs::path& readelfPath) -> std::string
{
    std::string payload;
    AppendStampedField(payload, "schema", "agni-android-ndk-stamp-v1");
    AppendStampedField(payload, "ndk_root", PathToUtf8(ndkRoot));
    AppendStampedField(payload, "revision", props.m_PkgRevision);
    AppendStampedField(payload, "abis_sha", Sha256Hex(abisText));
    AppendStampedField(payload, "platforms_sha", Sha256Hex(platformsText));
    AppendStampedField(payload, "host_tag", hostTag);
    AppendStampedField(payload, "abi", abi);
    AppendStampedField(payload, "api_level", std::to_string(apiLevel));
    AppendStampedField(payload, "clang_meta", FileMetaStamp(clangPath));
    AppendStampedField(payload, "lld_meta", FileMetaStamp(lldPath));
    AppendStampedField(payload, "ar_meta", FileMetaStamp(arPath));
    AppendStampedField(payload, "readelf_meta", FileMetaStamp(readelfPath));
    return Sha256Hex(payload);
}

} // namespace

auto SelectAndroidNdkRoot(const Fs::path& explicitNdkPath, std::string_view pinnedRevision) -> AndroidNdkRootSelection
{
    if (!explicitNdkPath.empty())
    {
        return {explicitNdkPath, "cli"};
    }
    if (const auto k_Env = TryEnvironmentValue("AGNI_ANDROID_NDK"); k_Env && *k_Env && !(*k_Env)->empty())
    {
        return {MakePathFromUtf8(**k_Env), "env"};
    }
    if (!pinnedRevision.empty())
    {
        for (const char* sdkEnvName : {"ANDROID_SDK_ROOT", "ANDROID_HOME"})
        {
            if (const auto k_SdkEnv = TryEnvironmentValue(sdkEnvName); k_SdkEnv && *k_SdkEnv && !(*k_SdkEnv)->empty())
            {
                const Fs::path k_Candidate = MakePathFromUtf8(**k_SdkEnv) / "ndk" / MakePathFromUtf8(pinnedRevision);
                std::error_code ec;
                if (Fs::is_directory(k_Candidate, ec) && !ec)
                {
                    return {k_Candidate, "sdk_root"};
                }
            }
        }
    }
    return {{}, "none"};
}

auto ResolveAndroidProvider(const AndroidProviderRequest& request) -> std::expected<AndroidProvider, TargetError>
{
    if (request.m_Target == nullptr)
    {
        return MakeNdkError(TargetErrorReason::TargetUnknown, "Android provider request has null target");
    }
    const TargetDescription& target = *request.m_Target;
    const std::string_view k_TargetName = target.m_Name != nullptr ? target.m_Name : "";
    if (!IsAndroidTarget(target))
    {
        return MakeNdkError(TargetErrorReason::AndroidAbiMismatch,
                            "target '" + std::string(k_TargetName) + "' is not an Android target", k_TargetName);
    }

    const int k_EffectiveApi = request.m_ApiLevel > 0 ? request.m_ApiLevel : k_DefaultAndroidMinApi;
    if (request.m_ApiExplicit && k_EffectiveApi < k_AndroidRuntimeMinApi)
    {
        return MakeNdkError(TargetErrorReason::AndroidApiConflict,
                            "Android API level " + std::to_string(k_EffectiveApi) + " is below minimum supported API " +
                                std::to_string(k_AndroidRuntimeMinApi),
                            k_TargetName, std::to_string(k_EffectiveApi));
    }

    const auto k_ClangTriple = AndroidClangTriple(target, k_EffectiveApi);
    if (!k_ClangTriple)
    {
        return std::unexpected(k_ClangTriple.error());
    }

    const auto k_NdkSel = SelectAndroidNdkRoot(request.m_ExplicitNdkPath, request.m_PinnedRevision);
    if (k_NdkSel.m_Root.empty())
    {
        return MakeNdkError(TargetErrorReason::AndroidNdkMissing,
                            "Android NDK not found; pass --android-ndk <path>, set AGNI_ANDROID_NDK, or install "
                            "pinned revision " +
                                request.m_PinnedRevision + " under ANDROID_SDK_ROOT/ndk/",
                            k_TargetName, request.m_PinnedRevision);
    }

    std::error_code ec;
    if (!Fs::exists(k_NdkSel.m_Root, ec) || ec || !Fs::is_directory(k_NdkSel.m_Root, ec) || ec)
    {
        return MakeNdkError(TargetErrorReason::AndroidNdkMissing,
                            "Android NDK directory from " + k_NdkSel.m_Source + " does not exist: '" +
                                PathToUtf8(k_NdkSel.m_Root) + "'",
                            k_TargetName, PathToUtf8(k_NdkSel.m_Root));
    }
    const Fs::path k_CanonicalNdk = Fs::canonical(k_NdkSel.m_Root, ec);
    if (ec)
    {
        return MakeNdkError(TargetErrorReason::AndroidNdkMissing,
                            "cannot canonicalize Android NDK directory: '" + PathToUtf8(k_NdkSel.m_Root) + "'",
                            k_TargetName, PathToUtf8(k_NdkSel.m_Root));
    }

    const auto k_PropsText = ReadMetadataFile(k_CanonicalNdk / "source.properties", "source.properties", k_TargetName);
    if (!k_PropsText)
    {
        return std::unexpected(k_PropsText.error());
    }
    const auto k_Props = ParseNdkSourceProperties(*k_PropsText);
    if (!k_Props)
    {
        return std::unexpected(k_Props.error());
    }

    const auto k_AbisText = ReadMetadataFile(k_CanonicalNdk / "meta" / "abis.json", "meta/abis.json", k_TargetName);
    if (!k_AbisText)
    {
        return std::unexpected(k_AbisText.error());
    }
    const auto k_Abis = ParseNdkAbisJson(*k_AbisText);
    if (!k_Abis)
    {
        return std::unexpected(k_Abis.error());
    }

    const auto k_PlatformsText =
        ReadMetadataFile(k_CanonicalNdk / "meta" / "platforms.json", "meta/platforms.json", k_TargetName);
    if (!k_PlatformsText)
    {
        return std::unexpected(k_PlatformsText.error());
    }
    const auto k_Platforms = ParseNdkPlatformsJson(*k_PlatformsText);
    if (!k_Platforms)
    {
        return std::unexpected(k_Platforms.error());
    }

    const auto k_MetaValid = ValidateAndroidNdkMetadata(target, k_EffectiveApi, *k_Props, *k_Abis, *k_Platforms,
                                                        request.m_PinnedRevision, request.m_RequireExactRevision);
    if (!k_MetaValid)
    {
        return std::unexpected(k_MetaValid.error());
    }

    const std::string_view k_HostOs = ResolveHostOsName(request.m_HostOs);
    const std::string_view k_HostArch = ResolveHostArchName(request.m_HostArch);
    const std::string_view k_HostTag = AndroidHostTag(k_HostOs, k_HostArch);
    if (k_HostTag.empty())
    {
        return MakeNdkError(TargetErrorReason::AndroidOperationUnsupported,
                            "unsupported host platform for Android NDK prebuilts: " + std::string(k_HostOs) + "-" +
                                std::string(k_HostArch),
                            k_TargetName);
    }

    const Fs::path k_ToolchainRoot = k_CanonicalNdk / "toolchains" / "llvm" / "prebuilt" / MakePathFromUtf8(k_HostTag);
    if (!Fs::is_directory(k_ToolchainRoot, ec) || ec)
    {
        return MakeNdkError(TargetErrorReason::AndroidNdkMissing,
                            "Android NDK host LLVM prebuilt directory missing: '" + PathToUtf8(k_ToolchainRoot) + "'",
                            k_TargetName, PathToUtf8(k_ToolchainRoot));
    }

    const Fs::path k_BinDir = k_ToolchainRoot / "bin";
    const auto k_Clang = RequireTool(k_BinDir, "clang", k_TargetName);
    if (!k_Clang)
    {
        return std::unexpected(k_Clang.error());
    }
    const auto k_Lld = RequireTool(k_BinDir, "ld.lld", k_TargetName);
    if (!k_Lld)
    {
        return std::unexpected(k_Lld.error());
    }
    const auto k_Archiver = RequireTool(k_BinDir, "llvm-ar", k_TargetName);
    if (!k_Archiver)
    {
        return std::unexpected(k_Archiver.error());
    }
    const auto k_Readelf = RequireTool(k_BinDir, "llvm-readelf", k_TargetName);
    if (!k_Readelf)
    {
        return std::unexpected(k_Readelf.error());
    }

    const auto k_ResourceDir = FindClangResourceDir(k_ToolchainRoot, k_TargetName);
    if (!k_ResourceDir)
    {
        return std::unexpected(k_ResourceDir.error());
    }

    const Fs::path k_Sysroot = k_ToolchainRoot / "sysroot";
    const Fs::path k_UsrInclude = k_Sysroot / "usr" / "include";
    const Fs::path k_TripleInclude = k_UsrInclude / MakePathFromUtf8(target.m_LlvmTriple);
    const Fs::path k_TripleLibDir = k_Sysroot / "usr" / "lib" / MakePathFromUtf8(target.m_LlvmTriple);
    const Fs::path k_ApiLibDir = k_TripleLibDir / std::to_string(k_EffectiveApi);
    for (const auto& [k_Role, k_Dir] :
         std::vector<std::pair<std::string_view, Fs::path>>{{"sysroot", k_Sysroot},
                                                            {"sysroot include directory", k_UsrInclude},
                                                            {"sysroot triple include directory", k_TripleInclude},
                                                            {"sysroot triple library directory", k_TripleLibDir},
                                                            {"sysroot API library directory", k_ApiLibDir}})
    {
        if (!Fs::is_directory(k_Dir, ec) || ec)
        {
            return MakeNdkError(TargetErrorReason::AndroidNdkMissing,
                                "Android NDK missing required " + std::string(k_Role) + ": '" + PathToUtf8(k_Dir) + "'",
                                k_TargetName, PathToUtf8(k_Dir));
        }
    }

    AndroidProvider provider;
    provider.m_NdkRoot = k_CanonicalNdk;
    provider.m_NdkSource = k_NdkSel.m_Source;
    provider.m_NdkRevision = k_Props->m_PkgRevision;
    provider.m_HostTag = std::string(k_HostTag);
    provider.m_ToolchainRoot = k_ToolchainRoot;
    provider.m_Sysroot = k_Sysroot;
    provider.m_Clang = *k_Clang;
    provider.m_ClangPlusPlus = OptionalTool(k_BinDir, "clang++");
    provider.m_Lld = *k_Lld;
    provider.m_Archiver = *k_Archiver;
    provider.m_Readelf = *k_Readelf;
    provider.m_Strip = OptionalTool(k_BinDir, "llvm-strip");
    provider.m_Nm = OptionalTool(k_BinDir, "llvm-nm");
    provider.m_ClangResourceDir = *k_ResourceDir;
    provider.m_IncludeRoots = {k_UsrInclude, k_TripleInclude};
    provider.m_LibraryRoots = {k_ApiLibDir, k_TripleLibDir};
    provider.m_ApiLevel = k_EffectiveApi;
    provider.m_Abi = std::string(AndroidAbiName(target));
    provider.m_ClangTriple = *k_ClangTriple;
    provider.m_NdkStamp = ComputeNdkStamp(k_CanonicalNdk, *k_Props, *k_AbisText, *k_PlatformsText, k_HostTag,
                                          provider.m_Abi, k_EffectiveApi, *k_Clang, *k_Lld, *k_Archiver, *k_Readelf);

    // Optional separate Agni Android runtime pack (--target-sdk / AGNI_TARGET_SDK).
    Fs::path runtimeRoot = request.m_ExplicitRuntimeSdkPath;
    if (runtimeRoot.empty())
    {
        if (const auto k_Env = TryEnvironmentValue("AGNI_TARGET_SDK"); k_Env && *k_Env && !(*k_Env)->empty())
        {
            runtimeRoot = MakePathFromUtf8(**k_Env);
        }
    }
    if (!runtimeRoot.empty())
    {
        std::expected<VerifiedTargetSdk, TargetError> verified;
        const Fs::path k_RtPackJson = runtimeRoot / "runtime-pack.json";
        const Fs::path k_TargetSdkJson = runtimeRoot / "target-sdk.json";
        if (Fs::is_regular_file(k_RtPackJson, ec) && !ec && !Fs::is_regular_file(k_TargetSdkJson, ec))
        {
            const Fs::path k_CanonicalRt = Fs::canonical(runtimeRoot, ec);
            if (ec)
            {
                return MakeNdkError(TargetErrorReason::AndroidRuntimeMissing,
                                    "cannot canonicalize Android runtime pack: '" + PathToUtf8(runtimeRoot) + "'",
                                    k_TargetName, PathToUtf8(runtimeRoot));
            }
            const auto k_Text =
                ReadMetadataFile(k_CanonicalRt / "runtime-pack.json", "runtime-pack.json", k_TargetName);
            if (!k_Text)
            {
                return MakeNdkError(TargetErrorReason::AndroidRuntimeMissing, k_Text.error().m_Message, k_TargetName,
                                    k_Text.error().m_Detail);
            }
            auto parsed = ParseAndroidRuntimePackManifest(*k_Text);
            if (!parsed)
            {
                return std::unexpected(parsed.error());
            }
            const auto k_CheckFile = [&](const std::string& relPath, const std::string& expectedSha,
                                         std::string_view role) -> std::expected<void, TargetError>
            {
                const Fs::path k_File = k_CanonicalRt / MakePathFromUtf8(relPath);
                const auto k_Read = ReadBoundedConfined(k_File, size_t{64} * 1024 * 1024, k_CanonicalRt);
                if (k_Read.m_Status != BoundedRead::Status::Ok)
                {
                    return MakeNdkError(TargetErrorReason::AndroidRuntimeMissing,
                                        "cannot read Android runtime pack " + std::string(role) + " '" + relPath + "'",
                                        k_TargetName, relPath);
                }
                if (Sha256Hex(k_Read.m_Text) != expectedSha)
                {
                    return MakeNdkError(TargetErrorReason::SdkChanged,
                                        "Android runtime pack digest mismatch for " + std::string(role) + " '" +
                                            relPath + "'",
                                        k_TargetName, relPath);
                }
                return {};
            };
            for (const auto& var : parsed->m_RuntimeVariants)
            {
                const auto k_Ok = k_CheckFile(var.m_Path, var.m_Sha256, var.m_Name);
                if (!k_Ok)
                {
                    return std::unexpected(k_Ok.error());
                }
            }
            if (const auto k_BiOk = k_CheckFile(parsed->m_Builtins.m_Path, parsed->m_Builtins.m_Sha256, "builtins");
                !k_BiOk)
            {
                return std::unexpected(k_BiOk.error());
            }
            if (request.m_RequiredRuntimeVariant &&
                FindManifestRuntimeVariant(*parsed, *request.m_RequiredRuntimeVariant) == nullptr)
            {
                return MakeNdkError(TargetErrorReason::AndroidRuntimeMissing,
                                    "Android runtime pack does not provide variant '" +
                                        std::string(RuntimeVariantName(*request.m_RequiredRuntimeVariant)) + "'",
                                    k_TargetName, std::string(RuntimeVariantName(*request.m_RequiredRuntimeVariant)));
            }
            const std::string k_ManifestSha = Sha256Hex(*k_Text);
            VerifiedTargetSdk sdk;
            sdk.m_Root = k_CanonicalRt;
            sdk.m_ManifestSha256 = k_ManifestSha;
            sdk.m_InventorySha256 = k_ManifestSha;
            sdk.m_ProvenanceStamp = ComputeSdkProvenanceStamp(*parsed, k_ManifestSha, k_ManifestSha);
            sdk.m_Manifest = std::move(*parsed);
            verified = std::move(sdk);
        }
        else
        {
            verified = LoadAndVerifyTargetSdk(runtimeRoot, target, request.m_RequiredRuntimeVariant,
                                              request.m_ExpectedRuntimeAbi, true);
        }
        if (!verified)
        {
            if (verified.error().m_Reason == TargetErrorReason::SdkMissing ||
                verified.error().m_Reason == TargetErrorReason::RuntimeVariantMissing)
            {
                return MakeNdkError(TargetErrorReason::AndroidRuntimeMissing, verified.error().m_Message, k_TargetName,
                                    verified.error().m_Detail);
            }
            if (verified.error().m_Reason == TargetErrorReason::SdkTargetMismatch)
            {
                return MakeNdkError(TargetErrorReason::AndroidRuntimeAbi, verified.error().m_Message, k_TargetName,
                                    verified.error().m_Detail);
            }
            return std::unexpected(verified.error());
        }
        const auto k_Compat = ValidateAndroidRuntimePackCompatibility(verified->m_Manifest, target, k_EffectiveApi,
                                                                      request.m_ExpectedRuntimeAbi);
        if (!k_Compat)
        {
            return std::unexpected(k_Compat.error());
        }
        provider.m_RuntimeStamp = verified->m_ProvenanceStamp;
        provider.m_RuntimePack = std::move(*verified);
    }
    else if (request.m_RequireRuntimePack)
    {
        return MakeNdkError(TargetErrorReason::AndroidRuntimeMissing,
                            "Android runtime pack required; pass --target-sdk <path> or set AGNI_TARGET_SDK for '" +
                                std::string(k_TargetName) + "'",
                            k_TargetName);
    }

    std::string combined;
    AppendStampedField(combined, "schema", "agni-android-provider-v1");
    AppendStampedField(combined, "ndk_stamp", provider.m_NdkStamp);
    AppendStampedField(combined, "runtime_stamp", provider.m_RuntimeStamp);
    AppendStampedField(combined, "api", std::to_string(provider.m_ApiLevel));
    AppendStampedField(combined, "abi", provider.m_Abi);
    provider.m_ProviderStamp = Sha256Hex(combined);
    return provider;
}

auto ReadAndroidCacheStamp(const TargetDescription& target, int apiLevel, const Fs::path& explicitNdkPath,
                           const Fs::path& explicitRuntimeSdkPath, std::string_view pinnedRevision) -> AndroidCacheStamp
{
    AndroidCacheStamp stamp;
    if (!IsAndroidTarget(target))
    {
        return stamp;
    }
    const int k_EffectiveApi = apiLevel > 0 ? apiLevel : k_DefaultAndroidMinApi;
    stamp.m_ApiLevel = k_EffectiveApi;

    const auto k_NdkSel = SelectAndroidNdkRoot(explicitNdkPath, pinnedRevision);
    if (!k_NdkSel.m_Root.empty())
    {
        stamp.m_NdkRoot = PathToUtf8(k_NdkSel.m_Root);
        const Fs::path k_PropsPath = k_NdkSel.m_Root / "source.properties";
        const Fs::path k_AbisPath = k_NdkSel.m_Root / "meta" / "abis.json";
        const Fs::path k_PlatformsPath = k_NdkSel.m_Root / "meta" / "platforms.json";
        const auto k_PropsRead = ReadBounded(k_PropsPath, k_MaxNdkMetadataBytes);
        if (k_PropsRead.m_Status == BoundedRead::Status::Ok)
        {
            if (const auto k_Props = ParseNdkSourceProperties(k_PropsRead.m_Text))
            {
                stamp.m_NdkAvailable = true;
                stamp.m_NdkRevision = k_Props->m_PkgRevision;
            }
        }
        std::string payload;
        AppendStampedField(payload, "schema", "agni-android-cache-stamp-v1");
        AppendStampedField(payload, "ndk_root", stamp.m_NdkRoot);
        AppendStampedField(payload, "ndk_rev", stamp.m_NdkRevision);
        AppendStampedField(payload, "api", std::to_string(k_EffectiveApi));
        AppendStampedField(payload, "abi", AndroidAbiName(target));
        AppendStampedField(payload, "source_props_meta", FileMetaStamp(k_PropsPath));
        AppendStampedField(payload, "abis_meta", FileMetaStamp(k_AbisPath));
        AppendStampedField(payload, "platforms_meta", FileMetaStamp(k_PlatformsPath));
        stamp.m_NdkStamp = Sha256Hex(payload);
    }

    Fs::path runtimeRoot = explicitRuntimeSdkPath;
    if (runtimeRoot.empty())
    {
        if (const auto k_Env = TryEnvironmentValue("AGNI_TARGET_SDK"); k_Env && *k_Env && !(*k_Env)->empty())
        {
            runtimeRoot = MakePathFromUtf8(**k_Env);
        }
    }
    if (!runtimeRoot.empty())
    {
        stamp.m_RuntimeRoot = PathToUtf8(runtimeRoot);
        const Fs::path k_RtPackPath = runtimeRoot / "runtime-pack.json";
        const Fs::path k_ManifestPath = runtimeRoot / "target-sdk.json";
        std::error_code rtEc;
        const bool k_UseRtPack =
            Fs::is_regular_file(k_RtPackPath, rtEc) && !rtEc && !Fs::is_regular_file(k_ManifestPath, rtEc);
        const Fs::path k_ChosenPath = k_UseRtPack ? k_RtPackPath : k_ManifestPath;
        const auto k_ManifestRead = ReadBounded(k_ChosenPath, k_MaxNdkMetadataBytes);
        if (k_ManifestRead.m_Status == BoundedRead::Status::Ok)
        {
            stamp.m_RuntimeAvailable = true;
            const auto k_Parsed = k_UseRtPack ? ParseAndroidRuntimePackManifest(k_ManifestRead.m_Text)
                                              : ParseTargetSdkManifest(k_ManifestRead.m_Text);
            if (k_Parsed)
            {
                stamp.m_RuntimeAbi = k_Parsed->m_RuntimeAbi;
                std::string rtPayload;
                AppendStampedField(rtPayload, "manifest_sha", Sha256Hex(k_ManifestRead.m_Text));
                AppendStampedField(rtPayload, "manifest_meta", FileMetaStamp(k_ChosenPath));
                AppendStampedField(rtPayload, "min_api", std::to_string(k_Parsed->m_MinApi));
                AppendStampedField(rtPayload, "ndk_rev", k_Parsed->m_NdkRevision);
                stamp.m_RuntimeStamp = Sha256Hex(rtPayload);
            }
            else
            {
                stamp.m_RuntimeStamp = Sha256Hex(k_ManifestRead.m_Text);
            }
        }
        else
        {
            stamp.m_RuntimeStamp = "missing";
        }
    }
    return stamp;
}

} // namespace Agni
