#include "target/AndroidTarget.hpp"

#include <charconv>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "protocol/Json.hpp"

namespace Agni
{
namespace
{

constexpr uint16_t k_ElfMachineX8664 = 62U;
constexpr uint16_t k_ElfMachineAarch64 = 183U;

[[nodiscard]]
auto MakeAndroidError(TargetErrorReason reason, std::string message, std::string_view target = {},
                      std::string detail = {}) -> std::unexpected<TargetError>
{
    return std::unexpected(TargetError{reason, std::move(message), std::string(target), std::move(detail)});
}

[[nodiscard]]
auto TrimAscii(std::string_view text) noexcept -> std::string_view
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' ||
                             text.front() == '\n'))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n'))
    {
        text.remove_suffix(1);
    }
    return text;
}

[[nodiscard]]
auto NdkMajorRevision(std::string_view revision) noexcept -> std::string_view
{
    const size_t k_Dot = revision.find('.');
    return k_Dot == std::string_view::npos ? revision : revision.substr(0, k_Dot);
}

[[nodiscard]]
auto TripleMatchesTarget(std::string_view observed, std::string_view expected) noexcept -> bool
{
    auto const k_MatchesSuffix = [](std::string_view suffix) noexcept -> bool
    {
        if (suffix.empty())
        {
            return true;
        }
        for (const char k_Ch : suffix)
        {
            if (k_Ch < '0' || k_Ch > '9')
            {
                return false;
            }
        }
        return true;
    };
    if (observed.starts_with(expected) && k_MatchesSuffix(observed.substr(expected.size())))
    {
        return true;
    }
    // NDK meta/abis.json reports `llvm_triple` with an explicit `-none-` vendor component
    // (e.g. `aarch64-none-linux-android` for `aarch64-linux-android`).
    const size_t k_Dash = expected.find('-');
    if (k_Dash != std::string_view::npos)
    {
        const std::string_view k_Arch = expected.substr(0, k_Dash);
        const std::string_view k_Rest = expected.substr(k_Dash);
        if (observed.starts_with(k_Arch))
        {
            const std::string_view k_AfterArch = observed.substr(k_Arch.size());
            for (const std::string_view k_Vendor : {std::string_view("-none"), std::string_view("-unknown")})
            {
                if (k_AfterArch.starts_with(k_Vendor))
                {
                    const std::string_view k_AfterVendor = k_AfterArch.substr(k_Vendor.size());
                    if (k_AfterVendor.starts_with(k_Rest) && k_MatchesSuffix(k_AfterVendor.substr(k_Rest.size())))
                    {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

} // namespace

auto AndroidApiOriginName(AndroidApiOrigin origin) noexcept -> std::string_view
{
    switch (origin)
    {
    case AndroidApiOrigin::Default:
        return "default";
    case AndroidApiOrigin::Manifest:
        return "manifest";
    case AndroidApiOrigin::Cli:
        return "cli";
    case AndroidApiOrigin::Env:
        return "env";
    case AndroidApiOrigin::Gradle:
        return "gradle";
    case AndroidApiOrigin::RuntimePack:
        return "runtime_pack";
    }
    return "default";
}

auto IsAndroidTarget(const TargetDescription& target) noexcept -> bool
{
    return target.m_Os != nullptr && std::string_view(target.m_Os) == "android";
}

auto IsAndroidTriple(std::string_view triple) noexcept -> bool
{
    return triple.starts_with("aarch64-linux-android") || triple.starts_with("arm64-linux-android") ||
           triple.starts_with("x86_64-linux-android");
}

auto AndroidAbiName(const TargetDescription& target) noexcept -> std::string_view
{
    if (!IsAndroidTarget(target) || target.m_Arch == nullptr)
    {
        return {};
    }
    const std::string_view k_Arch(target.m_Arch);
    if (k_Arch == "aarch64")
    {
        return "arm64-v8a";
    }
    if (k_Arch == "x86_64")
    {
        return "x86_64";
    }
    return {};
}

auto AndroidProfileFromAbi(std::string_view abi) noexcept -> std::string_view
{
    if (abi == "arm64-v8a")
    {
        return "android-arm64";
    }
    if (abi == "x86_64")
    {
        return "android-x64";
    }
    return {};
}

auto AndroidElfMachine(const TargetDescription& target) noexcept -> uint16_t
{
    if (!IsAndroidTarget(target) || target.m_Arch == nullptr)
    {
        return 0U;
    }
    const std::string_view k_Arch(target.m_Arch);
    if (k_Arch == "aarch64")
    {
        return k_ElfMachineAarch64;
    }
    if (k_Arch == "x86_64")
    {
        return k_ElfMachineX8664;
    }
    return 0U;
}

auto AndroidTargetFeatures(const TargetDescription& target) noexcept -> std::string_view
{
    if (!IsAndroidTarget(target) || target.m_Arch == nullptr)
    {
        return {};
    }
    if (std::string_view(target.m_Arch) == "aarch64")
    {
        return "+reserve-x18";
    }
    return {};
}

auto AndroidHostTag(std::string_view hostOs, std::string_view hostArch) noexcept -> std::string_view
{
    if (hostOs == "windows" && hostArch == "x86_64")
    {
        return "windows-x86_64";
    }
    if (hostOs == "linux" && hostArch == "x86_64")
    {
        return "linux-x86_64";
    }
    if (hostOs == "linux" && hostArch == "aarch64")
    {
        return "linux-x86_64"; // NDK ships x86_64 Linux prebuilts; host override may supply custom path.
    }
    if (hostOs == "macos" && (hostArch == "aarch64" || hostArch == "x86_64"))
    {
        return "darwin-x86_64";
    }
    return {};
}

auto AndroidClangTriple(const TargetDescription& target, int apiLevel) -> std::expected<std::string, TargetError>
{
    const std::string_view k_TargetName = target.m_Name != nullptr ? target.m_Name : "";
    if (!IsAndroidTarget(target) || target.m_LlvmTriple == nullptr)
    {
        return MakeAndroidError(TargetErrorReason::AndroidAbiMismatch,
                                "target '" + std::string(k_TargetName) + "' is not an Android target", k_TargetName);
    }
    if (apiLevel < 1 || apiLevel > k_AndroidNdkMaxApi)
    {
        return MakeAndroidError(TargetErrorReason::AndroidApiConflict,
                                "Android API level " + std::to_string(apiLevel) + " is outside valid range 1.." +
                                    std::to_string(k_AndroidNdkMaxApi),
                                k_TargetName, std::to_string(apiLevel));
    }
    return std::string(target.m_LlvmTriple) + std::to_string(apiLevel);
}

auto ParseAndroidApiLevel(std::string_view text) -> std::expected<int, TargetError>
{
    const std::string_view k_Trimmed = TrimAscii(text);
    if (k_Trimmed.empty())
    {
        return MakeAndroidError(TargetErrorReason::AndroidApiConflict, "Android API level must not be empty");
    }
    int value = 0;
    const auto [k_EndPtr, k_Ec] = std::from_chars(k_Trimmed.data(), k_Trimmed.data() + k_Trimmed.size(), value);
    if (k_Ec != std::errc{} || k_EndPtr != k_Trimmed.data() + k_Trimmed.size() || value < 1 ||
        value > k_AndroidNdkMaxApi)
    {
        return MakeAndroidError(TargetErrorReason::AndroidApiConflict,
                                "invalid Android API level '" + std::string(k_Trimmed) + "' (expected integer 1.." +
                                    std::to_string(k_AndroidNdkMaxApi) + ")",
                                {}, std::string(k_Trimmed));
    }
    return value;
}

auto ResolveAndroidApiLevel(std::span<const AndroidApiConstraint> constraints, bool requireExplicit)
    -> std::expected<ResolvedAndroidApi, TargetError>
{
    std::vector<AndroidApiConstraint> explicitConstraints;
    explicitConstraints.reserve(constraints.size());
    for (const auto& constraint : constraints)
    {
        if (constraint.m_Origin == AndroidApiOrigin::Default && constraint.m_ApiLevel <= 0)
        {
            continue;
        }
        if (constraint.m_ApiLevel < 1 || constraint.m_ApiLevel > k_AndroidNdkMaxApi)
        {
            return MakeAndroidError(TargetErrorReason::AndroidApiConflict,
                                    "Android API level " + std::to_string(constraint.m_ApiLevel) + " from " +
                                        std::string(AndroidApiOriginName(constraint.m_Origin)) +
                                        " is outside valid range 1.." + std::to_string(k_AndroidNdkMaxApi),
                                    {}, std::to_string(constraint.m_ApiLevel));
        }
        if (constraint.m_Origin != AndroidApiOrigin::Default)
        {
            explicitConstraints.push_back(constraint);
        }
    }

    if (explicitConstraints.empty())
    {
        if (requireExplicit)
        {
            return MakeAndroidError(TargetErrorReason::AndroidApiConflict,
                                    "explicit --android-api <N> (or manifest min_sdk) is required for Android "
                                    "packaged/native builds (minimum " +
                                        std::to_string(k_AndroidRuntimeMinApi) + ")");
        }
        return ResolvedAndroidApi{k_DefaultAndroidMinApi, AndroidApiOrigin::Default, false, "default"};
    }

    const AndroidApiConstraint* first = &explicitConstraints.front();
    for (size_t i = 1; i < explicitConstraints.size(); ++i)
    {
        const auto& current = explicitConstraints[i];
        if (current.m_Origin == AndroidApiOrigin::RuntimePack)
        {
            // Runtime pack floor may be <= app API level; newer floor fails explicitly.
            if (current.m_ApiLevel > first->m_ApiLevel)
            {
                return MakeAndroidError(TargetErrorReason::AndroidApiConflict,
                                        "Android runtime pack requires API " + std::to_string(current.m_ApiLevel) +
                                            " (" + current.m_Source + "), newer than target API " +
                                            std::to_string(first->m_ApiLevel) + " (" +
                                            std::string(AndroidApiOriginName(first->m_Origin)) + ")",
                                        {}, std::to_string(current.m_ApiLevel));
            }
            continue;
        }
        if (first->m_Origin == AndroidApiOrigin::RuntimePack)
        {
            if (first->m_ApiLevel > current.m_ApiLevel)
            {
                return MakeAndroidError(TargetErrorReason::AndroidApiConflict,
                                        "Android runtime pack requires API " + std::to_string(first->m_ApiLevel) +
                                            " (" + first->m_Source + "), newer than target API " +
                                            std::to_string(current.m_ApiLevel) + " (" +
                                            std::string(AndroidApiOriginName(current.m_Origin)) + ")",
                                        {}, std::to_string(first->m_ApiLevel));
            }
            first = &current;
            continue;
        }
        if (current.m_ApiLevel != first->m_ApiLevel)
        {
            return MakeAndroidError(TargetErrorReason::AndroidApiConflict,
                                    "conflicting Android API levels: " +
                                        std::string(AndroidApiOriginName(first->m_Origin)) +
                                        (first->m_Source.empty() ? "" : " (" + first->m_Source + ")") + "=" +
                                        std::to_string(first->m_ApiLevel) + " vs " +
                                        std::string(AndroidApiOriginName(current.m_Origin)) +
                                        (current.m_Source.empty() ? "" : " (" + current.m_Source + ")") + "=" +
                                        std::to_string(current.m_ApiLevel),
                                    {}, std::to_string(current.m_ApiLevel));
        }
    }

    if (first->m_Origin == AndroidApiOrigin::RuntimePack && requireExplicit)
    {
        return MakeAndroidError(TargetErrorReason::AndroidApiConflict,
                                "explicit --android-api <N> is required for Android packaged/native builds");
    }

    if (requireExplicit && first->m_ApiLevel < k_AndroidRuntimeMinApi)
    {
        return MakeAndroidError(TargetErrorReason::AndroidApiConflict,
                                "Android API level " + std::to_string(first->m_ApiLevel) + " is below minimum "
                                "supported runtime API " +
                                    std::to_string(k_AndroidRuntimeMinApi),
                                {}, std::to_string(first->m_ApiLevel));
    }

    return ResolvedAndroidApi{first->m_ApiLevel, first->m_Origin, true, first->m_Source};
}

auto ValidateAndroidOperation(const TargetDescription& target, BuildOperation operation, ArtifactKind artifactKind,
                              bool hasLto, bool hasPgo, std::string_view sanitize, std::string_view runner,
                              std::string_view cpu) -> std::expected<void, TargetError>
{
    if (!IsAndroidTarget(target))
    {
        return {};
    }
    const std::string_view k_TargetName = target.m_Name != nullptr ? target.m_Name : "";
    if (cpu == "native")
    {
        return MakeAndroidError(TargetErrorReason::CpuNativeCross,
                                "`--cpu=native` is rejected for Android target '" + std::string(k_TargetName) + "'",
                                k_TargetName, std::string(cpu));
    }
    if (operation == BuildOperation::Run || operation == BuildOperation::TestRun)
    {
        return MakeAndroidError(TargetErrorReason::AndroidRunnerRequired,
                                "direct `run` is unsupported for Android target '" + std::string(k_TargetName) +
                                    "'; deploy via `agni android run --device <serial>`",
                                k_TargetName);
    }
    if (!runner.empty())
    {
        if (runner == "qemu-user" || runner.starts_with("qemu-"))
        {
            return MakeAndroidError(TargetErrorReason::AndroidOperationUnsupported,
                                    "qemu-user runner is unsupported for Android targets", k_TargetName,
                                    std::string(runner));
        }
        return MakeAndroidError(TargetErrorReason::AndroidRunnerRequired,
                                "Android execution requires an explicit device/emulator runner", k_TargetName,
                                std::string(runner));
    }
    if (hasLto)
    {
        return MakeAndroidError(TargetErrorReason::AndroidOperationUnsupported,
                                "cross-toolchain LTO is unsupported for Android target '" +
                                    std::string(k_TargetName) + "'",
                                k_TargetName, "lto");
    }
    if (hasPgo)
    {
        return MakeAndroidError(TargetErrorReason::AndroidOperationUnsupported,
                                "PGO is unsupported for Android target '" + std::string(k_TargetName) + "'",
                                k_TargetName, "pgo");
    }
    if (!sanitize.empty())
    {
        return MakeAndroidError(TargetErrorReason::AndroidOperationUnsupported,
                                "sanitizer '" + std::string(sanitize) + "' is unsupported for Android target '" +
                                    std::string(k_TargetName) + "'",
                                k_TargetName, std::string(sanitize));
    }
    if (operation != BuildOperation::Check && operation != BuildOperation::EmitObj &&
        artifactKind != ArtifactKind::StaticLibrary && artifactKind != ArtifactKind::SharedLibrary)
    {
        return MakeAndroidError(TargetErrorReason::AndroidOperationUnsupported,
                                "Android executable linking is unsupported; use `--lib shared` or `--lib static`",
                                k_TargetName, "executable");
    }
    return {};
}

auto ParseNdkSourceProperties(std::string_view text) -> std::expected<AndroidNdkSourceProperties, TargetError>
{
    AndroidNdkSourceProperties props;
    size_t pos = 0;
    while (pos <= text.size())
    {
        const size_t k_Nl = text.find('\n', pos);
        const std::string_view k_Line =
            TrimAscii(k_Nl == std::string_view::npos ? text.substr(pos) : text.substr(pos, k_Nl - pos));
        if (!k_Line.empty() && k_Line.front() != '#')
        {
            const size_t k_Eq = k_Line.find('=');
            if (k_Eq != std::string_view::npos)
            {
                const std::string_view k_Key = TrimAscii(k_Line.substr(0, k_Eq));
                const std::string_view k_Val = TrimAscii(k_Line.substr(k_Eq + 1));
                if (k_Key == "Pkg.Desc")
                {
                    props.m_PkgDesc = std::string(k_Val);
                }
                else if (k_Key == "Pkg.Revision")
                {
                    props.m_PkgRevision = std::string(k_Val);
                }
                else if (k_Key == "Pkg.BaseRevision")
                {
                    props.m_PkgBaseRevision = std::string(k_Val);
                }
                else if (k_Key == "Pkg.ReleaseName")
                {
                    props.m_PkgReleaseName = std::string(k_Val);
                }
            }
        }
        if (k_Nl == std::string_view::npos)
        {
            break;
        }
        pos = k_Nl + 1;
    }
    if (props.m_PkgRevision.empty())
    {
        return MakeAndroidError(TargetErrorReason::AndroidNdkRevision,
                                "NDK source.properties is missing required 'Pkg.Revision'");
    }
    return props;
}

auto ParseNdkAbisJson(std::string_view jsonText) -> std::expected<std::vector<AndroidNdkAbiInfo>, TargetError>
{
    const auto k_Parsed = Protocol::TryParseJson(jsonText);
    if (!k_Parsed.m_Value || !k_Parsed.m_Value->IsObject())
    {
        return MakeAndroidError(TargetErrorReason::AndroidNdkMissing,
                                "invalid NDK meta/abis.json: " + k_Parsed.m_Error);
    }
    std::vector<AndroidNdkAbiInfo> out;
    for (const auto& [k_AbiName, k_Entry] : k_Parsed.m_Value->Members())
    {
        if (!k_Entry.IsObject())
        {
            return MakeAndroidError(TargetErrorReason::AndroidAbiMismatch,
                                    "NDK meta/abis.json entry '" + k_AbiName + "' must be an object");
        }
        AndroidNdkAbiInfo info;
        info.m_Abi = k_AbiName;
        if (const auto* triple = k_Entry.StringAt("triple"))
        {
            info.m_Triple = *triple;
        }
        if (const auto* llvmTriple = k_Entry.StringAt("llvm_triple"))
        {
            info.m_LlvmTriple = *llvmTriple;
        }
        if (const auto* arch = k_Entry.StringAt("arch"))
        {
            info.m_Arch = *arch;
        }
        if (const auto k_Bits = k_Entry.IntegerAt("bitness"))
        {
            info.m_Bitness = static_cast<int>(*k_Bits);
        }
        if (const auto* def = k_Entry.Get("default"); def && def->IsBoolean())
        {
            info.m_Default = def->AsBoolean();
        }
        if (const auto* dep = k_Entry.Get("deprecated"); dep && dep->IsBoolean())
        {
            info.m_Deprecated = dep->AsBoolean();
        }
        out.push_back(std::move(info));
    }
    if (out.empty())
    {
        return MakeAndroidError(TargetErrorReason::AndroidAbiMismatch, "NDK meta/abis.json defines no ABIs");
    }
    return out;
}

auto ParseNdkPlatformsJson(std::string_view jsonText) -> std::expected<AndroidNdkPlatformsInfo, TargetError>
{
    const auto k_Parsed = Protocol::TryParseJson(jsonText);
    if (!k_Parsed.m_Value || !k_Parsed.m_Value->IsObject())
    {
        return MakeAndroidError(TargetErrorReason::AndroidNdkMissing,
                                "invalid NDK meta/platforms.json: " + k_Parsed.m_Error);
    }
    const auto k_Min = k_Parsed.m_Value->IntegerAt("min");
    const auto k_Max = k_Parsed.m_Value->IntegerAt("max");
    if (!k_Min || !k_Max || *k_Min < 1 || *k_Max < *k_Min)
    {
        return MakeAndroidError(TargetErrorReason::AndroidApiConflict,
                                "NDK meta/platforms.json requires valid positive integer 'min' and 'max' fields");
    }
    return AndroidNdkPlatformsInfo{static_cast<int>(*k_Min), static_cast<int>(*k_Max)};
}

auto ValidateAndroidNdkMetadata(const TargetDescription& target, int apiLevel,
                                const AndroidNdkSourceProperties& sourceProperties,
                                std::span<const AndroidNdkAbiInfo> abis, const AndroidNdkPlatformsInfo& platforms,
                                std::string_view pinnedRevision, bool requireExactRevision)
    -> std::expected<void, TargetError>
{
    const std::string_view k_TargetName = target.m_Name != nullptr ? target.m_Name : "";
    if (!IsAndroidTarget(target))
    {
        return MakeAndroidError(TargetErrorReason::AndroidAbiMismatch,
                                "target '" + std::string(k_TargetName) + "' is not an Android target", k_TargetName);
    }
    if (!pinnedRevision.empty())
    {
        const bool k_ExactMatch = sourceProperties.m_PkgRevision == pinnedRevision;
        const bool k_MajorMatch = NdkMajorRevision(sourceProperties.m_PkgRevision) == NdkMajorRevision(pinnedRevision);
        if ((requireExactRevision && !k_ExactMatch) || (!requireExactRevision && !k_MajorMatch))
        {
            return MakeAndroidError(TargetErrorReason::AndroidNdkRevision,
                                    "Android NDK revision '" + sourceProperties.m_PkgRevision +
                                        "' does not match pinned revision '" + std::string(pinnedRevision) + "'",
                                    k_TargetName, sourceProperties.m_PkgRevision);
        }
    }
    if (apiLevel < platforms.m_MinApi || apiLevel > platforms.m_MaxApi)
    {
        return MakeAndroidError(TargetErrorReason::AndroidApiConflict,
                                "Android API level " + std::to_string(apiLevel) +
                                    " is not supported by NDK revision " + sourceProperties.m_PkgRevision +
                                    " (supported range " + std::to_string(platforms.m_MinApi) + ".." +
                                    std::to_string(platforms.m_MaxApi) + ")",
                                k_TargetName, std::to_string(apiLevel));
    }
    const std::string_view k_ExpectedAbi = AndroidAbiName(target);
    const std::string_view k_ExpectedTriple = target.m_LlvmTriple != nullptr ? target.m_LlvmTriple : "";
    const AndroidNdkAbiInfo* matched = nullptr;
    for (const auto& entry : abis)
    {
        if (entry.m_Abi == k_ExpectedAbi)
        {
            matched = &entry;
            break;
        }
    }
    if (matched == nullptr)
    {
        return MakeAndroidError(TargetErrorReason::AndroidAbiMismatch,
                                "Android NDK does not declare ABI '" + std::string(k_ExpectedAbi) + "'", k_TargetName,
                                std::string(k_ExpectedAbi));
    }
    if (matched->m_Bitness != 64)
    {
        return MakeAndroidError(TargetErrorReason::AndroidAbiMismatch,
                                "Android NDK ABI '" + matched->m_Abi + "' has unexpected bitness " +
                                    std::to_string(matched->m_Bitness),
                                k_TargetName, matched->m_Abi);
    }
    if (!matched->m_LlvmTriple.empty() && !TripleMatchesTarget(matched->m_LlvmTriple, k_ExpectedTriple))
    {
        return MakeAndroidError(TargetErrorReason::AndroidAbiMismatch,
                                "Android NDK ABI '" + matched->m_Abi + "' LLVM triple '" + matched->m_LlvmTriple +
                                    "' does not match target '" + std::string(k_ExpectedTriple) + "'",
                                k_TargetName, matched->m_LlvmTriple);
    }
    return {};
}

auto ValidateAndroidRuntimePackCompatibility(const TargetSdkManifest& manifest, const TargetDescription& target,
                                             int effectiveApiLevel, std::string_view expectedRuntimeAbi)
    -> std::expected<void, TargetError>
{
    const std::string_view k_TargetName = target.m_Name != nullptr ? target.m_Name : "";
    if (!IsAndroidTarget(target))
    {
        return MakeAndroidError(TargetErrorReason::AndroidAbiMismatch,
                                "target '" + std::string(k_TargetName) + "' is not an Android target", k_TargetName);
    }
    if (manifest.m_Profile != k_TargetName || manifest.m_Triple != std::string_view(target.m_LlvmTriple) ||
        manifest.m_Abi != std::string_view(target.m_Abi) || manifest.m_Libc != "bionic")
    {
        return MakeAndroidError(TargetErrorReason::AndroidAbiMismatch,
                                "Android runtime pack (" + manifest.m_Profile + ", " + manifest.m_Triple + ", abi=" +
                                    manifest.m_Abi + ", libc=" + manifest.m_Libc + ") does not match target '" +
                                    std::string(k_TargetName) + "'",
                                k_TargetName, manifest.m_Profile);
    }
    if (!expectedRuntimeAbi.empty() && manifest.m_RuntimeAbi != expectedRuntimeAbi)
    {
        return MakeAndroidError(TargetErrorReason::AndroidRuntimeAbi,
                                "Android runtime pack ABI '" + manifest.m_RuntimeAbi + "' does not match expected '" +
                                    std::string(expectedRuntimeAbi) + "'",
                                k_TargetName, manifest.m_RuntimeAbi);
    }
    if (manifest.m_MinApi > 0 && manifest.m_MinApi > effectiveApiLevel)
    {
        return MakeAndroidError(TargetErrorReason::AndroidApiConflict,
                                "Android runtime pack minApi " + std::to_string(manifest.m_MinApi) +
                                    " is newer than effective target API " + std::to_string(effectiveApiLevel),
                                k_TargetName, std::to_string(manifest.m_MinApi));
    }
    for (const auto& variant : manifest.m_RuntimeVariants)
    {
        if (!variant.m_IsPic)
        {
            return MakeAndroidError(TargetErrorReason::AndroidRuntimeMissing,
                                    "Android runtime variant '" + variant.m_Name + "' must be PIC", k_TargetName,
                                    variant.m_Name);
        }
    }
    if (!manifest.m_Builtins.m_IsPic)
    {
        return MakeAndroidError(TargetErrorReason::AndroidRuntimeMissing,
                                "Android runtime builtins archive must be PIC", k_TargetName, "builtins");
    }
    return {};
}

auto ParseAndroidRuntimePackManifest(std::string_view jsonText) -> std::expected<TargetSdkManifest, TargetError>
{
    const auto k_Parsed = Protocol::TryParseJson(jsonText);
    if (!k_Parsed.m_Value || !k_Parsed.m_Value->IsObject())
    {
        return MakeAndroidError(TargetErrorReason::AndroidRuntimeMissing,
                                "invalid runtime-pack.json: " + k_Parsed.m_Error);
    }
    const Protocol::Json& root = *k_Parsed.m_Value;
    const auto k_Schema = root.IntegerAt("schema");
    if (!k_Schema || *k_Schema != 1)
    {
        return MakeAndroidError(TargetErrorReason::AndroidRuntimeMissing,
                                "runtime-pack.json requires schema integer value 1");
    }
    const auto* targetStr = root.StringAt("target");
    const auto* abiStr = root.StringAt("abi");
    const auto k_AbiVersion = root.IntegerAt("abi_version");
    const auto k_MinApi = root.IntegerAt("min_api");
    if (!targetStr || targetStr->empty() || !k_AbiVersion || *k_AbiVersion < 1 || !k_MinApi || *k_MinApi < 1)
    {
        return MakeAndroidError(TargetErrorReason::AndroidRuntimeMissing,
                                "runtime-pack.json missing required fields (target, abi_version, min_api)");
    }
    const auto* targetDesc = FindTarget(*targetStr);
    if (!targetDesc || !IsAndroidTarget(*targetDesc))
    {
        return MakeAndroidError(TargetErrorReason::AndroidAbiMismatch,
                                "runtime-pack.json target '" + *targetStr + "' is not a valid Android profile",
                                *targetStr);
    }
    if (abiStr && !abiStr->empty() && *abiStr != AndroidAbiName(*targetDesc))
    {
        return MakeAndroidError(TargetErrorReason::AndroidAbiMismatch,
                                "runtime-pack.json abi '" + *abiStr + "' does not match target '" + *targetStr + "'",
                                *targetStr, *abiStr);
    }
    if (const auto* llvmTriple = root.StringAt("llvm_triple");
        llvmTriple && !llvmTriple->empty() && !TripleMatchesTarget(*llvmTriple, targetDesc->m_LlvmTriple))
    {
        return MakeAndroidError(TargetErrorReason::AndroidAbiMismatch,
                                "runtime-pack.json llvm_triple '" + *llvmTriple + "' does not match target '" +
                                    std::string(targetDesc->m_LlvmTriple) + "'",
                                *targetStr, *llvmTriple);
    }

    TargetSdkManifest manifest;
    manifest.m_Schema = *k_Schema;
    manifest.m_Profile = *targetStr;
    manifest.m_Triple = targetDesc->m_LlvmTriple;
    manifest.m_Abi = targetDesc->m_Abi;
    manifest.m_Libc = "bionic";
    manifest.m_Cpu = DefaultTargetCpu(*targetDesc);
    manifest.m_RuntimeAbi = std::to_string(*k_AbiVersion);
    manifest.m_MinApi = *k_MinApi;
    if (const auto* ndkRev = root.StringAt("ndk_revision"))
    {
        manifest.m_NdkRevision = *ndkRev;
    }

    const auto* variants = root.Get("variants");
    if (!variants || !variants->IsObject() || variants->Members().empty())
    {
        return MakeAndroidError(TargetErrorReason::AndroidRuntimeMissing,
                                "runtime-pack.json requires non-empty 'variants' object", *targetStr);
    }
    for (const auto& [k_Name, k_Entry] : variants->Members())
    {
        const auto k_Kind = ParseRuntimeVariant(k_Name);
        if (!k_Kind || !k_Entry.IsObject())
        {
            return MakeAndroidError(TargetErrorReason::AndroidRuntimeMissing,
                                    "runtime-pack.json has invalid variant entry '" + k_Name + "'", *targetStr, k_Name);
        }
        const auto* path = k_Entry.StringAt("path");
        const auto* sha = k_Entry.StringAt("sha256");
        const auto* pic = k_Entry.Get("pic");
        if (!path || !sha || !IsValidSha256Hex(*sha) || !pic || !pic->IsBoolean())
        {
            return MakeAndroidError(TargetErrorReason::AndroidRuntimeMissing,
                                    "runtime-pack.json variant '" + k_Name + "' missing path/sha256/pic", *targetStr,
                                    k_Name);
        }
        const auto k_SafePath = ValidateSdkRelativePath(*path);
        if (!k_SafePath)
        {
            return std::unexpected(k_SafePath.error());
        }
        manifest.m_RuntimeVariants.push_back(
            TargetSdkRuntimeVariant{*k_Kind, k_Name, *k_SafePath, *sha, pic->AsBoolean()});
    }

    const auto* builtins = root.Get("builtins");
    if (!builtins || !builtins->IsObject())
    {
        return MakeAndroidError(TargetErrorReason::AndroidRuntimeMissing,
                                "runtime-pack.json requires 'builtins' object", *targetStr);
    }
    const auto* biPath = builtins->StringAt("path");
    const auto* biSha = builtins->StringAt("sha256");
    const auto* biPic = builtins->Get("pic");
    if (!biPath || !biSha || !IsValidSha256Hex(*biSha) || !biPic || !biPic->IsBoolean())
    {
        return MakeAndroidError(TargetErrorReason::AndroidRuntimeMissing,
                                "runtime-pack.json 'builtins' missing path/sha256/pic", *targetStr);
    }
    const auto k_SafeBi = ValidateSdkRelativePath(*biPath);
    if (!k_SafeBi)
    {
        return std::unexpected(k_SafeBi.error());
    }
    manifest.m_Builtins = TargetSdkBuiltins{*k_SafeBi, *biSha, biPic->AsBoolean()};
    manifest.m_InventoryPath = "runtime-pack.json";
    return manifest;
}

} // namespace Agni
