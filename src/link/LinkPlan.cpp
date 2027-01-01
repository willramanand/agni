#include "link/LinkPlan.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "config.hpp"
#include "link/FlagMatch.hpp"
#include "link/LinkOptions.hpp"
#include "link/ResponseFile.hpp"
#include "NativeTools.hpp"
#ifdef _WIN32
#include "platform/Environment.hpp"
#endif

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
auto IsThinLtoCacheFlag(std::string_view arg) -> bool
{
    return LinkInternal::AsciiIStartsWith(arg, "/lldltocache:") ||
           LinkInternal::AsciiIStartsWith(arg, "-lldltocache:") || arg.starts_with("--thinlto-cache-dir=") ||
           arg == "-cache_path_lto";
}

auto IsLtoActiveFlag(std::string_view arg) -> bool
{
    return LinkInternal::AsciiIStartsWith(arg, "/opt:lldlto") || LinkInternal::AsciiIStartsWith(arg, "-opt:lldlto") ||
           arg.starts_with("--lto-O") || arg.starts_with("--lto=") || arg == "-flto";
}

auto ObjectIsLlvmBitcode(const std::string& path) -> bool
{
    std::ifstream in(Fs::path(path), std::ios::binary);
    if (!in)
    {
        return false;
    }
    char raw[4] = {};
    in.read(raw, 4);
    if (in.gcount() != 4)
    {
        return false;
    }
    const auto k_B0 = static_cast<unsigned char>(raw[0]);
    const auto k_B1 = static_cast<unsigned char>(raw[1]);
    const auto k_B2 = static_cast<unsigned char>(raw[2]);
    const auto k_B3 = static_cast<unsigned char>(raw[3]);
    // Raw LLVM bitcode ('B', 'C', 0xC0, 0xDE) or Darwin/wrapper bitcode (0xDE,
    // 0xC0, 0x17, 0x0B).
    return (k_B0 == 'B' && k_B1 == 'C' && k_B2 == 0xC0 && k_B3 == 0xDE) ||
           (k_B0 == 0xDE && k_B1 == 0xC0 && k_B2 == 0x17 && k_B3 == 0x0B);
}

auto HostLinkOs() -> std::string_view
{
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}
} // namespace

namespace
{
auto ExpandLinkLine(const char* const* captured, bool shared, const std::vector<std::string>& objects,
                    const Fs::path& output, const Fs::path& responseFile, const std::vector<std::string>& extra,
                    std::string_view targetTriple, const Fs::path& linkerOverride)
    -> std::expected<std::vector<std::string>, std::string>;
} // namespace

auto NativeHostTriple() -> std::string_view
{
#if defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
    return "aarch64-pc-windows-msvc";
#else
    return "x86_64-pc-windows-msvc";
#endif
#elif defined(__linux__)
#if defined(__aarch64__) || defined(__arm64__)
    return "aarch64-unknown-linux-gnu";
#else
    return "x86_64-unknown-linux-gnu";
#endif
#elif defined(__APPLE__)
#if defined(__aarch64__) || defined(__arm64__)
    return "arm64-apple-darwin";
#else
    return "x86_64-apple-darwin";
#endif
#else
    return "";
#endif
}

auto LinkCommand(const std::vector<std::string>& objects, const Fs::path& output, const Fs::path& responseFile,
                 const std::vector<std::string>& extra, std::string_view targetTriple, const Fs::path& linkerOverride)
    -> std::expected<std::vector<std::string>, std::string>
{
    static const char* const k_Captured[] = {AGNI_LINK_ARGUMENTS nullptr};
    return ExpandLinkLine(k_Captured, false, objects, output, responseFile, extra, targetTriple, linkerOverride);
}

auto SharedLinkAvailable() -> bool
{
    static const char* const k_Captured[] = {AGNI_LINK_SHARED_ARGUMENTS nullptr};
    return k_Captured[0] != nullptr;
}

auto SharedLinkCommand(const std::vector<std::string>& objects, const Fs::path& output, const Fs::path& responseFile,
                       const std::vector<std::string>& extra, std::string_view targetTriple,
                       const Fs::path& linkerOverride) -> std::expected<std::vector<std::string>, std::string>
{
    static const char* const k_Captured[] = {AGNI_LINK_SHARED_ARGUMENTS nullptr};
    return ExpandLinkLine(k_Captured, true, objects, output, responseFile, extra, targetTriple, linkerOverride);
}

auto ArchiveAvailable() -> bool
{
    return !NativeTools::Archiver().empty();
}

auto ImportLibFromDefCommand(const Fs::path& defPath, std::string_view arch, const Fs::path& output,
                             const Fs::path& archiverOverride) -> std::expected<std::vector<std::string>, std::string>
{
    const auto k_Archiver = archiverOverride.empty() ? NativeTools::Archiver() : archiverOverride;
    if (k_Archiver.empty())
    {
        return std::unexpected("missing native archiver (lld-link)");
    }
    const std::string k_Machine = arch == "aarch64" ? "ARM64" : (arch == "x86" ? "X86" : "X64");
    return std::vector<std::string>{
        k_Archiver.string(), "/LIB", "/DEF:" + defPath.string(), "/MACHINE:" + k_Machine, "/OUT:" + output.string(),
    };
}

auto ArchiveCommand(const std::vector<std::string>& members, const Fs::path& output, const Fs::path& responseFile,
                    std::string_view targetTriple, const Fs::path& archiverOverride)
    -> std::expected<std::vector<std::string>, std::string>
{
    const std::string_view k_HostTriple = NativeHostTriple();
    if (!targetTriple.empty() && !k_HostTriple.empty() && targetTriple != k_HostTriple)
    {
        return std::unexpected("cannot replay host native archive command for foreign target '" +
                               std::string(targetTriple) + "'; use CrossLinkPlan with llvm-ar");
    }
    const auto k_Archiver = archiverOverride.empty() ? NativeTools::Archiver() : archiverOverride;
    if (k_Archiver.empty())
    {
        return std::unexpected("missing native archiver (lld-link / llvm-ar)");
    }
    std::vector<std::string> arguments{k_Archiver.string()};
#ifdef _WIN32
    // lld-link's llvm-lib mode (deterministic, no timestamps): archive inputs are
    // flattened into the output's members.
    arguments.insert(arguments.end(), {"/lib", "/nologo", "/out:" + output.string()});
    const ResponseFileFlavor k_Flavor = ResponseFileFlavor::Windows;
#else
    // q + L: append the members, an archive input's members flattened; D: no
    // timestamps / ids.
    arguments.insert(arguments.end(), {"qcsDL", output.string()});
    const ResponseFileFlavor k_Flavor = ResponseFileFlavor::Gnu;
#endif
    arguments.insert(arguments.end(), members.begin(), members.end());
    return WithResponseFile(std::move(arguments), responseFile, k_Flavor);
}

namespace
{
auto ExpandLinkLine(const char* const* captured, bool shared, const std::vector<std::string>& objects,
                    const Fs::path& output, const Fs::path& responseFile, const std::vector<std::string>& extra,
                    std::string_view targetTriple, const Fs::path& linkerOverride)
    -> std::expected<std::vector<std::string>, std::string>
{
    const std::string_view k_HostTriple = NativeHostTriple();
    const std::string_view k_ResolvedTriple = targetTriple.empty() ? k_HostTriple : targetTriple;
    if (!k_HostTriple.empty() && !k_ResolvedTriple.empty() && k_ResolvedTriple != k_HostTriple)
    {
        return std::unexpected("cannot replay host captured link command for foreign target '" +
                               std::string(k_ResolvedTriple) + "'; use CrossLinkPlan with an explicit SDK/sysroot");
    }
    const std::string_view k_Input = AGNI_LINK_INPUT_PLACEHOLDER;
    const std::string_view k_Placeholder = AGNI_LINK_OUTPUT_PLACEHOLDER;
    const auto k_Linker = linkerOverride.empty() ? NativeTools::Linker() : linkerOverride;
    if (k_Linker.empty())
    {
        return std::unexpected("missing linker (set AGNI_LLD to an absolute path)");
    }
    const bool k_Portable = !NativeTools::UseCapturedSdk();
    std::vector<std::string> arguments{k_Linker.string()};
#ifdef __linux__
    if (k_Portable)
    {
        // The builder's captured ELF line contains its CRT objects, dynamic loader,
        // GCC versions and search paths. Let the host driver supply those instead.
        // Keep low-level arguments in order, including --whole-archive boundaries.
        arguments.insert(arguments.end(), objects.begin(), objects.end());
        arguments.emplace_back("--gc-sections");
    }
#else
    (void)shared;
#endif
    for (const auto* const* at = captured; *at; ++at)
    {
        const std::string_view k_Argument = *at;
#ifdef __linux__
        if (k_Portable)
        {
            if (k_Argument == "--icf=safe")
            {
                arguments.emplace_back(k_Argument);
            }
            continue;
        }
#elif defined(_WIN32)
        if (k_Portable && (LinkInternal::AsciiIStartsWith(k_Argument, "-libpath:") ||
                           LinkInternal::AsciiIStartsWith(k_Argument, "/libpath:")))
        {
            continue;
        }
#endif
        if (k_Argument == k_Input)
        {
            arguments.insert(arguments.end(), objects.begin(), objects.end());
        }
        else if (!k_Placeholder.empty() && k_Argument.ends_with(k_Placeholder))
        {
            arguments.push_back(std::string(k_Argument.substr(0, k_Argument.size() - k_Placeholder.size())) +
                                output.string());
        }
        else
        {
            arguments.emplace_back(k_Argument);
        }
    }
#ifdef _WIN32
    if (k_Portable)
    {
        // LIB directories are trusted only when absolute. Ignore the ambient
        // search list after passing those directories individually to lld-link.
        // With no complete SDK leave its normal VS/Windows discovery enabled.
        arguments.emplace_back("/lldignoreenv");
        const auto k_LibsEnv = TryEnvironmentValue("LIB");
        const std::string k_Libs = (k_LibsEnv && *k_LibsEnv) ? **k_LibsEnv : std::string{};
        std::string_view remaining(k_Libs);
        bool crt = false;
        bool ucrt = false;
        bool sdk = false;
        while (!remaining.empty())
        {
            const auto k_Next = remaining.find(';');
            const Fs::path k_Dir(remaining.substr(0, k_Next));
            std::error_code ec;
            if (k_Dir.is_absolute() && Fs::is_directory(k_Dir, ec))
            {
                const auto k_Path = Fs::canonical(k_Dir, ec);
                if (!ec)
                {
                    arguments.push_back("/libpath:" + k_Path.string());
                    crt |= Fs::is_regular_file(k_Path / "libcmt.lib", ec);
                    ucrt |= Fs::is_regular_file(k_Path / "libucrt.lib", ec);
                    sdk |= Fs::is_regular_file(k_Path / "kernel32.lib", ec);
                }
            }
            if (k_Next == std::string_view::npos)
            {
                break;
            }
            remaining.remove_prefix(k_Next + 1);
        }
        if (!(crt && ucrt && sdk))
        {
            for (const auto& path : NativeTools::InstalledWindowsSdk().m_Libraries)
            {
                arguments.push_back("/libpath:" + path.string());
            }
        }
        if (crt && ucrt && sdk &&
            std::none_of(extra.begin(), extra.end(),
                         [](const auto& arg)
                         {
                             return LinkInternal::AsciiIStartsWith(arg, "/winsysroot:") ||
                                    LinkInternal::AsciiIStartsWith(arg, "-winsysroot:");
                         }))
        {
            arguments.emplace_back("/winsysroot:NUL");
        }
        const auto k_Root = NativeTools::ResourceRoot();
        if (!k_Root.empty())
        {
            const std::string k_TripleDir(k_ResolvedTriple);
            for (const std::string_view k_Subdir : {std::string_view(k_TripleDir), std::string_view("windows")})
            {
                if (k_Subdir.empty())
                {
                    continue;
                }
                std::error_code ec;
                if (Fs::is_directory(k_Root / k_Subdir, ec))
                {
                    arguments.push_back("/libpath:" + (k_Root / k_Subdir).string());
                }
            }
        }
    }
    const std::string k_LinkerName = k_Linker.filename().string();
    if (LinkInternal::AsciiIContains(k_LinkerName, "lld"))
    {
        const auto k_HasIgnoreImportedDllMain = [](const auto& arg)
        {
            return LinkInternal::AsciiIStartsWith(arg, "/ignore:importeddllmain") ||
                   LinkInternal::AsciiIStartsWith(arg, "-ignore:importeddllmain");
        };
        if (std::none_of(arguments.begin(), arguments.end(), k_HasIgnoreImportedDllMain) &&
            std::none_of(extra.begin(), extra.end(), k_HasIgnoreImportedDllMain))
        {
            arguments.emplace_back("/ignore:importeddllmain");
        }
    }
    // Phase 4B: lld-link's `addLibSearchPaths()` probes Visual Studio via
    // COM/Registry (~10-15 ms per link) whenever `/winsysroot:` is absent, even
    // though link_command.cmake already captured every explicit MSVC/SDK
    // `-libpath:` from AGNI_HOST_LIB. Pass `/lldignoreenv` and
    // `/winsysroot:NUL` (the reserved Windows device name, never a directory)
    // ONLY when configure captured non-empty host MSVC/SDK libpaths
    // (AGNI_HAS_HOST_LIB) and the captured line carries a `-libpath:` outside
    // Clang's own resource dir.
#if AGNI_HAS_HOST_LIB
    if (!k_Portable && LinkInternal::AsciiIContains(k_LinkerName, "lld"))
    {
        bool hasHostLibpath = false;
        bool hasIgnoreenv = false;
        bool hasWinsysroot = false;
        const auto k_ScanOverrides = [&](std::string_view a)
        {
            if (LinkInternal::AsciiIStartsWith(a, "-lldignoreenv") ||
                LinkInternal::AsciiIStartsWith(a, "/lldignoreenv"))
            {
                hasIgnoreenv = true;
            }
            if (LinkInternal::AsciiIStartsWith(a, "-winsysroot:") || LinkInternal::AsciiIStartsWith(a, "/winsysroot:"))
            {
                hasWinsysroot = true;
            }
        };
        for (const auto& a : arguments)
        {
            if (LinkInternal::AsciiIStartsWith(a, "-libpath:") || LinkInternal::AsciiIStartsWith(a, "/libpath:"))
            {
                const std::string_view k_Dir = std::string_view(a).substr(9);
                if (!LinkInternal::AsciiIContains(k_Dir, "\\lib\\clang\\") &&
                    !LinkInternal::AsciiIContains(k_Dir, "/lib/clang/"))
                {
                    hasHostLibpath = true;
                }
            }
            k_ScanOverrides(a);
        }
        for (const auto& a : extra)
        {
            k_ScanOverrides(a);
        }
        if (hasHostLibpath)
        {
            if (!hasIgnoreenv)
            {
                arguments.emplace_back("/lldignoreenv");
            }
            if (!hasWinsysroot)
            {
                arguments.emplace_back("/winsysroot:NUL");
            }
        }
    }
#endif
#else
    // H1.6 (D86): panic traces print the ELF NT_GNU_BUILD_ID; ask lld for one
    // unless the captured driver line already does.
    if (std::none_of(arguments.begin(), arguments.end(),
                     [](const std::string& a)
                     {
                         return a.starts_with("--build-id");
                     }))
    {
        arguments.emplace_back("--build-id=sha1");
    }
#endif
    const bool k_NoIncEnv = LinkInternal::LinkIncrementalDisabledByEnv();
    bool hasThinltoCache = false;
    bool ltoActive = false;
    for (std::size_t i = 0; i < extra.size(); ++i)
    {
        const std::string& arg = extra[i];
        if (IsLtoActiveFlag(arg))
        {
            ltoActive = true;
        }
        if (IsThinLtoCacheFlag(arg))
        {
            if (k_NoIncEnv)
            {
                if (arg == "-cache_path_lto" && i + 1 < extra.size())
                {
                    ++i;
                }
                continue;
            }
            hasThinltoCache = true;
            if (arg == "-cache_path_lto" && i + 1 < extra.size())
            {
                arguments.push_back(arg);
                arguments.push_back(extra[++i]);
                continue;
            }
        }
        arguments.push_back(arg);
    }
    if (!k_NoIncEnv && !hasThinltoCache && !responseFile.empty())
    {
        if (!ltoActive)
        {
            for (const auto& obj : objects)
            {
                if (ObjectIsLlvmBitcode(obj))
                {
                    ltoActive = true;
                    break;
                }
            }
        }
        if (ltoActive)
        {
            const Fs::path k_StageDir = responseFile.parent_path();
            const Fs::path k_CacheSlot = k_StageDir.filename() == "staging" ? k_StageDir.parent_path() : k_StageDir;
            if (!k_CacheSlot.empty())
            {
                const Fs::path k_LtoCacheDir = k_CacheSlot / "thinlto-cache";
                std::error_code ec;
                Fs::create_directories(k_LtoCacheDir, ec);
                const auto k_CacheArgs = ThinLtoCacheArguments(HostLinkOs(), k_LtoCacheDir, true);
                arguments.insert(arguments.end(), k_CacheArgs.begin(), k_CacheArgs.end());
            }
        }
    }
#ifdef __linux__
    if (k_Portable)
    {
        const auto k_Clang = NativeTools::Clang();
        if (k_Clang.empty())
        {
            return std::unexpected("missing driver (set AGNI_CLANG to an absolute path)");
        }
        std::vector<std::string> driver{k_Clang.string(),
                                        "--no-default-config",
                                        "--target=" + std::string(k_ResolvedTriple),
                                        "-fuse-ld=lld",
                                        "--ld-path=" + k_Linker.string(),
                                        "-o",
                                        output.string()};
        if (shared)
        {
            driver.emplace_back("-shared");
        }
        // Pass linker flags verbatim. In particular, -Wl, would split embedded
        // commas.
        for (std::size_t i = 1; i < arguments.size(); ++i)
        {
            auto& arg = arguments[i];
            if (i > objects.size() || arg.starts_with('-') ||
                !(arg.ends_with(".o") || arg.ends_with(".a") || arg.ends_with(".bc")))
            {
                driver.emplace_back("-Xlinker");
            }
            driver.push_back(std::move(arg));
        }
        return WithResponseFile(std::move(driver), responseFile, ResponseFileFlavor::Gnu);
    }
#endif
    return WithResponseFile(std::move(arguments), responseFile);
}
} // namespace

} // namespace Agni
