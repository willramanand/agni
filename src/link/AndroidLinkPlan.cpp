#include "link/AndroidLinkPlan.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "link/CrossLinkPlan.hpp"
#include "link/ElfInspection.hpp"
#include "link/FlagMatch.hpp"
#include "link/ResponseFile.hpp"
#include "platform/Files.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{

constexpr std::string_view k_ReasonNdkMissing = "android_ndk_missing";
constexpr std::string_view k_ReasonApiConflict = "android_api_conflict";
constexpr std::string_view k_ReasonAbiMismatch = "android_abi_mismatch";
constexpr std::string_view k_ReasonLinkInput = "android_link_input";
constexpr std::string_view k_ReasonPageAlignment = "android_page_alignment";
constexpr std::string_view k_ReasonUnsupported = "android_operation_unsupported";

constexpr const char* k_ExtraAndroidStrippedEnv[] = {
    "ANDROID_NDK_HOME",           "ANDROID_NDK_ROOT", "NDK_ROOT",
    "ANDROID_NDK_LATEST_HOME",    "CLANG_CONFIG",     "CLANG_CONFIG_FILE_SYSTEM_DIR",
    "CLANG_CONFIG_FILE_USER_DIR",
};

constexpr std::string_view k_ForbiddenCrtLeaves[] = {
    "crt1.o",
    "scrt1.o",
    "rcrt1.o",
    "gcrt1.o",
    "mcrt1.o",
    "crti.o",
    "crtn.o",
    "crtbegin.o",
    "crtend.o",
    "crtbegins.o",
    "crtends.o",
    "crtbegint.o",
    "crtendt.o",
    "crtbegin_so.o",
    "crtend_so.o",
    "crtbegin_dynamic.o",
    "crtbegin_static.o",
    "crtend_android.o",
};

constexpr std::string_view k_AndroidStubLibLeaves[] = {
    "libandroid.so",
    "liblog.so",
    "libc.so",
    "libm.so",
    "libdl.so",
    "libvulkan.so",
    "libjnigraphics.so",
    "libegl.so",
    "libglesv1_cm.so",
    "libglesv2.so",
    "libglesv3.so",
    "libopensles.so",
    "libaaudio.so",
    "libcamera2ndk.so",
    "libmediandk.so",
    "libneuralnetworks.so",
    "libz.so",
    "libstdc++.so",
    "libamidi.so",
    "libbinder_ndk.so",
    "libnativewindow.so",
    "libnativehelper.so",
    "libsync.so",
};

constexpr std::string_view k_GnuLinkerScriptExts[] = {".ld", ".lds", ".x", ".xc", ".xr", ".xu"};

auto MakeError(std::string_view reason, std::string message) -> std::unexpected<AndroidLinkError>
{
    return std::unexpected(AndroidLinkError{std::string(reason), std::move(message)});
}

auto AsciiLower(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size());
    for (const char k_C : text)
    {
        const auto k_U = static_cast<unsigned char>(k_C);
        out.push_back((k_U >= 'A' && k_U <= 'Z') ? static_cast<char>(k_U + ('a' - 'A')) : static_cast<char>(k_U));
    }
    return out;
}

auto FormatPath(const Fs::path& path) -> std::string
{
    return path.generic_string();
}

auto LeafLower(std::string_view pathOrName) -> std::string
{
    return AsciiLower(Fs::path(pathOrName).filename().string());
}

auto IsWholeArchiveMarker(std::string_view arg) -> bool
{
    return arg == "--whole-archive" || arg == "--no-whole-archive" || arg == "--start-lib" || arg == "--end-lib";
}

auto HasFlagPrefix(const std::vector<std::string>& args, std::string_view prefix) -> bool
{
    return std::any_of(args.begin(), args.end(),
                       [prefix](const std::string& arg)
                       {
                           return arg.starts_with(prefix);
                       });
}

auto StripWlPrefix(std::string_view arg) -> std::string_view
{
    if (arg.starts_with("-Wl,"))
    {
        return arg.substr(4);
    }
    return arg;
}

auto HasZOption(const std::vector<std::string>& args, std::string_view optionPrefix) -> bool
{
    for (std::size_t i = 0; i < args.size(); ++i)
    {
        const std::string_view k_Norm = StripWlPrefix(args[i]);
        if (k_Norm == "-z" && i + 1 < args.size() && args[i + 1].starts_with(optionPrefix))
        {
            return true;
        }
        if (k_Norm.starts_with("-z,") && k_Norm.substr(3).starts_with(optionPrefix))
        {
            return true;
        }
        if (k_Norm.starts_with("-z") && k_Norm.size() > 2 && k_Norm.substr(2).starts_with(optionPrefix))
        {
            return true;
        }
    }
    return false;
}

auto IsGnuLinkerScriptArg(std::string_view arg, bool prevWasDashT) -> bool
{
    if (prevWasDashT)
    {
        return true;
    }
    const std::string_view k_Norm = StripWlPrefix(arg);
    if (k_Norm.starts_with("--version-script=") || k_Norm.starts_with("-version-script="))
    {
        return false;
    }
    if (k_Norm == "-T" || k_Norm == "--script" || k_Norm.starts_with("--script=") || k_Norm.starts_with("-T"))
    {
        return true;
    }
    const std::string k_Ext = AsciiLower(Fs::path(k_Norm).extension().string());
    for (const auto k_ScriptExt : k_GnuLinkerScriptExts)
    {
        if (k_Ext == k_ScriptExt)
        {
            return true;
        }
    }
    return false;
}

auto IsDynamicLoaderArg(std::string_view arg) -> bool
{
    const std::string k_Lower = AsciiLower(arg);
    return k_Lower.starts_with("--dynamic-linker") || k_Lower.starts_with("-dynamic-linker") ||
           k_Lower.find("ld-linux") != std::string::npos || k_Lower.find("pt_interp") != std::string::npos;
}

auto IsForbiddenLtoOrPgoArg(std::string_view arg) -> std::optional<std::string>
{
    const std::string k_Lower = AsciiLower(arg);
    if (k_Lower == "-flto" || k_Lower.starts_with("-flto=") || k_Lower.starts_with("--lto") ||
        k_Lower.starts_with("-lto-"))
    {
        return "cross-toolchain LTO flag '" + std::string(arg) + "' is disabled for Android builds";
    }
    if (k_Lower.starts_with("-fprofile-") || k_Lower.starts_with("--pgo") ||
        k_Lower.find("clang_rt.profile") != std::string::npos)
    {
        return "PGO/coverage flag '" + std::string(arg) + "' is disabled for Android builds";
    }
    if (k_Lower.starts_with("-fsanitize") || k_Lower.find("clang_rt.asan") != std::string::npos ||
        k_Lower.find("clang_rt.tsan") != std::string::npos || k_Lower.find("clang_rt.ubsan") != std::string::npos ||
        k_Lower.find("clang_rt.fuzzer") != std::string::npos)
    {
        return "unsupported sanitizer flag '" + std::string(arg) + "' is disabled for Android builds";
    }
    return std::nullopt;
}

auto IsForbiddenGlibcOrHostLibrary(std::string_view arg) -> bool
{
    const std::string k_Lower = AsciiLower(arg);
    return k_Lower == "-lstdc++" || k_Lower == "-lgcc" || k_Lower == "-lgcc_s" || k_Lower == "-lgcc_eh" ||
           k_Lower.find("libc.so.6") != std::string::npos || k_Lower.find("libstdc++.so") != std::string::npos ||
           k_Lower.find("libpthread.so") != std::string::npos || k_Lower.find("librt.so") != std::string::npos ||
           k_Lower.find("libresolv.so") != std::string::npos || k_Lower.find("glibc") != std::string::npos;
}

auto ValidatePageSizeArg(std::string_view arg) -> std::expected<void, AndroidLinkError>
{
    const std::string_view k_Norm = StripWlPrefix(arg);
    const std::string k_Lower = AsciiLower(k_Norm);
    std::string_view value;
    if (k_Lower.starts_with("max-page-size="))
    {
        value = k_Norm.substr(std::string_view("max-page-size=").size());
    }
    else if (k_Lower.starts_with("-z,max-page-size="))
    {
        value = k_Norm.substr(std::string_view("-z,max-page-size=").size());
    }
    else if (k_Lower.starts_with("-zmax-page-size="))
    {
        value = k_Norm.substr(std::string_view("-zmax-page-size=").size());
    }
    else
    {
        return {};
    }
    std::uint64_t parsed = 0;
    bool hex = false;
    if (value.starts_with("0x") || value.starts_with("0X"))
    {
        hex = true;
        value.remove_prefix(2);
    }
    if (value.empty())
    {
        return MakeError(k_ReasonPageAlignment,
                         "empty max-page-size value in linker argument '" + std::string(arg) + "'");
    }
    for (const char k_C : value)
    {
        std::uint64_t digit = 0;
        if (k_C >= '0' && k_C <= '9')
        {
            digit = static_cast<std::uint64_t>(k_C - '0');
        }
        else if (hex && k_C >= 'a' && k_C <= 'f')
        {
            digit = static_cast<std::uint64_t>(k_C - 'a') + 10U;
        }
        else if (hex && k_C >= 'A' && k_C <= 'F')
        {
            digit = static_cast<std::uint64_t>(k_C - 'A') + 10U;
        }
        else
        {
            return MakeError(k_ReasonPageAlignment,
                             "invalid max-page-size value in linker argument '" + std::string(arg) + "'");
        }
        const std::uint64_t k_Base = hex ? 16 : 10;
        if (parsed > (UINT64_MAX - digit) / k_Base)
        {
            return MakeError(k_ReasonPageAlignment, "max-page-size overflow in '" + std::string(arg) + "'");
        }
        parsed = parsed * k_Base + digit;
    }
    if (parsed < k_AndroidElfMaxPageSizeBytes || (parsed & (parsed - 1)) != 0)
    {
        return MakeError(k_ReasonPageAlignment,
                         "Android ELF max-page-size must be a power of two >= 16384, got " + std::to_string(parsed));
    }
    return {};
}

auto ValidateFeatureExclusions(const AndroidLinkOptions& options) -> std::expected<void, AndroidLinkError>
{
    if (options.m_LtoEnabled)
    {
        return MakeError(k_ReasonUnsupported, "LTO is explicitly disabled for Android cross-toolchain links");
    }
    if (options.m_PgoEnabled)
    {
        return MakeError(k_ReasonUnsupported, "PGO is explicitly disabled for Android cross-toolchain links");
    }
    if (options.m_CoverageEnabled)
    {
        return MakeError(k_ReasonUnsupported, "coverage instrumentation is explicitly disabled for Android links");
    }
    if (!options.m_Sanitize.empty())
    {
        return MakeError(k_ReasonUnsupported, "sanitizers ('" + options.m_Sanitize +
                                                  "') are explicitly disabled for Android cross-toolchain links");
    }
    return {};
}

auto ValidateExtraArgs(const std::vector<std::string>& extraArgs) -> std::expected<void, AndroidLinkError>
{
    bool prevWasDashT = false;
    bool prevWasDynamicLinker = false;
    for (const auto& extra : extraArgs)
    {
        if (prevWasDynamicLinker)
        {
            return MakeError(k_ReasonLinkInput,
                             "dynamic loader argument '" + extra + "' (PT_INTERP) is forbidden in Android links");
        }
        if (IsWindowsCoffLinkerArg(extra))
        {
            return MakeError(k_ReasonLinkInput,
                             "Windows COFF linker flag/library '" + extra + "' is forbidden in Android links");
        }
        if (IsDynamicLoaderArg(extra))
        {
            return MakeError(k_ReasonLinkInput,
                             "Linux dynamic loader flag '" + extra + "' (PT_INTERP) is forbidden in Android links");
        }
        if (IsGnuLinkerScriptArg(extra, prevWasDashT))
        {
            return MakeError(k_ReasonLinkInput,
                             "GNU linker script argument '" + extra + "' is forbidden in Android links");
        }
        if (IsForbiddenGlibcOrHostLibrary(extra))
        {
            return MakeError(k_ReasonLinkInput,
                             "host/glibc library argument '" + extra + "' is forbidden in Android links");
        }
        if (const auto k_BadFeature = IsForbiddenLtoOrPgoArg(extra))
        {
            return MakeError(k_ReasonUnsupported, *k_BadFeature);
        }
        if (auto pageOk = ValidatePageSizeArg(extra); !pageOk)
        {
            return std::unexpected(pageOk.error());
        }
        prevWasDashT = (extra == "-T" || extra == "--script");
        prevWasDynamicLinker = (extra == "--dynamic-linker" || extra == "-dynamic-linker");
    }
    if (prevWasDashT)
    {
        return MakeError(k_ReasonLinkInput, "dangling '-T/--script' linker flag is forbidden in Android links");
    }
    if (prevWasDynamicLinker)
    {
        return MakeError(k_ReasonLinkInput, "dangling '--dynamic-linker' flag is forbidden in Android links");
    }
    return {};
}

auto ValidateInputListForAndroid(const std::vector<std::string>& inputs, bool rejectBundledStubs,
                                 std::uint16_t expectedMachine, bool validateMachines)
    -> std::expected<void, AndroidLinkError>
{
    for (const auto& input : inputs)
    {
        if (IsWholeArchiveMarker(input))
        {
            continue;
        }
        if (IsForbiddenAndroidCrtObject(input))
        {
            return MakeError(k_ReasonLinkInput,
                             "CRT startup object '" + input +
                                 "' must not be passed explicitly (use NDK Clang driver or omit CRT for archives)");
        }
        if (rejectBundledStubs && IsAndroidPlatformStubLibrary(input) && !input.starts_with("-l"))
        {
            return MakeError(k_ReasonLinkInput,
                             "NDK platform stub '" + input +
                                 "' must never be bundled as an input file; link dynamically via NDK driver");
        }
        if (IsWindowsCoffLinkerArg(input))
        {
            return MakeError(k_ReasonLinkInput, "Windows library/flag '" + input + "' is forbidden in Android links");
        }
        if (input.starts_with("-l") && IsForbiddenGlibcOrHostLibrary(input))
        {
            return MakeError(k_ReasonLinkInput, "host/glibc library '" + input + "' is forbidden in Android links");
        }
    }
    if (validateMachines)
    {
        std::vector<std::string> fileInputs;
        fileInputs.reserve(inputs.size());
        for (const auto& input : inputs)
        {
            if (IsWholeArchiveMarker(input) || input.starts_with("-l"))
            {
                continue;
            }
            fileInputs.push_back(input);
        }
        if (auto ok = ValidateInputObjectsMachine(fileInputs, expectedMachine); !ok)
        {
            return MakeError(k_ReasonAbiMismatch, ok.error());
        }
    }
    return {};
}

auto IsCoffOrMsvcArchiver(const Fs::path& archiver) -> bool
{
    const std::string k_Leaf = AsciiLower(archiver.filename().string());
    return k_Leaf.find("lld-link") != std::string::npos || k_Leaf.find("llvm-lib") != std::string::npos ||
           k_Leaf == "lib.exe";
}

auto HasFile(const Fs::path& path) -> bool
{
    if (path.empty())
    {
        return false;
    }
    std::error_code ec;
    return Fs::is_regular_file(path, ec) && !ec;
}

auto FilePathKey(const Fs::path& path) -> std::string
{
    std::error_code ec;
    const Fs::path k_Norm = Fs::weakly_canonical(path, ec);
    const std::string k_Text = (ec ? path.lexically_normal() : k_Norm).generic_string();
#ifdef _WIN32
    return AsciiLower(k_Text);
#else
    return k_Text;
#endif
}

} // namespace

auto AndroidLinkError::Format() const -> std::string
{
    return m_Message + " (reason: " + m_Reason + ")";
}

auto AndroidAbiForArch(std::string_view arch) -> std::string_view
{
    if (arch == "arm64" || arch == "aarch64")
    {
        return "arm64-v8a";
    }
    if (arch == "x64" || arch == "x86_64" || arch == "amd64")
    {
        return "x86_64";
    }
    return {};
}

auto AndroidBaseTripleForArch(std::string_view arch) -> std::string_view
{
    if (arch == "arm64" || arch == "aarch64")
    {
        return "aarch64-linux-android";
    }
    if (arch == "x64" || arch == "x86_64" || arch == "amd64")
    {
        return "x86_64-linux-android";
    }
    return {};
}

auto AndroidApiQualifiedTriple(std::string_view arch, int apiLevel) -> std::expected<std::string, AndroidLinkError>
{
    const std::string_view k_Base = AndroidBaseTripleForArch(arch);
    if (k_Base.empty())
    {
        return MakeError(k_ReasonAbiMismatch,
                         "unsupported Android architecture '" + std::string(arch) + "' (expected arm64 or x64)");
    }
    if (apiLevel < k_MinSupportedAndroidApi || apiLevel > k_MaxSupportedAndroidApi)
    {
        return MakeError(k_ReasonApiConflict, "Android API level " + std::to_string(apiLevel) +
                                                  " is outside supported range [" +
                                                  std::to_string(k_MinSupportedAndroidApi) + ", " +
                                                  std::to_string(k_MaxSupportedAndroidApi) + "]");
    }
    return std::string(k_Base) + std::to_string(apiLevel);
}

auto AndroidSysrootIncludeDirs(const Fs::path& sysroot, std::string_view arch) -> std::vector<Fs::path>
{
    std::vector<Fs::path> out;
    if (sysroot.empty())
    {
        return out;
    }
    std::error_code ec;
    const std::string_view k_Multiarch = AndroidBaseTripleForArch(arch);
    if (!k_Multiarch.empty())
    {
        const Fs::path k_ArchInc = sysroot / "usr" / "include" / k_Multiarch;
        if (Fs::is_directory(k_ArchInc, ec) && !ec)
        {
            out.push_back(Fs::weakly_canonical(k_ArchInc, ec));
        }
        ec.clear();
    }
    const Fs::path k_GenericInc = sysroot / "usr" / "include";
    if (Fs::is_directory(k_GenericInc, ec) && !ec)
    {
        const Fs::path k_Canon = Fs::weakly_canonical(k_GenericInc, ec);
        if (!ec && std::find(out.begin(), out.end(), k_Canon) == out.end())
        {
            out.push_back(k_Canon);
        }
    }
    return out;
}

auto IsAndroidPlatformStubLibrary(std::string_view pathOrName) -> bool
{
    const std::string k_Leaf = LeafLower(pathOrName);
    for (const auto k_Stub : k_AndroidStubLibLeaves)
    {
        if (k_Leaf == k_Stub)
        {
            return true;
        }
    }
    if (k_Leaf.ends_with(".so") || k_Leaf.find(".so.") != std::string::npos)
    {
        // Reject explicit NDK sysroot stub paths being passed as static/bundled inputs.
        const std::string k_Norm = AsciiLower(Fs::path(pathOrName).generic_string());
        if (k_Norm.find("usr/lib/aarch64-linux-android/") != std::string::npos ||
            k_Norm.find("usr/lib/x86_64-linux-android/") != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

auto IsForbiddenAndroidCrtObject(std::string_view pathOrName) -> bool
{
    const std::string k_Leaf = LeafLower(pathOrName);
    for (const auto k_Crt : k_ForbiddenCrtLeaves)
    {
        if (k_Leaf == k_Crt)
        {
            return true;
        }
    }
    return false;
}

auto SanitizedAndroidLinkEnv(const std::vector<std::string>& ambientNames) -> CrossLinkEnvironment
{
    CrossLinkEnvironment env = SanitizedCrossLinkEnv(ambientNames);
    std::set<std::string> seenLower;
    for (const auto& existing : env.m_UnsetVars)
    {
        seenLower.insert(AsciiLower(existing));
    }
    for (const char* name : k_ExtraAndroidStrippedEnv)
    {
        const std::string k_Lower = AsciiLower(name);
        if (seenLower.insert(k_Lower).second)
        {
            env.m_UnsetVars.emplace_back(name);
        }
    }
    return env;
}

auto PlanAndroidLink(const AndroidLinkOptions& options) -> std::expected<AndroidLinkInvocation, AndroidLinkError>
{
    if (options.m_Target.m_Os != "android")
    {
        return MakeError(k_ReasonAbiMismatch,
                         "AndroidLinkPlan supports Android targets only, got os '" + options.m_Target.m_Os + "'");
    }
    if (options.m_Kind == AndroidProductKind::Executable || options.m_Kind == AndroidProductKind::TestExecutable ||
        options.m_Kind == AndroidProductKind::ReloadableLibrary)
    {
        return MakeError(k_ReasonUnsupported,
                         "Android native builds support static archives and shared libraries only; executables and "
                         "reloadable plugins are unsupported");
    }
    if (auto featOk = ValidateFeatureExclusions(options); !featOk)
    {
        return std::unexpected(featOk.error());
    }
    if (options.m_Output.empty())
    {
        return MakeError(k_ReasonLinkInput, "AndroidLinkPlan requires a non-empty output path");
    }

    const std::string_view k_ExpectedAbi = AndroidAbiForArch(options.m_Target.m_Arch);
    const std::uint16_t k_ExpectedMachine = ElfMachineForArch(options.m_Target.m_Arch);
    if (k_ExpectedAbi.empty() || k_ExpectedMachine == 0)
    {
        return MakeError(k_ReasonAbiMismatch,
                         "unsupported Android target architecture '" + options.m_Target.m_Arch + "'");
    }
    if (!options.m_Target.m_Abi.empty() && options.m_Target.m_Abi != k_ExpectedAbi)
    {
        return MakeError(k_ReasonAbiMismatch, "Android ABI mismatch: target arch '" + options.m_Target.m_Arch +
                                                  "' expects ABI '" + std::string(k_ExpectedAbi) + "', got '" +
                                                  options.m_Target.m_Abi + "'");
    }

    int effectiveApi = options.m_Target.m_ApiLevel;
    if (effectiveApi == 0)
    {
        if (options.m_ExplicitApiRequired)
        {
            return MakeError(k_ReasonApiConflict,
                             "Android packaged/linked build requires an explicit API level (--android-api <N>)");
        }
        effectiveApi = k_DefaultAndroidApi;
    }
    if (effectiveApi < options.m_Sdk.m_MinSupportedApi || effectiveApi > options.m_Sdk.m_MaxSupportedApi)
    {
        return MakeError(k_ReasonApiConflict, "Android API level " + std::to_string(effectiveApi) +
                                                  " is outside NDK supported range [" +
                                                  std::to_string(options.m_Sdk.m_MinSupportedApi) + ", " +
                                                  std::to_string(options.m_Sdk.m_MaxSupportedApi) + "]");
    }
    auto tripleRes = AndroidApiQualifiedTriple(options.m_Target.m_Arch, effectiveApi);
    if (!tripleRes)
    {
        return std::unexpected(tripleRes.error());
    }
    const std::string k_ApiTriple = std::move(*tripleRes);

    if (auto extraOk = ValidateExtraArgs(options.m_ExtraLinkerArgs); !extraOk)
    {
        return std::unexpected(extraOk.error());
    }

    CrossLinkEnvironment env = SanitizedAndroidLinkEnv(options.m_AmbientEnvNames);

    if (options.m_Kind == AndroidProductKind::StaticArchive)
    {
        if (options.m_Tools.m_Archiver.empty())
        {
            return MakeError(k_ReasonNdkMissing,
                             "missing Android NDK archiver (llvm-ar) for target '" + k_ApiTriple + "'");
        }
        if (IsCoffOrMsvcArchiver(options.m_Tools.m_Archiver))
        {
            return MakeError(k_ReasonAbiMismatch, "COFF archiver '" + options.m_Tools.m_Archiver.string() +
                                                      "' cannot produce Android ELF static archive");
        }
        if (auto inOk = ValidateInputListForAndroid(options.m_Objects, true, k_ExpectedMachine, false); !inOk)
        {
            return std::unexpected(inOk.error());
        }

        std::vector<std::string> members;
        members.reserve(options.m_Objects.size());
        for (const auto& member : options.m_Objects)
        {
            if (IsWholeArchiveMarker(member))
            {
                continue;
            }
            if (member.starts_with("-l"))
            {
                return MakeError(k_ReasonLinkInput,
                                 "dynamic library flag '" + member + "' cannot be archived into a static library");
            }
            members.push_back(member);
        }
        if (!options.m_ArchiveStagingDir.empty())
        {
            auto flatRes = FlattenArchiveInputs(members, options.m_ArchiveStagingDir, k_ExpectedMachine);
            if (!flatRes)
            {
                return MakeError(k_ReasonAbiMismatch, flatRes.error());
            }
            members = std::move(*flatRes);
        }
        else
        {
            for (const auto& member : members)
            {
                const std::string k_Ext = AsciiLower(Fs::path(member).extension().string());
                if (k_Ext == ".a" || k_Ext == ".lib")
                {
                    return MakeError(k_ReasonLinkInput,
                                     "static archive input '" + member +
                                         "' requires archive staging dir to flatten (nested opaque archives are "
                                         "disallowed)");
                }
            }
            if (options.m_ValidateInputMachines)
            {
                if (auto ok = ValidateInputObjectsMachine(members, k_ExpectedMachine); !ok)
                {
                    return MakeError(k_ReasonAbiMismatch, ok.error());
                }
            }
        }

        std::vector<std::string> arArgs;
        arArgs.reserve(3 + members.size());
        arArgs.push_back(options.m_Tools.m_Archiver.string());
        arArgs.emplace_back("rcsD");
        arArgs.push_back(FormatPath(options.m_Output));
        for (const auto& member : members)
        {
            arArgs.push_back(FormatPath(Fs::path(member)));
        }

        const bool k_HadRsp = !options.m_ResponseFile.empty();
        auto wrapped = k_HadRsp ? WithResponseFile(std::move(arArgs), options.m_ResponseFile, ResponseFileFlavor::Gnu)
                                : std::expected<std::vector<std::string>, std::string>(std::move(arArgs));
        if (!wrapped)
        {
            return MakeError(k_ReasonLinkInput, wrapped.error());
        }
        const bool k_UsedRsp = wrapped->size() == 2 && (*wrapped)[1].starts_with('@');
        return AndroidLinkInvocation{
            std::move(*wrapped), std::move(env), options.m_ResponseFile, k_ApiTriple, {}, k_UsedRsp};
    }

    // Shared library link through NDK Clang driver (never host Clang, never -nostdlib/glibc CRT).
    if (options.m_Tools.m_Clang.empty())
    {
        return MakeError(k_ReasonNdkMissing, "missing Android NDK Clang driver for target '" + k_ApiTriple + "'");
    }
    if (!options.m_Tools.m_Lld.empty() && !IsGnuElfLinkerPath(options.m_Tools.m_Lld))
    {
        return MakeError(k_ReasonAbiMismatch, "Android shared library link requires GNU ELF ld.lld, got '" +
                                                  options.m_Tools.m_Lld.string() + "'");
    }
    if (options.m_Sdk.m_Sysroot.empty())
    {
        return MakeError(k_ReasonNdkMissing,
                         "Android shared library link requires an explicit NDK sysroot for '" + k_ApiTriple + "'");
    }
    if (auto inOk =
            ValidateInputListForAndroid(options.m_Objects, true, k_ExpectedMachine, options.m_ValidateInputMachines);
        !inOk)
    {
        return std::unexpected(inOk.error());
    }

    const std::string k_Soname = options.m_Soname.empty() ? options.m_Output.filename().string() : options.m_Soname;
    if (k_Soname.empty())
    {
        return MakeError(k_ReasonLinkInput, "Android shared library requires a non-empty SONAME");
    }
    if (k_Soname.find('/') != std::string::npos || k_Soname.find('\\') != std::string::npos)
    {
        return MakeError(k_ReasonLinkInput, "Android DT_SONAME '" + k_Soname +
                                                "' must be a bare library filename without path separators");
    }

    std::vector<std::string> driver;
    driver.reserve(32 + options.m_Sdk.m_LibraryRoots.size() + options.m_Objects.size() +
                   options.m_ExtraLinkerArgs.size() + options.m_UndefinedSymbols.size());
    driver.push_back(options.m_Tools.m_Clang.string());
    driver.emplace_back("--no-default-config");
    driver.push_back("--target=" + k_ApiTriple);
    driver.push_back("--sysroot=" + FormatPath(options.m_Sdk.m_Sysroot));
    driver.emplace_back("-fuse-ld=lld");
    if (!options.m_Tools.m_Lld.empty())
    {
        driver.push_back("--ld-path=" + FormatPath(options.m_Tools.m_Lld));
    }
    driver.emplace_back("-shared");
    driver.emplace_back("-fvisibility=hidden");

    for (const auto& libRoot : options.m_Sdk.m_LibraryRoots)
    {
        if (!libRoot.empty())
        {
            driver.push_back("-L" + FormatPath(libRoot));
        }
    }

    driver.emplace_back("-o");
    driver.push_back(FormatPath(options.m_Output));

    if (!HasFlagPrefix(options.m_ExtraLinkerArgs, "-soname="))
    {
        driver.emplace_back("-Xlinker");
        driver.push_back("-soname=" + k_Soname);
    }
    if (!options.m_VersionScript.empty() && !HasFlagPrefix(options.m_ExtraLinkerArgs, "--version-script="))
    {
        driver.emplace_back("-Xlinker");
        driver.push_back("--version-script=" + FormatPath(options.m_VersionScript));
    }
    if (!HasZOption(options.m_ExtraLinkerArgs, "max-page-size=") &&
        !HasFlagPrefix(options.m_ExtraLinkerArgs, "max-page-size="))
    {
        driver.emplace_back("-Xlinker");
        driver.emplace_back("-z");
        driver.emplace_back("-Xlinker");
        driver.emplace_back("max-page-size=16384");
    }
    if (!HasZOption(options.m_ExtraLinkerArgs, "defs") && !HasFlagPrefix(options.m_ExtraLinkerArgs, "defs"))
    {
        driver.emplace_back("-Xlinker");
        driver.emplace_back("-z");
        driver.emplace_back("-Xlinker");
        driver.emplace_back("defs");
    }
    if (options.m_UseBuildId && !HasFlagPrefix(options.m_ExtraLinkerArgs, "--build-id"))
    {
        driver.emplace_back("-Xlinker");
        driver.emplace_back("--build-id=sha1");
    }
    if (options.m_GcSections && !HasFlagPrefix(options.m_ExtraLinkerArgs, "--gc-sections"))
    {
        driver.emplace_back("-Xlinker");
        driver.emplace_back("--gc-sections");
    }

    for (const auto& input : options.m_Objects)
    {
        if (IsWholeArchiveMarker(input))
        {
            driver.emplace_back("-Xlinker");
            driver.push_back(input);
        }
        else if (input.starts_with("-l"))
        {
            driver.push_back(input);
        }
        else
        {
            driver.push_back(FormatPath(Fs::path(input)));
        }
    }

    for (const auto& sym : options.m_UndefinedSymbols)
    {
        if (!sym.empty())
        {
            driver.emplace_back("-Xlinker");
            driver.push_back("--undefined=" + sym);
        }
    }

    for (const auto& extra : options.m_ExtraLinkerArgs)
    {
        if (extra.starts_with("-l"))
        {
            driver.push_back(extra);
        }
        else
        {
            driver.emplace_back("-Xlinker");
            driver.push_back(extra);
        }
    }

    const bool k_HadRsp = !options.m_ResponseFile.empty();
    auto wrapped = k_HadRsp ? WithResponseFile(std::move(driver), options.m_ResponseFile, ResponseFileFlavor::Gnu)
                            : std::expected<std::vector<std::string>, std::string>(std::move(driver));
    if (!wrapped)
    {
        return MakeError(k_ReasonLinkInput, wrapped.error());
    }
    const bool k_UsedRsp = wrapped->size() == 2 && (*wrapped)[1].starts_with('@');
    return AndroidLinkInvocation{std::move(*wrapped), std::move(env), options.m_ResponseFile,
                                 k_ApiTriple,         k_Soname,       k_UsedRsp};
}

auto PlanAndroidStrip(const Fs::path& llvmStrip, const Fs::path& unstrippedInput, const Fs::path& strippedOutput)
    -> std::expected<std::vector<std::string>, AndroidLinkError>
{
    if (llvmStrip.empty())
    {
        return MakeError(k_ReasonNdkMissing, "missing Android NDK llvm-strip tool");
    }
    if (unstrippedInput.empty() || strippedOutput.empty())
    {
        return MakeError(k_ReasonLinkInput, "strip input and output paths must be non-empty");
    }
    if (FilePathKey(unstrippedInput) == FilePathKey(strippedOutput))
    {
        return MakeError(k_ReasonLinkInput,
                         "stripped output path must differ from unstripped symbols path to preserve debug info");
    }
    return std::vector<std::string>{
        llvmStrip.string(), "--strip-unneeded", "-o", FormatPath(strippedOutput), FormatPath(unstrippedInput),
    };
}

auto ResolveAndroidBundlePaths(const Fs::path& developerOutput, bool isShared, const Fs::path& emitHeader,
                               const Fs::path& packagedRoot, const Fs::path& symbolsRoot) -> AndroidArtifactBundlePaths
{
    AndroidArtifactBundlePaths bundle;
    bundle.m_DeveloperOutput = developerOutput;
    bundle.m_Header = emitHeader;
    const Fs::path k_Parent = developerOutput.parent_path();
    const Fs::path k_Leaf = developerOutput.filename();
    bundle.m_Manifest = Fs::path(developerOutput.string() + ".android-manifest.json");
    if (isShared)
    {
        const Fs::path k_PkgDir = packagedRoot.empty() ? (k_Parent / "packaged") : packagedRoot;
        const Fs::path k_SymDir = symbolsRoot.empty() ? (k_Parent / "symbols") : symbolsRoot;
        bundle.m_PackagedStripped = k_PkgDir / k_Leaf;
        bundle.m_UnstrippedSymbols = k_SymDir / (k_Leaf.string() + ".sym");
    }
    return bundle;
}

auto MissingAndroidSidecars(const AndroidArtifactBundlePaths& paths, bool requirePackaged, bool requireSymbols,
                            bool requireHeader, bool requireManifest) -> std::vector<Fs::path>
{
    std::vector<Fs::path> missing;
    if (!paths.m_DeveloperOutput.empty() && !HasFile(paths.m_DeveloperOutput))
    {
        missing.push_back(paths.m_DeveloperOutput);
    }
    if (requirePackaged && !paths.m_PackagedStripped.empty() && !HasFile(paths.m_PackagedStripped))
    {
        missing.push_back(paths.m_PackagedStripped);
    }
    if (requireSymbols && !paths.m_UnstrippedSymbols.empty() && !HasFile(paths.m_UnstrippedSymbols))
    {
        missing.push_back(paths.m_UnstrippedSymbols);
    }
    if (requireHeader && !paths.m_Header.empty() && !HasFile(paths.m_Header))
    {
        missing.push_back(paths.m_Header);
    }
    if (requireManifest && !paths.m_Manifest.empty() && !HasFile(paths.m_Manifest))
    {
        missing.push_back(paths.m_Manifest);
    }
    return missing;
}

auto VerifyAndroidHeaderAbiFingerprint(const Fs::path& headerPath, std::string_view abiSymbol)
    -> std::expected<void, AndroidLinkError>
{
    if (headerPath.empty())
    {
        return MakeError(k_ReasonLinkInput, "Android static archive header path is empty");
    }
    auto bytes = TryReadWholeFile(headerPath);
    if (!bytes)
    {
        return MakeError(k_ReasonLinkInput,
                         "cannot read emitted Android C header '" + headerPath.string() + "': " + bytes.error());
    }
    if (bytes->empty())
    {
        return MakeError(k_ReasonLinkInput, "emitted Android C header '" + headerPath.string() + "' is empty");
    }
    if (!abiSymbol.empty() && bytes->find(abiSymbol) == std::string::npos)
    {
        return MakeError(k_ReasonAbiMismatch, "emitted Android C header '" + headerPath.string() +
                                                  "' does not contain expected ABI fingerprint symbol '" +
                                                  std::string(abiSymbol) + "'");
    }
    return {};
}

} // namespace Agni
