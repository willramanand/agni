#include "link/CrossLinkPlan.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "link/ElfInspection.hpp"
#include "link/FlagMatch.hpp"
#include "link/ResponseFile.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <unistd.h>
#endif

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
constexpr const char* k_StrippedEnvVars[] = {
    "CPATH",
    "CPLUS_INCLUDE_PATH",
    "C_INCLUDE_PATH",
    "OBJC_INCLUDE_PATH",
    "LIBRARY_PATH",
    "LD_LIBRARY_PATH",
    "INCLUDE",
    "LIB",
    "LIBPATH",
    "COMPILER_PATH",
    "GCC_EXEC_PREFIX",
    "PKG_CONFIG_PATH",
    "PKG_CONFIG_LIBDIR",
    "PKG_CONFIG_SYSROOT_DIR",
    "PKG_CONFIG_ALLOW_SYSTEM_CFLAGS",
    "PKG_CONFIG_ALLOW_SYSTEM_LIBS",
    "PKG_CONFIG_DIR",
    "PKG_CONFIG_TOP_BUILD_DIR",
    "PKG_CONFIG_DISABLE_UNINSTALLED",
};

auto AsciiLowerCopy(std::string_view text) -> std::string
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

auto ShouldStripEnvVar(std::string_view name) -> bool
{
    if (LinkInternal::AsciiIStartsWith(name, "PKG_CONFIG_"))
    {
        return true;
    }
    for (const char* stripped : k_StrippedEnvVars)
    {
        if (name.size() == std::string_view(stripped).size() && LinkInternal::AsciiIStartsWith(name, stripped))
        {
            return true;
        }
    }
    return false;
}

auto IsWindowsCoffLinkerFlag(std::string_view arg) -> bool
{
    static constexpr std::string_view k_CoffPrefixes[] = {
        "/DEBUG",          "-DEBUG",          "/PDB:",          "-PDB:",          "/PDBALTPATH:", "-PDBALTPATH:",
        "/PDBSOURCEPATH:", "-PDBSOURCEPATH:", "/NATVIS:",       "-NATVIS:",       "/DEF:",        "-DEF:",
        "/IMPLIB:",        "-IMPLIB:",        "/LIBPATH:",      "-LIBPATH:",      "/OPT:",        "-OPT:",
        "/OUT:",           "-OUT:",           "/MAP:",          "-MAP:",          "/WINSYSROOT:", "-WINSYSROOT:",
        "/LLDIGNOREENV",   "-LLDIGNOREENV",   "/LLDLTOCACHE:",  "-LLDLTOCACHE:",  "/THREADS:",    "-THREADS:",
        "/IGNORE:",        "-IGNORE:",        "/WHOLEARCHIVE:", "-WHOLEARCHIVE:",
    };
    for (const auto k_Prefix : k_CoffPrefixes)
    {
        if (LinkInternal::AsciiIStartsWith(arg, k_Prefix))
        {
            return true;
        }
    }
    static constexpr std::string_view k_WinLibs[] = {
        "kernel32.lib", "libcpmt.lib", "libcmt.lib", "libucrt.lib",   "synchronization.lib",
        "advapi32.lib", "bcrypt.lib",  "msvcrt.lib", "vcruntime.lib",
    };
    for (const auto k_Lib : k_WinLibs)
    {
        if (arg.size() == k_Lib.size() && LinkInternal::AsciiIStartsWith(arg, k_Lib))
        {
            return true;
        }
    }
    if (arg.size() > 4 && LinkInternal::AsciiIStartsWith(arg.substr(arg.size() - 4), ".lib"))
    {
        return true;
    }
    return false;
}

auto HasLinkerFlagPrefix(const std::vector<std::string>& args, std::string_view prefix) -> bool
{
    return std::any_of(args.begin(), args.end(),
                       [prefix](const std::string& arg)
                       {
                           return arg.starts_with(prefix);
                       });
}

auto FormatPathForGnuDriver(const Fs::path& path) -> std::string
{
    return path.generic_string();
}

auto SafePathSegment(std::string_view segment) -> std::string
{
    std::string clean;
    clean.reserve(segment.size());
    for (const char k_C : segment)
    {
        if (k_C == '/' || k_C == '\\' || k_C == ':')
        {
            clean.push_back('_');
        }
        else
        {
            clean.push_back(k_C);
        }
    }
    if (clean.empty() || clean == "." || clean == "..")
    {
        return "default";
    }
    return clean;
}

auto CanonicalKeyForConflict(const Fs::path& path, bool caseInsensitive) -> std::string
{
    std::string key = path.lexically_normal().generic_string();
    while (key.size() > 1 && key.back() == '/')
    {
        key.pop_back();
    }
    if (caseInsensitive)
    {
        return AsciiLowerCopy(key);
    }
    return key;
}

} // namespace

auto DefaultDynamicInterpreter(std::string_view arch) -> std::string
{
    if (arch == "aarch64" || arch == "arm64")
    {
        return "/lib/ld-linux-aarch64.so.1";
    }
    if (arch == "x86_64" || arch == "x64" || arch == "amd64")
    {
        return "/lib64/ld-linux-x86-64.so.2";
    }
    return {};
}

auto CollectAmbientCrossEnvNames() -> std::vector<std::string>
{
    std::vector<std::string> names;
#ifdef _WIN32
    LPWCH block = GetEnvironmentStringsW();
    if (block != nullptr)
    {
        const wchar_t* cursor = block;
        while (*cursor != L'\0')
        {
            const std::wstring_view k_Entry(cursor);
            const std::size_t k_Eq = k_Entry.find(L'=');
            if (k_Eq != std::wstring_view::npos && k_Eq > 0)
            {
                const std::wstring_view k_NameW = k_Entry.substr(0, k_Eq);
                std::string name;
                name.reserve(k_NameW.size());
                bool ascii = true;
                for (const wchar_t k_Wc : k_NameW)
                {
                    if (k_Wc >= 0x80)
                    {
                        ascii = false;
                        break;
                    }
                    name.push_back(static_cast<char>(k_Wc));
                }
                if (ascii && ShouldStripEnvVar(name))
                {
                    names.push_back(std::move(name));
                }
            }
            cursor += k_Entry.size() + 1;
        }
        FreeEnvironmentStringsW(block);
    }
#else
    if (environ != nullptr)
    {
        for (char* const* env = environ; *env != nullptr; ++env)
        {
            const std::string_view k_Entry(*env);
            const std::size_t k_Eq = k_Entry.find('=');
            if (k_Eq != std::string_view::npos && k_Eq > 0)
            {
                const std::string_view k_Name = k_Entry.substr(0, k_Eq);
                if (ShouldStripEnvVar(k_Name))
                {
                    names.emplace_back(k_Name);
                }
            }
        }
    }
#endif
    return names;
}

auto SanitizedCrossLinkEnv(const std::vector<std::string>& ambientNames) -> CrossLinkEnvironment
{
    CrossLinkEnvironment env;
    std::set<std::string> seenLower;
    const auto k_Add = [&](std::string_view name)
    {
        const std::string k_Lower = AsciiLowerCopy(name);
        if (seenLower.insert(k_Lower).second)
        {
            env.m_UnsetVars.emplace_back(name);
        }
    };
    for (const char* var : k_StrippedEnvVars)
    {
        k_Add(var);
    }
    for (const auto& name : ambientNames)
    {
        if (ShouldStripEnvVar(name))
        {
            k_Add(name);
        }
    }
    return env;
}

auto IsGnuElfLinkerPath(const Fs::path& linkerPath) -> bool
{
    if (linkerPath.empty())
    {
        return false;
    }
    const std::string k_Leaf = AsciiLowerCopy(linkerPath.filename().string());
    if (k_Leaf.find("lld-link") != std::string::npos || k_Leaf.find("ld64.lld") != std::string::npos ||
        k_Leaf.find("wasm-ld") != std::string::npos || k_Leaf == "link.exe")
    {
        return false;
    }
    return k_Leaf.find("ld.lld") != std::string::npos || k_Leaf == "lld" || k_Leaf == "lld.exe" ||
           k_Leaf.starts_with("lld-");
}

auto IsWindowsCoffLinkerArg(std::string_view arg) -> bool
{
    return IsWindowsCoffLinkerFlag(arg);
}

auto PlanCrossLink(const CrossLinkOptions& options) -> std::expected<CrossLinkInvocation, std::string>
{
    if (options.m_Target.m_Os != "linux")
    {
        return std::unexpected("CrossLinkPlan supports GNU/Linux ELF targets only, got os '" + options.m_Target.m_Os +
                               "'");
    }
    if (options.m_Target.m_Triple.empty())
    {
        return std::unexpected("CrossLinkPlan requires a non-empty target triple");
    }
    if (options.m_Output.empty())
    {
        return std::unexpected("CrossLinkPlan requires a non-empty output path");
    }
    const std::uint16_t k_ExpectedMachine = ElfMachineForArch(options.m_Target.m_Arch);
    if (k_ExpectedMachine == 0)
    {
        return std::unexpected("unsupported ELF target architecture '" + options.m_Target.m_Arch + "'");
    }

    CrossLinkEnvironment env = SanitizedCrossLinkEnv(options.m_AmbientEnvNames);

    if (options.m_Kind == CrossProductKind::StaticArchive)
    {
        if (options.m_Tools.m_Archiver.empty())
        {
            return std::unexpected("missing cross archiver (llvm-ar) for target '" + options.m_Target.m_Triple + "'");
        }
        const std::string k_ArLeaf = AsciiLowerCopy(options.m_Tools.m_Archiver.filename().string());
        if (k_ArLeaf.find("lld-link") != std::string::npos || k_ArLeaf.find("llvm-lib") != std::string::npos ||
            k_ArLeaf == "lib.exe")
        {
            return std::unexpected("COFF archiver '" + options.m_Tools.m_Archiver.string() +
                                   "' cannot produce GNU/Linux ELF static archive");
        }
        std::vector<std::string> members;
        members.reserve(options.m_Objects.size());
        for (const auto& member : options.m_Objects)
        {
            if (member != "--whole-archive" && member != "--no-whole-archive" && member != "--start-lib" &&
                member != "--end-lib")
            {
                members.push_back(member);
            }
        }
        if (!options.m_ArchiveStagingDir.empty())
        {
            auto flatRes = FlattenArchiveInputs(members, options.m_ArchiveStagingDir, k_ExpectedMachine);
            if (!flatRes)
            {
                return std::unexpected(flatRes.error());
            }
            members = std::move(*flatRes);
        }
        else
        {
            // Never allow nested opaque archives when no staging directory is provided.
            for (const auto& member : members)
            {
                const std::string k_Ext = AsciiLowerCopy(Fs::path(member).extension().string());
                if (k_Ext == ".a" || k_Ext == ".lib")
                {
                    return std::unexpected("static archive input '" + member +
                                           "' requires archive staging dir to flatten (nested opaque archives are "
                                           "disallowed)");
                }
            }
            if (options.m_ValidateInputMachines)
            {
                if (auto ok = ValidateInputObjectsMachine(members, k_ExpectedMachine); !ok)
                {
                    return std::unexpected(ok.error());
                }
            }
            for (auto& member : members)
            {
                member = FormatPathForGnuDriver(Fs::path(member));
            }
        }

        std::vector<std::string> arArgs;
        arArgs.reserve(3 + members.size());
        arArgs.push_back(options.m_Tools.m_Archiver.string());
        arArgs.emplace_back("rcsD");
        arArgs.push_back(FormatPathForGnuDriver(options.m_Output));
        for (const auto& m : members)
        {
            arArgs.push_back(FormatPathForGnuDriver(Fs::path(m)));
        }

        const bool k_HadRsp = !options.m_ResponseFile.empty();
        auto wrapped = k_HadRsp ? WithResponseFile(std::move(arArgs), options.m_ResponseFile, ResponseFileFlavor::Gnu)
                                : std::expected<std::vector<std::string>, std::string>(std::move(arArgs));
        if (!wrapped)
        {
            return std::unexpected(wrapped.error());
        }
        const bool k_UsedRsp = wrapped->size() == 2 && (*wrapped)[1].starts_with('@');
        return CrossLinkInvocation{std::move(*wrapped), std::move(env), options.m_ResponseFile, k_UsedRsp};
    }

    if (options.m_Tools.m_Clang.empty())
    {
        return std::unexpected("missing host Clang driver for cross link to '" + options.m_Target.m_Triple + "'");
    }
    if (!IsGnuElfLinkerPath(options.m_Tools.m_Lld))
    {
        return std::unexpected("cross link to '" + options.m_Target.m_Triple + "' requires GNU ELF ld.lld, got '" +
                               options.m_Tools.m_Lld.string() + "'");
    }
    if (options.m_Sdk.m_Sysroot.empty())
    {
        return std::unexpected("cross link to '" + options.m_Target.m_Triple + "' requires an explicit --sysroot");
    }
    for (const auto& extra : options.m_ExtraLinkerArgs)
    {
        if (IsWindowsCoffLinkerFlag(extra))
        {
            return std::unexpected("Windows COFF linker flag/library '" + extra +
                                   "' is forbidden in GNU/Linux ELF cross link");
        }
    }
    if (options.m_ValidateInputMachines)
    {
        if (auto ok = ValidateInputObjectsMachine(options.m_Objects, k_ExpectedMachine); !ok)
        {
            return std::unexpected(ok.error());
        }
    }

    const bool k_IsShared = options.m_Kind == CrossProductKind::SharedLibrary;
    const bool k_IsPieExe =
        options.m_Kind == CrossProductKind::Executable || options.m_Kind == CrossProductKind::TestExecutable;

    std::vector<std::string> driver;
    driver.reserve(24 + options.m_Sdk.m_LibraryRoots.size() + options.m_Objects.size() +
                   options.m_ExtraLinkerArgs.size() + options.m_UndefinedSymbols.size());
    driver.push_back(options.m_Tools.m_Clang.string());
    driver.emplace_back("--no-default-config");
    driver.push_back("--target=" + options.m_Target.m_Triple);
    driver.push_back("--sysroot=" + FormatPathForGnuDriver(options.m_Sdk.m_Sysroot));
    driver.emplace_back("-fuse-ld=lld");
    driver.push_back("--ld-path=" + FormatPathForGnuDriver(options.m_Tools.m_Lld));

    if (k_IsShared)
    {
        driver.emplace_back("-shared");
        const std::string k_Soname = options.m_Soname.empty() ? options.m_Output.filename().string() : options.m_Soname;
        if (!k_Soname.empty() && !HasLinkerFlagPrefix(options.m_ExtraLinkerArgs, "-soname="))
        {
            driver.emplace_back("-Xlinker");
            driver.push_back("-soname=" + k_Soname);
        }
        if (!options.m_VersionScript.empty() && !HasLinkerFlagPrefix(options.m_ExtraLinkerArgs, "--version-script="))
        {
            driver.emplace_back("-Xlinker");
            driver.push_back("--version-script=" + FormatPathForGnuDriver(options.m_VersionScript));
        }
    }
    else if (k_IsPieExe)
    {
        driver.emplace_back("-pie");
        std::string interp = options.m_Sdk.m_DynamicInterpreter;
        if (interp.empty())
        {
            interp = options.m_Target.m_DynamicInterpreter;
        }
        if (interp.empty())
        {
            interp = DefaultDynamicInterpreter(options.m_Target.m_Arch);
        }
        if (!interp.empty() && !HasLinkerFlagPrefix(options.m_ExtraLinkerArgs, "--dynamic-linker="))
        {
            driver.emplace_back("-Xlinker");
            driver.push_back("--dynamic-linker=" + interp);
        }
    }

    for (const auto& libRoot : options.m_Sdk.m_LibraryRoots)
    {
        if (!libRoot.empty())
        {
            driver.push_back("-L" + FormatPathForGnuDriver(libRoot));
        }
    }

    driver.emplace_back("-o");
    driver.push_back(FormatPathForGnuDriver(options.m_Output));

    if (options.m_UseBuildId && !HasLinkerFlagPrefix(options.m_ExtraLinkerArgs, "--build-id"))
    {
        driver.emplace_back("-Xlinker");
        driver.emplace_back("--build-id=sha1");
    }
    if (options.m_GcSections && !HasLinkerFlagPrefix(options.m_ExtraLinkerArgs, "--gc-sections"))
    {
        driver.emplace_back("-Xlinker");
        driver.emplace_back("--gc-sections");
    }

    // Use explicit CRT objects when the SDK provides a flat relocatable sysroot/lib + sysroot/lib/gcc
    // layout (e.g. L3 target SDK) where Clang's GCC-triplet discovery does not locate crtbeginS.o.
    const auto k_FindCrt = [&](std::string_view fileName) -> Fs::path
    {
        std::error_code ec;
        for (const auto& root : options.m_Sdk.m_LibraryRoots)
        {
            const Fs::path k_Candidate = root / fileName;
            if (!root.empty() && Fs::is_regular_file(k_Candidate, ec) && !ec)
            {
                return k_Candidate;
            }
            ec.clear();
        }
        Fs::path fallback = options.m_Sdk.m_Sysroot / "lib" / fileName;
        if (Fs::is_regular_file(fallback, ec) && !ec)
        {
            return fallback;
        }
        return {};
    };
    const Fs::path k_Scrt1 = k_IsPieExe ? k_FindCrt("Scrt1.o") : Fs::path{};
    const Fs::path k_Crti = k_FindCrt("crti.o");
    const Fs::path k_CrtbeginS = k_FindCrt("crtbeginS.o");
    const Fs::path k_CrtendS = k_FindCrt("crtendS.o");
    const Fs::path k_Crtn = k_FindCrt("crtn.o");
    const bool k_ExplicitCrt = !k_Crti.empty() && !k_CrtbeginS.empty() && !k_CrtendS.empty() && !k_Crtn.empty() &&
                               (!k_IsPieExe || !k_Scrt1.empty());
    if (k_ExplicitCrt)
    {
        driver.emplace_back("-nostdlib");
        if (k_IsPieExe)
        {
            driver.push_back(FormatPathForGnuDriver(k_Scrt1));
        }
        driver.push_back(FormatPathForGnuDriver(k_Crti));
        driver.push_back(FormatPathForGnuDriver(k_CrtbeginS));
    }

    // Preserve exact LinkInputs / LinkRuntime dependency ordering inside Clang's CRT wrapper.
    for (const auto& input : options.m_Objects)
    {
        if (input == "--whole-archive" || input == "--no-whole-archive" || input.starts_with('-'))
        {
            driver.emplace_back("-Xlinker");
            driver.push_back(input);
        }
        else
        {
            driver.push_back(FormatPathForGnuDriver(Fs::path(input)));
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

    // Pass linker flags verbatim via -Xlinker so embedded commas never split.
    for (const auto& extra : options.m_ExtraLinkerArgs)
    {
        driver.emplace_back("-Xlinker");
        driver.push_back(extra);
    }

    if (k_ExplicitCrt)
    {
        driver.emplace_back("-lc");
        driver.emplace_back("-lgcc");
        if (!k_FindCrt("libgcc_s.so").empty())
        {
            driver.emplace_back("-Xlinker");
            driver.emplace_back("--as-needed");
            driver.emplace_back("-lgcc_s");
            driver.emplace_back("-Xlinker");
            driver.emplace_back("--no-as-needed");
        }
        driver.push_back(FormatPathForGnuDriver(k_CrtendS));
        driver.push_back(FormatPathForGnuDriver(k_Crtn));
    }

    const bool k_HadRsp = !options.m_ResponseFile.empty();
    auto wrapped = k_HadRsp ? WithResponseFile(std::move(driver), options.m_ResponseFile, ResponseFileFlavor::Gnu)
                            : std::expected<std::vector<std::string>, std::string>(std::move(driver));
    if (!wrapped)
    {
        return std::unexpected(wrapped.error());
    }
    const bool k_UsedRsp = wrapped->size() == 2 && (*wrapped)[1].starts_with('@');
    return CrossLinkInvocation{std::move(*wrapped), std::move(env), options.m_ResponseFile, k_UsedRsp};
}

auto DefaultOutputFilename(std::string_view moduleName, std::string_view targetOs, std::string_view libraryKind)
    -> std::string
{
    const bool k_TargetWindows = targetOs == "windows";
    if (!libraryKind.empty())
    {
        const bool k_Shared = libraryKind == "shared" || libraryKind == "reloadable";
        return (k_TargetWindows ? std::string() : std::string("lib")) + std::string(moduleName) +
               (k_TargetWindows ? (k_Shared ? ".dll" : ".lib") : (k_Shared ? ".so" : ".a"));
    }
    return std::string(moduleName) + (k_TargetWindows ? ".exe" : "");
}

auto ResolveDefaultOutputPath(const OutputNamingRequest& request) -> Fs::path
{
    const Fs::path k_BuildDir = request.m_StateRoot / "build";
    if (request.m_IsForeignTarget)
    {
        const std::string k_Target = SafePathSegment(request.m_TargetName);
        const std::string k_Profile =
            request.m_Profile.empty() ? std::string("dev") : SafePathSegment(request.m_Profile);
        const Fs::path k_TargetDir = k_BuildDir / k_Target / k_Profile;
        if (request.m_EmitObj)
        {
            return k_TargetDir / (request.m_ModuleName + "-obj");
        }
        return k_TargetDir / DefaultOutputFilename(request.m_ModuleName, request.m_TargetOs, request.m_LibraryKind);
    }

    // Native default paths remain untouched.
    if (request.m_EmitObj)
    {
        return k_BuildDir / (request.m_ModuleName + "-" + request.m_TargetName + "-obj");
    }
    return k_BuildDir / DefaultOutputFilename(request.m_ModuleName, request.m_TargetOs, request.m_LibraryKind);
}

auto DetectOutputDestinationConflicts(const std::vector<ExplicitOutputClaim>& claims)
    -> std::expected<void, std::string>
{
    for (std::size_t i = 0; i < claims.size(); ++i)
    {
        if (claims[i].m_Destination.empty())
        {
            continue;
        }
        for (std::size_t j = i + 1; j < claims.size(); ++j)
        {
            if (claims[j].m_Destination.empty())
            {
                continue;
            }
            const bool k_CaseInsensitive = claims[i].m_CaseInsensitive || claims[j].m_CaseInsensitive;
            const std::string k_A = CanonicalKeyForConflict(claims[i].m_Destination, k_CaseInsensitive);
            const std::string k_B = CanonicalKeyForConflict(claims[j].m_Destination, k_CaseInsensitive);
            if (k_A == k_B)
            {
                return std::unexpected("output destination conflict on '" + claims[i].m_Destination.string() +
                                       "' between " + claims[i].m_OwnerLabel + " and " + claims[j].m_OwnerLabel);
            }
        }
    }
    return {};
}

} // namespace Agni
