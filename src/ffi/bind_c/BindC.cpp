#include "ffi/bind_c/BindC.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "ffi/bind_c/Options.hpp"
#include "ffi/bind_c/Generator.hpp"
#include "ffi/bind_c/Cache.hpp"
#include "ffi/bind_c/Watchdog.hpp"
#include "ffi/bind_c/CImportCache.hpp"
#include "ffi/bind_c/ClangFallback.hpp"
#include "ffi/bind_c/Libclang.hpp"
#include "ffi/bind_c/Manifest.hpp"
#include "ffi/bind_c/Overlay.hpp"
#include "ffi/CInteropConfig.hpp"
#include "model/Type.hpp"
#include "NativeTools.hpp"
#include "platform/CacheLocation.hpp"
#include "platform/Files.hpp"
#include "support/ToolName.hpp"
#include "syntax/Identifier.hpp"
#include "Target.hpp"

namespace Agni::BindC
{
namespace Fs = std::filesystem;
namespace
{

auto HashField(Hasher& hasher, std::string_view tag, std::string_view value) -> void
{
    hasher.Update(tag);
    hasher.Update(":");
    hasher.Update(std::to_string(value.size()));
    hasher.Update(":");
    hasher.Update(value);
}

auto ResourceDirIdentity(const Fs::path& resourceDir) -> std::string
{
    if (resourceDir.empty())
    {
        return "none";
    }
    Hasher hasher;
    HashField(hasher, "dir", resourceDir.generic_string());
    const Fs::path k_Inc = resourceDir / "include";
    for (const char* name : {"stddef.h", "stdint.h", "limits.h", "stdarg.h", "float.h", "stdbool.h"})
    {
        const Fs::path k_Hdr = k_Inc / name;
        std::error_code ec;
        if (Fs::is_regular_file(k_Hdr, ec))
        {
            const BoundedRead k_Bytes = ReadBounded(k_Hdr, k_HeaderMaxBytes);
            HashField(hasher, name, k_Bytes.m_Status == BoundedRead::Status::Ok ? TextDigest(k_Bytes.m_Text) : "err");
        }
    }
    return hasher.GetHexDigest();
}

auto IsWindowsGnuTarget(const TargetDescription& target) -> bool
{
    if (std::string_view(target.m_Os ? target.m_Os : "") != "windows")
    {
        return false;
    }
    const std::string_view k_Abi(target.m_Abi ? target.m_Abi : "");
    const std::string_view k_Env(target.m_Environment ? target.m_Environment : "");
    return k_Abi == "gnu" || k_Env == "gnu" || k_Env == "ucrt";
}

auto TargetSysrootIncludeDirs(const Fs::path& sysrootCanon, const TargetDescription& target) -> std::vector<Fs::path>
{
    std::vector<Fs::path> dirs;
    std::error_code error;
    const auto k_AddIfDir = [&](const Fs::path& cand)
    {
        if (Fs::is_directory(cand, error))
        {
            const Fs::path k_Canon = CanonicalOrEmpty(cand);
            if (!k_Canon.empty() && std::find(dirs.begin(), dirs.end(), k_Canon) == dirs.end())
            {
                dirs.push_back(k_Canon);
            }
        }
    };
    if (std::string_view(target.m_Os ? target.m_Os : "") == "linux")
    {
        const std::string_view k_Arch(target.m_Arch ? target.m_Arch : "");
        const std::string_view k_Env(target.m_Environment && *target.m_Environment ? target.m_Environment : "gnu");
        std::string multiarch;
        if (k_Arch == "arm64" || k_Arch == "aarch64")
        {
            multiarch = "aarch64-linux-" + std::string(k_Env);
        }
        else if (k_Arch == "x64" || k_Arch == "x86_64")
        {
            multiarch = "x86_64-linux-" + std::string(k_Env);
        }
        if (!multiarch.empty())
        {
            k_AddIfDir(sysrootCanon / "usr" / "include" / multiarch);
        }
    }
    else if (IsWindowsGnuTarget(target))
    {
        const std::string_view k_Arch(target.m_Arch ? target.m_Arch : "");
        if (k_Arch == "arm64" || k_Arch == "aarch64")
        {
            k_AddIfDir(sysrootCanon / "aarch64-w64-mingw32" / "include");
        }
        else if (k_Arch == "x64" || k_Arch == "x86_64")
        {
            k_AddIfDir(sysrootCanon / "x86_64-w64-mingw32" / "include");
        }
    }
    if (Fs::is_directory(sysrootCanon / "usr" / "include", error))
    {
        k_AddIfDir(sysrootCanon / "usr" / "include");
    }
    else
    {
        k_AddIfDir(sysrootCanon / "include");
    }
    return dirs;
}

struct PreparedRequest
{
    const TargetDescription* m_Target = nullptr;
    Fs::path m_BaseCallerDir;
    std::string m_RawHeaderSpec;
    Fs::path m_Header;
    std::optional<Fs::path> m_BuiltinInclude;
    Fs::path m_ResourceDir;
    std::vector<Fs::path> m_SysrootIncludeDirs;
    std::vector<Fs::path> m_Roots;
    std::vector<Fs::path> m_Bound;
    std::vector<Fs::path> m_SystemRoots;
    std::vector<std::string> m_Arguments;
    std::string m_OptDig;
    CImportRequestKeyInput m_KeyInput;
    CImportCachePaths m_CachePaths;
};

auto PrepareRequest(Options& options) -> std::expected<PreparedRequest, std::string>
{
    const TargetDescription* target = FindTarget(options.m_Target);
    if (!target)
    {
        return std::unexpected("unknown target profile (" + std::string(k_ToolName) + " capabilities lists them)");
    }
    if (options.m_Com && std::string_view(target->m_Os) != "windows")
    {
        // COM is Windows-only (H9.3b): the Linux leg binds the same headers without
        // --com.
        return std::unexpected("--com binds Windows COM interfaces: use a windows target profile");
    }
    if (!options.m_ComImplement.empty() && !options.m_Com)
    {
        return std::unexpected("--com-implement needs --com");
    }
    std::error_code error;
    const Fs::path k_BaseCallerDir =
        CanonicalConfinedPath(options.m_CallerDir.empty() ? Fs::current_path(error) : options.m_CallerDir);
    for (const std::string& entry : options.m_EnvIncludes)
    {
        std::string envErr;
        const auto k_Resolved = ResolveInteropPath(k_BaseCallerDir, entry, !options.m_DependencyMode, envErr);
        if (!k_Resolved)
        {
            return std::unexpected(envErr);
        }
        options.m_Includes.push_back(*k_Resolved);
        if (!options.m_Confine.empty())
        {
            options.m_Confine.push_back(*k_Resolved);
        }
    }
    for (const std::string& entry : options.m_EnvSystemIncludes)
    {
        std::string envErr;
        const auto k_Resolved = ResolveInteropPath(k_BaseCallerDir, entry, !options.m_DependencyMode, envErr);
        if (!k_Resolved)
        {
            return std::unexpected(envErr);
        }
        options.m_SystemIncludes.push_back(*k_Resolved);
        if (!options.m_Confine.empty())
        {
            options.m_Confine.push_back(*k_Resolved);
        }
    }
    std::string sysrootSdkDigest;
    if (options.m_Sysroot)
    {
        std::string sysErr;
        const auto k_ValidSys = ValidateSysrootConsistency(*options.m_Sysroot, target->m_Name, target->m_LlvmTriple,
                                                           sysrootSdkDigest, sysErr);
        if (!k_ValidSys)
        {
            return std::unexpected(sysErr);
        }
        options.m_Sysroot = *k_ValidSys;
    }
    if (!options.m_PkgConfigs.empty())
    {
        std::string pkgErr;
        const auto k_PkgCfg =
            ResolvePkgConfigForTarget(options.m_PkgConfigs, !options.m_DependencyMode, options.m_PkgConfigBin, 30000,
                                      target->m_LlvmTriple, options.m_Sysroot, pkgErr);
        if (!k_PkgCfg)
        {
            return std::unexpected(pkgErr);
        }
        for (const std::string& inc : k_PkgCfg->m_IncludeDirs)
        {
            options.m_Includes.emplace_back(inc);
            if (!options.m_Confine.empty())
            {
                options.m_Confine.emplace_back(inc);
            }
        }
        for (const std::string& sysInc : k_PkgCfg->m_SystemIncludes)
        {
            options.m_SystemIncludes.emplace_back(sysInc);
            if (!options.m_Confine.empty())
            {
                options.m_Confine.emplace_back(sysInc);
            }
        }
        for (const std::string& def : k_PkgCfg->m_Defines)
        {
            options.m_Defines.push_back(def);
        }
    }

    const std::string k_RawHeaderSpec =
        options.m_RawHeader.empty() ? options.m_Header.generic_string() : options.m_RawHeader;
    if (options.m_CimportMode)
    {
        std::string hErr;
        const auto k_Spec = ValidateHeaderSpec(k_RawHeaderSpec, hErr);
        if (!k_Spec)
        {
            return std::unexpected(hErr);
        }
        std::vector<Fs::path> searchRoots;
        if (k_Spec->m_IsAngledSystem)
        {
            for (const Fs::path& dir : options.m_SystemIncludes)
            {
                searchRoots.push_back(dir);
            }
            for (const Fs::path& dir : options.m_Includes)
            {
                searchRoots.push_back(dir);
            }
        }
        else
        {
            searchRoots.push_back(k_BaseCallerDir);
            for (const Fs::path& dir : options.m_Includes)
            {
                searchRoots.push_back(dir);
            }
        }
        bool foundHdr = false;
        for (const Fs::path& root : searchRoots)
        {
            const Fs::path k_Cand = CanonicalConfinedPath(root / Fs::path(k_Spec->m_InnerPath));
            if (PathWithinRoot(k_Cand, CanonicalConfinedPath(root)) && Fs::is_regular_file(k_Cand, error))
            {
                options.m_Header = k_Cand;
                foundHdr = true;
                break;
            }
        }
        if (!foundHdr)
        {
            return std::unexpected("--header not found inside declared roots: " + k_RawHeaderSpec);
        }
    }
    if (!Fs::is_regular_file(options.m_Header, error))
    {
        return std::unexpected("--header is not a readable file: " + options.m_Header.string());
    }
    const Fs::path k_Header = CanonicalOrEmpty(options.m_Header);
    std::vector<Fs::path> roots{k_Header.parent_path()};
    std::vector<Fs::path> bound{k_Header.parent_path()};
    std::vector<Fs::path> systemRoots;
    std::optional<Fs::path> builtinInclude;
    Fs::path resourceDir;
    std::vector<Fs::path> sysrootIncludeDirs;
    std::vector<std::string> arguments{
        "--no-default-config", "-x", "c", "-std=c11", "--target=" + std::string(target->m_LlvmTriple), "-nostdinc"};
    if (options.m_ClangBuiltins)
    {
        const auto k_Builtins =
            ClangBuiltinInclude(options.m_ClangFallback || options.m_ForceClangFallback, options.m_ClangBin);
        if (!k_Builtins)
        {
            return std::unexpected("--clang-builtins: no lib/clang/<version>/include with stddef.h "
                                   "beside "
                                   "the configured libclang");
        }
        builtinInclude = CanonicalOrEmpty(*k_Builtins);
        resourceDir = CanonicalOrEmpty(builtinInclude->parent_path());
        if (!resourceDir.empty())
        {
            arguments.emplace_back("-resource-dir");
            arguments.push_back(resourceDir.string());
        }
    }
    for (const Fs::path& include : options.m_Includes)
    {
        if (!Fs::is_directory(include, error))
        {
            return std::unexpected("--include is not a directory: " + include.string());
        }
        const Fs::path k_Root = CanonicalOrEmpty(include);
        roots.push_back(k_Root);
        bound.push_back(k_Root);
        arguments.push_back("-I" + k_Root.string());
    }
    if (builtinInclude)
    {
        // Emit Clang builtin headers BEFORE sysroot/system includes so headers
        // like limits.h / stdint.h #include_next into the target sysroot cleanly.
        roots.push_back(*builtinInclude);
        arguments.emplace_back("-isystem");
        arguments.push_back(builtinInclude->string());
    }
    if (options.m_Sysroot)
    {
        const Fs::path k_Root = CanonicalOrEmpty(*options.m_Sysroot);
        if (k_Root.empty() || !Fs::is_directory(k_Root, error))
        {
            return std::unexpected("--sysroot is not a directory: " + options.m_Sysroot->string());
        }
        roots.push_back(k_Root);
        arguments.push_back("--sysroot=" + k_Root.string());
        sysrootIncludeDirs = TargetSysrootIncludeDirs(k_Root, *target);
        for (const Fs::path& sysDir : sysrootIncludeDirs)
        {
            arguments.emplace_back("-isystem");
            arguments.push_back(sysDir.string());
        }
    }
    for (const Fs::path& include : options.m_SystemIncludes)
    {
        if (!Fs::is_directory(include, error))
        {
            return std::unexpected("--system-include is not a directory: " + include.string());
        }
        const Fs::path k_Root = CanonicalOrEmpty(include);
        roots.push_back(k_Root);
        systemRoots.push_back(k_Root);
        arguments.emplace_back("-isystem");
        arguments.push_back(k_Root.string());
    }
    if (!options.m_Confine.empty())
    {
        std::vector<Fs::path> confine;
        confine.reserve(options.m_Confine.size());
        for (const Fs::path& directory : options.m_Confine)
        {
            confine.push_back(CanonicalOrEmpty(directory));
        }
        const auto k_Confined = [&](const Fs::path& path)
        {
            return !path.empty() && std::any_of(confine.begin(), confine.end(),
                                                [&](const Fs::path& dir)
                                                {
                                                    return !dir.empty() && (path == dir || Under(path, dir));
                                                });
        };
        // The resolved roots clang gets (`bound` = header dir + includes): the
        // inclusion check after the parse holds every opened file to them. Sysroot
        // / builtins: toolchain.
        if (!k_Confined(k_Header))
        {
            return std::unexpected("--header resolves outside the --confine directories (a link "
                                   "swapped in after the manifest check?)");
        }
        for (const Fs::path& root : bound)
        {
            if (!k_Confined(root))
            {
                return std::unexpected("an --include resolves outside the --confine directories");
            }
        }
        for (const Fs::path& root : systemRoots)
        {
            if (!k_Confined(root))
            {
                return std::unexpected("a --system-include resolves outside the --confine directories");
            }
        }
    }
    for (const std::string& define : options.m_Defines)
    {
        arguments.push_back("-D" + define);
    }
    PreparedRequest req{
        target,
        k_BaseCallerDir,
        k_RawHeaderSpec,
        k_Header,
        std::move(builtinInclude),
        std::move(resourceDir),
        std::move(sysrootIncludeDirs),
        std::move(roots),
        std::move(bound),
        std::move(systemRoots),
        std::move(arguments),
        OptionsDigest(options),
        {},
        {},
    };
    if (!options.m_CacheDir.empty())
    {
        const Fs::path k_LibclangFile = LibclangPath();
        const bool k_UseLibclang =
            !options.m_ForceClangFallback && !k_LibclangFile.empty() && Fs::is_regular_file(k_LibclangFile, error);
        std::string toolDig;
        if (k_UseLibclang)
        {
            toolDig = LibclangDigest();
        }
        else if (options.m_ClangFallback || options.m_ForceClangFallback)
        {
            toolDig = FallbackDetail::DigestToolFile(Fs::path(FallbackDetail::FindClangExecutable(options.m_ClangBin)));
        }
        else
        {
            toolDig = "?";
        }
        Hasher rootsHasher;
        HashField(rootsHasher, "target", target->m_Name ? target->m_Name : "");
        HashField(rootsHasher, "triple", target->m_LlvmTriple ? target->m_LlvmTriple : "");
        HashField(rootsHasher, "layout", target->m_LlvmDatalayout ? target->m_LlvmDatalayout : "");
        HashField(rootsHasher, "abi", target->m_Abi ? target->m_Abi : "");
        HashField(rootsHasher, "env", target->m_Environment ? target->m_Environment : "");
        HashField(rootsHasher, "res", ResourceDirIdentity(req.m_ResourceDir));
        for (const Fs::path& sysDir : req.m_SysrootIncludeDirs)
        {
            HashField(rootsHasher, "sysroot-inc", sysDir.generic_string());
        }
        for (const Fs::path& r : req.m_SystemRoots)
        {
            HashField(rootsHasher, "sys-inc", r.generic_string());
        }
        for (const Fs::path& r : req.m_Roots)
        {
            HashField(rootsHasher, "root", r.generic_string());
        }
        if (!sysrootSdkDigest.empty())
        {
            HashField(rootsHasher, "sdk", sysrootSdkDigest);
        }
        req.m_KeyInput = CImportRequestKeyInput{
            target->m_LlvmTriple,
            k_RawHeaderSpec,
            k_BaseCallerDir.generic_string(),
            req.m_OptDig,
            rootsHasher.GetHexDigest(),
            options.m_OverlayDigest,
            toolDig,
        };
        req.m_CachePaths = BuildCImportCachePaths(options.m_CacheDir, options.m_Target, req.m_KeyInput);
    }
    return req;
}

auto Generate(Options options, const Overlay* overlay) -> std::expected<int, std::string>
{
    auto reqOpt = PrepareRequest(options);
    if (!reqOpt)
    {
        return std::unexpected(std::move(reqOpt.error()));
    }
    const PreparedRequest& req = *reqOpt;
    const TargetDescription* target = req.m_Target;
    const Fs::path& header = req.m_Header;
    const std::vector<Fs::path>& roots = req.m_Roots;
    const std::vector<Fs::path>& bound = req.m_Bound;
    const std::vector<std::string>& arguments = req.m_Arguments;
    const std::string& optDig = req.m_OptDig;
    std::error_code error;
    Fs::path out;
    Fs::path manifestFile;
    std::string requestKeyOverride;
    if (!options.m_CacheDir.empty())
    {
        if (const auto k_Hit =
                ProbeCImportCache(req.m_CachePaths, req.m_KeyInput, options.m_Target, options.m_Module, roots))
        {
            ReportSkips(k_Hit->m_Manifest.m_Skipped);
            std::cout << "bind-c: " << req.m_CachePaths.m_CxPath.filename().string() << " is up to date\n";
            return 0;
        }
        Fs::create_directories(options.m_CacheDir, error);
        if (error)
        {
            return std::unexpected("cannot create --cache-dir " + options.m_CacheDir.string());
        }
        out = CanonicalConfinedPath(req.m_CachePaths.m_CxPath);
        manifestFile = CanonicalConfinedPath(req.m_CachePaths.m_ManifestPath);
        requestKeyOverride = req.m_CachePaths.m_RequestKey;
    }
    else
    {
        out = Fs::absolute(options.m_Out, error);
        if (error || CanonicalOrEmpty(out) == header || Fs::is_directory(out, error))
        {
            return std::unexpected("--out must name a new or existing file other than the header");
        }
        manifestFile = ManifestPath(out);
        // R6a.9c cache: the manifest beside an existing output names every header
        // the last run opened; same bytes + same options + same libclang -> nothing
        // to do, libclang not loaded.
        if (Fs::exists(out, error) && Fs::exists(manifestFile, error))
        {
            std::string why;
            if (const auto k_Old = ReadManifest(manifestFile, why))
            {
                if (UpToDate(*k_Old, options, roots, out))
                {
                    ReportSkips(k_Old->m_Skipped);
                    std::cout << "bind-c: " << out.filename().string() << " is up to date\n";
                    return 0;
                }
            }
            else
            {
                std::cerr << "warning: bind-c: ignoring " << manifestFile.filename().string() << ": " << why << "\n";
            }
        }
    }

    std::string loadError;
    if (!options.m_ForceClangFallback)
    {
        if (std::string compatError = CheckLibclangBindingCompatible(LibclangPath()); !compatError.empty())
        {
            return std::unexpected(std::move(compatError));
        }
    }
    const LibClang* clang = options.m_ForceClangFallback ? nullptr : Libclang(loadError);
    if (!clang)
    {
        if (options.m_ClangFallback || options.m_ForceClangFallback)
        {
            FallbackDetail::FallbackOptions fb;
            fb.m_Header = header;
            fb.m_HeaderLabel = options.m_Header.filename().string();
            fb.m_Module = options.m_Module;
            fb.m_TargetProfile = options.m_Target;
            fb.m_BoundRoots = bound;
            fb.m_AllRoots = roots;
            for (const Fs::path& dir : options.m_Includes)
            {
                fb.m_IncludeDirs.push_back(CanonicalOrEmpty(dir));
            }
            if (req.m_BuiltinInclude)
            {
                fb.m_SystemIncludes.push_back(*req.m_BuiltinInclude);
            }
            else if (options.m_ClangBuiltins)
            {
                if (const auto k_Builtins = ClangBuiltinInclude(true, options.m_ClangBin))
                {
                    fb.m_SystemIncludes.push_back(CanonicalOrEmpty(*k_Builtins));
                }
            }
            if (IsWindowsGnuTarget(*target))
            {
                for (const Fs::path& sysDir : req.m_SysrootIncludeDirs)
                {
                    if (std::find(fb.m_SystemIncludes.begin(), fb.m_SystemIncludes.end(), sysDir) ==
                        fb.m_SystemIncludes.end())
                    {
                        fb.m_SystemIncludes.push_back(sysDir);
                    }
                }
            }
            for (const Fs::path& dir : options.m_SystemIncludes)
            {
                fb.m_SystemIncludes.push_back(CanonicalOrEmpty(dir));
            }
            fb.m_Sysroot = options.m_Sysroot;
            fb.m_Defines = options.m_Defines;
            fb.m_StripPrefix = options.m_StripPrefix;
            fb.m_DylibTable = options.m_DylibTable;
            fb.m_StringMacros = options.m_StringMacros;
            fb.m_TimeoutSeconds = options.m_TimeoutSeconds;
            fb.m_ExplicitClangBin = options.m_ClangBin;
            fb.m_RequestKeyOverride = requestKeyOverride;
            fb.m_OptionsDigest = optDig;
            fb.m_CacheMode = !options.m_CacheDir.empty();
            fb.m_ExplicitConfine = !options.m_Confine.empty();
            fb.m_UseClangBuiltins = options.m_ClangBuiltins;

            FallbackDetail::FallbackTranslator translator(fb, *target);
            auto fbRes = translator.Run();
            if (!fbRes)
            {
                return std::unexpected(std::move(fbRes.error()));
            }
            std::ofstream cxOut(out, std::ios::binary);
            cxOut << fbRes->m_CxText;
            cxOut.close();
            if (!cxOut)
            {
                return std::unexpected("cannot write " + out.string());
            }
            std::ofstream manOut(manifestFile, std::ios::binary);
            manOut << fbRes->m_ManifestText;
            manOut.close();
            if (!manOut)
            {
                return std::unexpected("cannot write " + manifestFile.string());
            }
            ReportSkips(fbRes->m_Skips);
            return 0;
        }
        return std::unexpected(loadError);
    }
    std::vector<const char*> argv;
    argv.reserve(arguments.size());
    for (const std::string& argument : arguments)
    {
        argv.push_back(argument.c_str());
    }
    const std::string k_HeaderText = header.string();
    std::optional<Watchdog> watchdog(std::in_place, options.m_TimeoutSeconds);
    CXIndex index = clang->m_ClangCreateIndex(0, 0);
    CXTranslationUnit unit = nullptr;
    const int k_Code = clang->m_ClangParseTranslationUnit2(
        index, k_HeaderText.c_str(), argv.data(), static_cast<int>(argv.size()), nullptr, 0,
        k_CxTranslationUnitSkipFunctionBodies | k_CxTranslationUnitDetailedPreprocessingRecord |
            k_CxTranslationUnitIncludeAttributedTypes,
        &unit);
    struct Cleanup
    {
        const LibClang* m_Clang;
        CXIndex m_Index;
        CXTranslationUnit m_Unit;
        ~Cleanup()
        {
            if (m_Unit)
            {
                m_Clang->m_ClangDisposeTranslationUnit(m_Unit);
            }
            m_Clang->m_ClangDisposeIndex(m_Index);
        }
    };
    const Cleanup k_Cleanup{clang, index, unit};
    if (k_Code != 0 || !unit)
    {
        return std::unexpected("libclang could not parse " + k_HeaderText);
    }

    // D985: every file the header opened must lie under a declared root.
    struct Inclusions
    {
        const LibClang* m_Clang;
        const std::vector<Fs::path>* m_Roots;
        std::vector<std::string> m_Outside;
        std::set<std::pair<size_t, std::string>> m_Inside; // (root index, relative path)
    } inclusions{clang, &roots, {}, {}};
    clang->m_ClangGetInclusions(
        unit,
        [](CXFile file, CXSourceLocation*, unsigned, CXClientData data)
        {
            auto& state = *static_cast<Inclusions*>(data);
            const std::string k_Name = Text(*state.m_Clang, state.m_Clang->m_ClangGetFileName(file));
            const Fs::path k_Path = CanonicalOrEmpty(k_Name);
            for (size_t i = 0; i < state.m_Roots->size(); ++i)
            {
                const Fs::path& root = (*state.m_Roots)[i];
                if (!k_Path.empty() && Under(k_Path, root))
                {
                    state.m_Inside.emplace(i, k_Path.lexically_relative(root).generic_string());
                    return;
                }
            }
            state.m_Outside.push_back(k_Name);
        },
        &inclusions);
    if (!inclusions.m_Outside.empty())
    {
        std::string message = "header opens a file outside the declared include roots: ";
        message += inclusions.m_Outside.front();
        return std::unexpected(std::move(message));
    }

    std::vector<std::string> errors;
    const unsigned k_Diagnostics = clang->m_ClangGetNumDiagnostics(unit);
    for (unsigned i = 0; i < k_Diagnostics; ++i)
    {
        CXDiagnostic diagnostic = clang->m_ClangGetDiagnostic(unit, i);
        if (clang->m_ClangGetDiagnosticSeverity(diagnostic) >= k_CxDiagnosticError)
        {
            errors.push_back(Text(*clang, clang->m_ClangFormatDiagnostic(diagnostic, 0x3)));
        }
        clang->m_ClangDisposeDiagnostic(diagnostic);
    }
    if (!errors.empty())
    {
        for (const std::string& line : errors)
        {
            std::cerr << line << "\n";
        }
        return std::unexpected("the header has C errors; nothing written");
    }

    std::map<std::string, std::vector<std::string>> implement;
    for (const std::string& spec : options.m_ComImplement)
    {
        const size_t k_Colon = spec.find(':');
        std::vector<std::string>& bases = implement[spec.substr(0, k_Colon)];
        for (size_t at = k_Colon; at != std::string::npos && at < spec.size();)
        {
            const size_t k_Comma = std::min(spec.find(',', at + 1), spec.size());
            bases.push_back(spec.substr(at + 1, k_Comma - at - 1));
            at = k_Comma;
        }
    }
    Generator generator(*clang, *target, bound, overlay, options.m_Com, std::move(implement), options.m_StripPrefix,
                        options.m_DylibTable);
    if (options.m_Com)
    {
        for (const auto& [k_Root, k_Relative] : inclusions.m_Inside)
        {
            const BoundedRead k_Bytes = ReadBounded(roots[k_Root] / k_Relative, k_HeaderMaxBytes);
            if (k_Bytes.m_Status == BoundedRead::Status::Ok)
            {
                generator.ScanMidlText(k_Bytes.m_Text);
            }
        }
    }
    generator.Collect(unit);
    if (!generator.Error().empty())
    {
        return std::unexpected(generator.Error());
    }
    EvaluateMacros(*clang, index, header, arguments, generator, options.m_StringMacros);
    if (!generator.Conflicts().empty())
    {
        for (const std::string& line : generator.Conflicts())
        {
            std::cerr << line << "\n";
        }
        return std::unexpected("the overlay contradicts the header's annotations; nothing written");
    }
    if (!generator.Collisions().empty())
    {
        for (const std::string& line : generator.Collisions())
        {
            std::cerr << line << "\n";
        }
        return std::unexpected("Agni name collisions; nothing written");
    }
    const std::string k_Output = generator.Render(options.m_Module, options.m_Header.filename().string());
    watchdog.reset();
    // The include closure with digests (cache inputs); a path the manifest cannot
    // carry safely (non-ASCII, `:`) only disables caching for this output.
    std::vector<ManifestInput> inputs;
    std::vector<ManifestLookup> lookups;
    bool lookupsComplete = true;
    bool cacheable = true;
    for (const auto& [k_Root, k_Relative] : inclusions.m_Inside)
    {
        const BoundedRead k_Bytes = ReadBounded(roots[k_Root] / k_Relative, k_HeaderMaxBytes);
        if (k_Bytes.m_Status != BoundedRead::Status::Ok || !SafeRelativePath(k_Relative))
        {
            cacheable = false;
            lookupsComplete = false;
            continue;
        }
        if (!CollectHeaderLookups(k_Bytes.m_Text, k_Root, k_Relative, roots, lookups))
        {
            lookupsComplete = false;
        }
        inputs.push_back({k_Root, k_Relative, TextDigest(k_Bytes.m_Text)});
    }
    if (!lookupsComplete)
    {
        cacheable = false;
    }
    std::ofstream file(out, std::ios::binary);
    file << k_Output;
    file.close();
    if (!file)
    {
        return std::unexpected("cannot write " + out.string());
    }
    std::ostringstream manifest;
    manifest << "# Generated by " << k_ToolName << " bind-c. Do not edit.\n"
             << "schema_version = " << k_ManifestSchemaVersion << "\n"
             << "generator = " << k_GeneratorVersion << "\n"
             << "target = " << TomlQuote(options.m_Target) << "\n"
             << "triple = " << TomlQuote(target->m_LlvmTriple) << "\n"
             << "module = " << TomlQuote(options.m_Module) << "\n"
             << "clang = " << TomlQuote(Text(*clang, clang->m_ClangGetClangVersion())) << "\n"
             << "key = "
             << TomlQuote(!cacheable
                              ? std::string(64, '0')
                              : (!requestKeyOverride.empty() ? requestKeyOverride : CacheKey(options, roots, inputs)))
             << "\n"
             << "options = " << TomlQuote(OptionsDigest(options)) << "\n"
             << "output = " << TomlQuote(TextDigest(k_Output)) << "\n";
    const std::string k_LookupsToml = FormatManifestLookups(lookups, lookupsComplete, roots.size());
    std::string lookupsHeader;
    std::string lookupsTables;
    if (!k_LookupsToml.empty())
    {
        const size_t k_Nl = k_LookupsToml.find('\n');
        lookupsHeader = k_LookupsToml.substr(0, k_Nl + 1);
        lookupsTables = k_LookupsToml.substr(k_Nl + 1);
    }
    manifest << lookupsHeader;
    for (const ManifestInput& input : inputs)
    {
        manifest << "\n[[input]]\nroot = " << input.m_Root << "\npath = " << TomlQuote(input.m_Path)
                 << "\ndigest = " << TomlQuote(input.m_Digest) << "\n";
    }
    manifest << lookupsTables;
    for (const std::string& item : generator.ManifestItems())
    {
        manifest << item;
    }
    for (const ManifestSkip& skip : generator.Skips())
    {
        manifest << "\n[[skipped]]\nkind = " << TomlQuote(skip.m_Kind) << "\nname = " << TomlQuote(skip.m_Name)
                 << "\nreason = " << TomlQuote(skip.m_Reason) << "\n";
    }
    std::ofstream manifestOut(manifestFile, std::ios::binary);
    manifestOut << manifest.str();
    manifestOut.close();
    if (!manifestOut)
    {
        return std::unexpected("cannot write " + manifestFile.string());
    }
    ReportSkips(generator.Skips());
    return 0;
}
} // namespace

auto OptionsDigest(const std::vector<std::string>& arguments, std::string& error) -> std::optional<std::string>
{
    std::vector<char*> argv;
    std::vector<std::string> copy = arguments;
    argv.reserve(copy.size());
    for (std::string& argument : copy)
    {
        argv.push_back(argument.data());
    }
    auto options = ParseOptions(static_cast<int>(argv.size()), argv.data());
    if (!options)
    {
        error = std::move(options.error());
        return std::nullopt;
    }
    if (options->m_Overlay)
    {
        const BoundedRead k_Bytes = ReadBounded(*options->m_Overlay, k_OverlayMaxBytes);
        if (k_Bytes.m_Status != BoundedRead::Status::Ok)
        {
            error = "--overlay is unreadable or too large";
            return std::nullopt;
        }
        options->m_OverlayDigest = TextDigest(k_Bytes.m_Text);
    }
    return OptionsDigest(*options);
}

auto ResolveCImportRequest(const std::vector<std::string>& arguments, std::string& error)
    -> std::optional<CImportResolvedRequest>
{
    std::vector<char*> argv;
    std::vector<std::string> copy = arguments;
    argv.reserve(copy.size());
    for (std::string& argument : copy)
    {
        argv.push_back(argument.data());
    }
    auto options = ParseOptions(static_cast<int>(argv.size()), argv.data());
    if (!options)
    {
        error = std::move(options.error());
        return std::nullopt;
    }
    if (options->m_Overlay)
    {
        const BoundedRead k_Bytes = ReadBounded(*options->m_Overlay, k_OverlayMaxBytes);
        if (k_Bytes.m_Status != BoundedRead::Status::Ok)
        {
            error = "--overlay is unreadable or too large";
            return std::nullopt;
        }
        options->m_OverlayDigest = TextDigest(k_Bytes.m_Text);
    }
    auto req = PrepareRequest(*options);
    if (!req)
    {
        error = std::move(req.error());
        return std::nullopt;
    }
    if (options->m_CacheDir.empty())
    {
        error = "--cache-dir is required for resolve_c_import_request";
        return std::nullopt;
    }
    return CImportResolvedRequest{
        std::move(req->m_CachePaths),
        std::move(req->m_KeyInput),
        std::move(req->m_Roots),
        options->m_Target,
        options->m_Module,
    };
}

auto RunBindC(int argc, char** argv) -> int
{
    if (argc == 2 && (std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h"))
    {
        Usage(std::cout);
        return 0;
    }
    auto options = ParseOptions(argc, argv);
    if (!options)
    {
        std::cerr << "error: bind-c: " << options.error() << "\n";
        Usage(std::cerr);
        return 2;
    }
    std::optional<Overlay> overlay;
    if (options->m_Overlay)
    {
        const BoundedRead k_OverlayBytes = ReadBounded(*options->m_Overlay, k_OverlayMaxBytes);
        if (k_OverlayBytes.m_Status == BoundedRead::Status::TooLarge)
        {
            std::cerr << "error: bind-c: --overlay: overlay exceeds 8 MiB\n";
            return 1;
        }
        if (k_OverlayBytes.m_Status != BoundedRead::Status::Ok)
        {
            std::cerr << "error: bind-c: --overlay: cannot read overlay " << options->m_Overlay->string() << "\n";
            return 1;
        }
        std::string error;
        overlay = ParseOverlay(k_OverlayBytes.m_Text, error);
        if (!overlay)
        {
            std::cerr << "error: bind-c: --overlay: " << error << "\n";
            return 1;
        }
        options->m_OverlayDigest = TextDigest(k_OverlayBytes.m_Text);
    }
    auto result = Generate(std::move(*options), overlay ? &*overlay : nullptr);
    if (!result)
    {
        std::cerr << "error: bind-c: " << result.error() << "\n";
        return 1;
    }
    return *result;
}
} // namespace Agni::BindC
