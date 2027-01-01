#include "cli/CInterop.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "cli/CompilerInputs.hpp"
#include "cli/ManifestBindings.hpp"
#include "ffi/bind_c/BindC.hpp"
#include "ffi/bind_c/CImportCache.hpp"
#include "ffi/bind_c/Manifest.hpp"
#include "ffi/CInteropConfig.hpp"
#include "model/Module.hpp"
#include "package/CImports.hpp"
#include "package/CInputs.hpp"
#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "package/SourceWalk.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "support/ToolName.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "syntax/Token.hpp"
#include "Target.hpp"

namespace Agni::Cli
{
namespace
{
namespace Cp = Agni::Project;
namespace Fs = std::filesystem;

// G0.3 Phase 2A: [c-interop], vendor-stage auto-discovery, source pre-scan
// (`import c` /
// `@import_c`),
// `.agni/cimport/` caching, and linker flags.
struct ScannedCImportSite
{
    std::string m_HeaderSpec;
    std::string m_Alias;
    Fs::path m_CallerDir;
};

auto ValidIdentifierChar(char c, bool first) -> bool
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (!first && c >= '0' && c <= '9');
}

// G0.3 Phase 2B: scan `.agni` sources via compiler lexer + decl-only parser +
// `SelectTarget` so comments, escapes, multiline syntax, reserved-keyword
// checks, and
// `@target`/`@build` conditions match the compiler without staging/rewriting
// files on disk.
void ScanCImports(const Fs::path& cxFile, std::string_view text, const Agni::BuildConfig& buildCfg,
                  std::vector<ScannedCImportSite>& outSites)
{
    if (text.find("import") == std::string_view::npos && text.find("@import_c") == std::string_view::npos)
    {
        return;
    }
    Agni::Source src{cxFile.generic_string(), std::string(text), {}};
    std::vector<Agni::Token> tokens;
    Agni::Module mod;
    std::vector<Agni::Span> inactive;
    if (!Agni::TryLex(src, tokens) || !Agni::TryParseDeclOnly(src, tokens, mod) ||
        !Agni::TrySelectTarget(src, mod, buildCfg, inactive))
    {
        return;
    }
    const Fs::path k_CallerDir = cxFile.parent_path();
    for (const auto& imp : mod.m_Imports)
    {
        if (!imp.m_CHeader.empty())
        {
            outSites.push_back({imp.m_CHeader, imp.m_Alias, k_CallerDir});
        }
    }
}

auto DiscoverVendorStageIncludes(const Fs::path& pkgRoot, const Fs::path& exeDir) -> std::vector<Fs::path>
{
    std::vector<Fs::path> stageRoots;
    std::error_code ec;
    const auto k_PushStage = [&](const Fs::path& p)
    {
        if (p.empty() || Fs::is_symlink(p, ec) || !Fs::is_directory(p, ec))
        {
            return;
        }
        const Fs::path k_Canon = Agni::BindC::CanonicalConfinedPath(p);
        if (!k_Canon.empty() && std::find(stageRoots.begin(), stageRoots.end(), k_Canon) == stageRoots.end())
        {
            stageRoots.push_back(k_Canon);
        }
    };
    k_PushStage(pkgRoot / "vendor-stage");
    if (!exeDir.empty())
    {
        k_PushStage(exeDir / "vendor-stage");
        k_PushStage(exeDir.parent_path() / "lib" / "agni" / "vendor");
    }
    if (const auto k_EnvStage = Agni::TryAgniEnv("VENDOR_STAGE"); k_EnvStage && *k_EnvStage && !(*k_EnvStage)->empty())
    {
        k_PushStage(Fs::path(**k_EnvStage));
    }
    std::vector<Fs::path> result;
    for (const Fs::path& stage : stageRoots)
    {
        std::vector<Fs::path> libDirs;
        for (Fs::directory_iterator it(stage, ec), end; !ec && it != end; it.increment(ec))
        {
            if (it->is_symlink(ec) || !it->is_directory(ec))
            {
                continue;
            }
            const Fs::path k_Inc = it->path() / "include";
            if (Fs::is_symlink(k_Inc, ec) || !Fs::is_directory(k_Inc, ec))
            {
                continue;
            }
            const Fs::path k_CanonInc = Agni::BindC::CanonicalConfinedPath(k_Inc);
            if (!k_CanonInc.empty() && Agni::BindC::PathWithinRoot(k_CanonInc, stage))
            {
                libDirs.push_back(k_CanonInc);
            }
        }
        std::sort(libDirs.begin(), libDirs.end());
        for (Fs::path& inc : libDirs)
        {
            if (std::find(result.begin(), result.end(), inc) == result.end())
            {
                result.push_back(std::move(inc));
            }
        }
    }
    return result;
}

auto CollectPkgCSourceIncludeDirs(const Cp::Package& pkg) -> std::expected<std::vector<Fs::path>, Cp::Error>
{
    std::vector<Fs::path> out;
    std::error_code ec;
    const Fs::path k_CanonPkg = Agni::BindC::CanonicalConfinedPath(pkg.m_Root);
    const auto k_PushUnique = [&](const Fs::path& dir)
    {
        const Fs::path k_Canon = Agni::BindC::CanonicalConfinedPath(dir);
        if (!k_Canon.empty() && Fs::is_directory(k_Canon, ec) &&
            std::find(out.begin(), out.end(), k_Canon) == out.end())
        {
            out.push_back(k_Canon);
        }
    };
    for (const auto& [k_UnusedName, k_Cs] : pkg.m_CSources)
    {
        (void)k_UnusedName;
        if (!k_Cs.m_Path.empty())
        {
            if (const auto k_Ok = Agni::TryRequireNoLinks(pkg.m_Root, k_Cs.m_Path, "c-source path"); !k_Ok)
            {
                return std::unexpected(Cp::Error("PKG0002", k_Ok.error()));
            }
        }
        const Fs::path k_Base = k_Cs.m_Path.empty() ? pkg.m_Root : (pkg.m_Root / k_Cs.m_Path);
        const Fs::path k_CanonBase = Agni::BindC::CanonicalConfinedPath(k_Base);
        if (!Agni::BindC::PathWithinRoot(k_CanonBase, k_CanonPkg))
        {
            continue;
        }
        for (const auto& inc : k_Cs.m_Includes)
        {
            if (const auto k_Ok = Agni::TryRequireNoLinks(k_CanonBase, inc, "c-source include"); !k_Ok)
            {
                return std::unexpected(Cp::Error("PKG0002", k_Ok.error()));
            }
            const Fs::path k_Cand = Agni::BindC::CanonicalConfinedPath(k_CanonBase / inc);
            if (Agni::BindC::PathWithinRoot(k_Cand, k_CanonBase))
            {
                k_PushUnique(k_Cand);
            }
        }
        for (const auto& hdr : k_Cs.m_Headers)
        {
            if (const auto k_Ok = Agni::TryRequireNoLinks(k_CanonBase, hdr, "c-source header"); !k_Ok)
            {
                return std::unexpected(Cp::Error("PKG0002", k_Ok.error()));
            }
            const Fs::path k_Cand = Agni::BindC::CanonicalConfinedPath(k_CanonBase / hdr);
            if (Agni::BindC::PathWithinRoot(k_Cand, k_CanonBase) && Fs::is_regular_file(k_Cand, ec))
            {
                k_PushUnique(k_Cand.parent_path());
            }
        }
    }
    return out;
}

auto MergeCInteropConfig(const Cp::CInteropConfig& base, const Cp::CInteropConfig* over, bool overrideLists)
    -> Cp::CInteropConfig
{
    Cp::CInteropConfig out = base;
    if (!over)
    {
        return out;
    }
    const auto k_AppendUnique = [](std::vector<std::string>& dst, const std::vector<std::string>& src)
    {
        for (const auto& item : src)
        {
            if (std::find(dst.begin(), dst.end(), item) == dst.end())
            {
                dst.push_back(item);
            }
        }
    };
    k_AppendUnique(out.m_IncludeDirs, over->m_IncludeDirs);
    k_AppendUnique(out.m_SystemIncludes, over->m_SystemIncludes);
    k_AppendUnique(out.m_Defines, over->m_Defines);
    k_AppendUnique(out.m_LibraryDirs, over->m_LibraryDirs);
    if (!over->m_Libs.empty())
    {
        if (overrideLists)
        {
            out.m_Libs = over->m_Libs;
        }
        else
        {
            k_AppendUnique(out.m_Libs, over->m_Libs);
        }
    }
    if (!over->m_PkgConfig.empty())
    {
        if (overrideLists)
        {
            out.m_PkgConfig = over->m_PkgConfig;
        }
        else
        {
            k_AppendUnique(out.m_PkgConfig, over->m_PkgConfig);
        }
    }
    for (const auto& [k_Ak, k_Hv] : over->m_Headers)
    {
        out.m_Headers[k_Ak] = k_Hv;
    }
    if (!over->m_Header.empty())
    {
        out.m_Header = over->m_Header;
    }
    if (!over->m_Module.empty())
    {
        out.m_Module = over->m_Module;
    }
    if (!over->m_Overlay.empty())
    {
        out.m_Overlay = over->m_Overlay;
    }
    if (over->m_ClangBuiltins.has_value())
    {
        out.m_ClangBuiltins = over->m_ClangBuiltins;
    }
    if (!over->m_StripPrefix.empty())
    {
        out.m_StripPrefix = over->m_StripPrefix;
    }
    if (!over->m_DylibTable.empty())
    {
        out.m_DylibTable = over->m_DylibTable;
    }
    return out;
}

auto CInteropLockRow(const std::string& lockName, const Fs::path& pkgRoot, const Agni::TargetDescription& target,
                     const std::vector<Fs::path>& roots, const Agni::BindC::Manifest& manifest, const Fs::path& cxPath)
    -> std::expected<Cp::CImportLock, Cp::Error>
{
    std::string recorded;
    std::set<std::string> seen;
    const auto k_Append = [](std::string& into, const std::string& spelled, std::string_view digest)
    {
        into += std::to_string(spelled.size());
        into += ':';
        into += spelled;
        into += '=';
        into += digest;
        into += '\n';
    };
    for (const auto& input : manifest.m_Inputs)
    {
        if (input.m_Root >= roots.size())
        {
            continue;
        }
        const Fs::path k_File = roots[input.m_Root] / input.m_Path;
        const Fs::path k_Relative = k_File.lexically_relative(pkgRoot);
        if (k_Relative.empty() || *k_Relative.begin() == "..")
        {
            continue;
        }
        const std::string k_Spelled = k_Relative.generic_string();
        if (!seen.insert(k_Spelled).second)
        {
            continue;
        }
        k_Append(recorded, k_Spelled, input.m_Digest);
    }
    const auto k_Bytes = Agni::ReadBounded(cxPath, Agni::BindC::k_ManifestMaxBytes);
    if (k_Bytes.m_Status != Agni::BoundedRead::Status::Ok)
    {
        return std::unexpected(
            Cp::Error("PKG0001", "[c-interop] cached module unreadable or too large: " + cxPath.string()));
    }
    return Cp::CImportLock{
        lockName, target.m_Name, Agni::HashHex(recorded), Agni::BindC::TextDigest(k_Bytes.m_Text), manifest.m_Generator,
        "",
    };
}

auto SanitizePkgIdForDir(std::string_view id) -> std::string
{
    std::string out;
    out.reserve(id.size());
    for (const char k_C : id)
    {
        out.push_back(ValidIdentifierChar(k_C, false) || k_C == '-' ? k_C : '_');
    }
    return out;
}

// Moving CInteropConfig allocates on MSVC.
// NOLINTNEXTLINE(bugprone-exception-escape)
struct BindingJob
{
    std::string m_Alias;
    std::string m_Module;
    std::string m_HeaderSpec;
    Fs::path m_CallerDir;
    Fs::path m_ResolvedHeader;
    Cp::CInteropConfig m_Cfg;
    std::vector<Fs::path> m_IncDirs;
    std::vector<Fs::path> m_SysDirs;
    std::vector<Fs::path> m_IncConfine;
    std::optional<Fs::path> m_Overlay;
    std::string m_LockName;
};

struct BindingPaths
{
    std::vector<Fs::path> m_Confined, m_Includes, m_System, m_Libraries;
    std::optional<Fs::path> m_Overlay;
};

struct PackageBindings
{
    const CInteropRequest& m_Request;
    const std::string& m_PkgId;
    const Cp::Package& m_Pkg;
    bool m_IsRoot;
    const std::vector<Fs::path>& m_VendorStageDirs;
    const std::string& m_StateDir;
    const Fs::path& m_CacheDir;
    CInteropPrepared& m_Out;

    [[nodiscard]]
    auto Prepare(const std::vector<Fs::path>& rootCsIncludeDirs) const -> std::expected<void, Cp::Error>;
    [[nodiscard]]
    auto Scan() const -> std::expected<std::vector<ScannedCImportSite>, Cp::Error>;
    [[nodiscard]]
    auto ResolvePaths(const Cp::CInteropConfig& cfg) const -> std::expected<BindingPaths, Cp::Error>;
    [[nodiscard]]
    auto ResolveLinks(const Cp::CInteropConfig& cfg, const std::vector<Fs::path>& resolvedLibDirs) const
        -> std::expected<void, Cp::Error>;
    [[nodiscard]]
    auto Arguments(const BindingJob& job, const Cp::CImport& synth, const std::vector<Fs::path>& pkgCsIncludeDirs) const
        -> std::vector<std::string>;
    [[nodiscard]]
    auto Bind(const BindingJob& job, const std::vector<Fs::path>& pkgCsIncludeDirs) const
        -> std::expected<void, Cp::Error>;
};

auto PackageBindings::Scan() const -> std::expected<std::vector<ScannedCImportSite>, Cp::Error>
{
    const auto& target = m_Request.m_Target;
    const auto& profileChain = m_Request.m_ProfileChain;
    const auto& featureSets = m_Request.m_FeatureSets;
    // Scan `.agni` sources of this package (plus pkg.entry if outside source_root
    // and tests/*.agni on root) using Lex, ParseDeclOnly and SelectTarget.
    Agni::BuildConfig pkgBuildCfg;
    pkgBuildCfg.m_Target = &target;
    pkgBuildCfg.m_Profiles = profileChain.empty() ? std::vector<std::string>{"dev"} : profileChain;
    pkgBuildCfg.m_FeaturesDeclared = true;
    pkgBuildCfg.m_TestBuild = m_IsRoot && m_Request.m_TestCommand;
    for (const auto& [k_Fname, k_UnusedDeps] : m_Pkg.m_Features)
    {
        (void)k_UnusedDeps;
        pkgBuildCfg.m_DeclaredFeatures.push_back(k_Fname);
    }
    if (const auto k_Fit = featureSets.find(m_PkgId); k_Fit != featureSets.end())
    {
        pkgBuildCfg.m_Features.assign(k_Fit->second.begin(), k_Fit->second.end());
    }

    std::vector<ScannedCImportSite> scannedSites;
    std::set<Fs::path> scannedPaths;
    const auto k_ScanFile = [&](const Fs::path& cxFile, const Agni::BuildConfig& cfg)
    {
        std::error_code cec;
        const Fs::path k_Norm = Fs::weakly_canonical(cxFile, cec);
        const Fs::path& key = k_Norm.empty() ? cxFile : k_Norm;
        if (!scannedPaths.insert(key).second)
        {
            return;
        }
        const auto k_Read = Agni::ReadBounded(cxFile, size_t{16} * 1024 * 1024);
        if (k_Read.m_Status != Agni::BoundedRead::Status::Ok)
        {
            return;
        }
        ScanCImports(cxFile, k_Read.m_Text, cfg, scannedSites);
    };
    std::error_code dirEc;
    if (!m_Pkg.m_SourceRoot.empty() && Fs::is_directory(m_Pkg.m_SourceRoot, dirEc))
    {
        const auto k_Sources = Cp::TryModuleSources(m_Pkg);
        if (!k_Sources)
        {
            return std::unexpected(k_Sources.error());
        }
        for (const auto& srcFile : *k_Sources)
        {
            k_ScanFile(srcFile, pkgBuildCfg);
        }
    }
    if (!m_Pkg.m_Entry.empty() && Fs::is_regular_file(m_Pkg.m_Entry, dirEc))
    {
        k_ScanFile(m_Pkg.m_Entry, pkgBuildCfg);
    }
    if (m_IsRoot)
    {
        Agni::BuildConfig testCfg = pkgBuildCfg;
        testCfg.m_TestBuild = true;
        for (const auto& tf : m_Request.m_TestFiles)
        {
            k_ScanFile(tf, testCfg);
        }
    }

    return scannedSites;
}

auto PackageBindings::Arguments(const BindingJob& job, const Cp::CImport& synth,
                                const std::vector<Fs::path>& pkgCsIncludeDirs) const -> std::vector<std::string>
{
    // Construct bind-c argument list for request resolution and execution.
    std::vector<std::string> args{
        "bind-c",       "--cimport",
        "--header",     job.m_HeaderSpec,
        "--module",     Cp::CImportModuleDeclaration(synth),
        "--target",     m_Request.m_Target.m_Name,
        "--caller-dir", job.m_CallerDir.string(),
        "--cache-dir",  m_CacheDir.string(),
    };
    if (!m_IsRoot)
    {
        args.emplace_back("--dependency");
    }
    args.insert(args.end(), {"--confine", m_Pkg.m_Root.string()});
    for (const auto& subDir : job.m_IncConfine)
    {
        args.insert(args.end(), {"--confine", subDir.string()});
    }
    for (const auto& d : pkgCsIncludeDirs)
    {
        args.insert(args.end(), {"--confine", d.string()});
    }
    if (m_IsRoot)
    {
        for (const auto& d : m_VendorStageDirs)
        {
            args.insert(args.end(), {"--confine", d.string()});
        }
    }
    for (const auto& inc : job.m_IncDirs)
    {
        args.insert(args.end(), {"--include", inc.string()});
    }
    for (const auto& sinc : job.m_SysDirs)
    {
        args.insert(args.end(), {"--system-include", sinc.string()});
    }
    if (!m_Request.m_Sysroot.empty())
    {
        args.insert(args.end(), {"--sysroot", m_Request.m_Sysroot.string()});
    }
    if (synth.m_ClangBuiltins)
    {
        args.emplace_back("--clang-builtins");
    }
    for (const auto& def : job.m_Cfg.m_Defines)
    {
        args.insert(args.end(), {"--define", def});
    }
    if (job.m_Overlay)
    {
        args.insert(args.end(), {"--overlay", job.m_Overlay->string()});
    }
    if (!job.m_Cfg.m_StripPrefix.empty())
    {
        args.insert(args.end(), {"--strip-prefix", job.m_Cfg.m_StripPrefix});
    }
    if (!job.m_Cfg.m_DylibTable.empty())
    {
        args.insert(args.end(), {"--dylib-table", job.m_Cfg.m_DylibTable});
    }
    for (const auto& pc : job.m_Cfg.m_PkgConfig)
    {
        args.insert(args.end(), {"--pkg-config", pc});
    }

    return args;
}

auto PackageBindings::Bind(const BindingJob& job, const std::vector<Fs::path>& pkgCsIncludeDirs) const
    -> std::expected<void, Cp::Error>
{
    const auto& target = m_Request.m_Target;
    const auto& root = m_Request.m_Root;
    const auto k_EntryIt = m_Request.m_Graph.m_Packages.find(m_Request.m_Graph.m_Entry);
    if (k_EntryIt == m_Request.m_Graph.m_Packages.end())
    {
        return std::unexpected(Cp::Error("PKG0002", "[c-interop] entry package missing from graph"));
    }
    const auto& entryPkg = k_EntryIt->second;
    Cp::CImport synth;
    synth.m_Name = job.m_LockName;
    synth.m_Module = job.m_Module;
    synth.m_ClangBuiltins = job.m_Cfg.m_ClangBuiltins.value_or(true);
    synth.m_Defines = job.m_Cfg.m_Defines;
    synth.m_DylibTable = job.m_Cfg.m_DylibTable;

    auto args = Arguments(job, synth, pkgCsIncludeDirs);
    std::string reqErr;
    const auto k_Req = Agni::BindC::ResolveCImportRequest(args, reqErr);
    if (!k_Req)
    {
        return std::unexpected(
            Cp::Error("PKG0001", "package " + m_Pkg.m_Name + " [c-interop] '" + job.m_HeaderSpec + "': " + reqErr));
    }

    // Ensure `.agni/cimport/` has no planted symlinks before probing/writing.
    if (const auto k_Ok = Agni::TryRequireNoLinks(root, Fs::path(m_StateDir), "state directory"); !k_Ok)
    {
        return std::unexpected(Cp::Error("PKG0002", k_Ok.error()));
    }
    std::error_code ec;
    if (Fs::exists(m_CacheDir, ec))
    {
        if (const auto k_Ok =
                Agni::TryRequireNoLinks(root, Fs::path(m_StateDir) / "cimport", "cimport cache directory");
            !k_Ok)
        {
            return std::unexpected(Cp::Error("PKG0002", k_Ok.error()));
        }
    }

    const auto k_CheckVendorNoLinks = [&]() -> std::expected<void, Cp::Error>
    {
        const Fs::path k_VendCx = Cp::CImportVendored(root, synth);
        const Fs::path k_VendMan = Agni::BindC::ManifestPath(k_VendCx);
        for (const Fs::path& vendPath : {k_VendCx, k_VendMan})
        {
            const Fs::path k_Rel = vendPath.lexically_relative(root);
            if (k_Rel.empty() || *k_Rel.begin() == ".." || k_Rel.is_absolute())
            {
                return std::unexpected(Cp::Error(
                    "PKG0002", "refusing to use c-import vendor path outside project root: " + vendPath.string()));
            }
            if (const auto k_Ok = Agni::TryRequireNoLinks(root, k_Rel, "c-import vendor path"); !k_Ok)
            {
                return std::unexpected(Cp::Error("PKG0002", k_Ok.error()));
            }
        }
        return {};
    };
    if (m_IsRoot && m_Request.m_Vendor)
    {
        if (const auto k_Ok = k_CheckVendorNoLinks(); !k_Ok)
        {
            return k_Ok;
        }
    }

    const bool k_VendoredRoot = m_IsRoot && Cp::CImportIsVendored(root, synth);
    std::optional<Agni::BindC::CImportCacheHit> hit;
    if (k_VendoredRoot)
    {
        const auto k_VendCx = Cp::CImportVendored(root, synth);
        const auto k_VendMan = Agni::BindC::ManifestPath(k_VendCx);
        std::string mwhy;
        const auto k_Man = Agni::BindC::ReadManifest(k_VendMan, mwhy);
        const auto k_Cxb = Agni::ReadBounded(k_VendCx, Agni::BindC::k_HeaderMaxBytes);
        if (!k_Man || k_Cxb.m_Status != Agni::BoundedRead::Status::Ok)
        {
            return std::unexpected(
                Cp::Error("PKG0002", "vendored [c-interop] module '" + job.m_Module + "' is missing or unreadable"));
        }
        if (m_Request.m_Vendor)
        {
            // --vendor falls through to regenerate/update vendored output below.
        }
        else
        {
            auto row = CInteropLockRow(job.m_LockName, m_Pkg.m_Root, target, k_Req->m_Roots, *k_Man, k_VendCx);
            if (!row)
            {
                return std::unexpected(row.error());
            }
            m_Out.m_LockRows.push_back(std::move(*row));
            m_Out.m_LockNames.insert(job.m_LockName);
            if (m_IsRoot)
            {
                m_Out.m_EntryCImports.push_back(std::move(synth));
            }
            else
            {
                m_Out.m_PerPkgCImports[m_PkgId].push_back(std::move(synth));
            }
            return {};
        }
    }

    if (m_Request.m_Locked && !m_Request.m_AllowGenerate)
    {
        hit = Agni::BindC::ProbeCImportCache(k_Req->m_Paths, k_Req->m_KeyInput, k_Req->m_TargetProfile, k_Req->m_Module,
                                             k_Req->m_Roots);
        if (!hit)
        {
            return std::unexpected(Cp::Error("PKG0007", "[c-interop] binding for '" + job.m_HeaderSpec +
                                                            "' is missing or drifted from cached headers/lock; run " +
                                                            std::string(Agni::k_ToolName) + " build without --locked"));
        }
    }
    else
    {
        Fs::create_directories(m_CacheDir, ec);
        if (ec)
        {
            return std::unexpected(Cp::Error("PKG0002", "cannot create cimport cache directory: " + ec.message()));
        }
        const int k_Code = Agni::Cli::RunProjectBinding(args);
        if (k_Code != 0)
        {
            return std::unexpected(Cp::Error("PKG0001", "package " + m_Pkg.m_Name + " [c-interop] '" +
                                                            job.m_HeaderSpec + "' bind-c failed"));
        }
        hit = Agni::BindC::ProbeCImportCache(k_Req->m_Paths, k_Req->m_KeyInput, k_Req->m_TargetProfile, k_Req->m_Module,
                                             k_Req->m_Roots);
        if (!hit)
        {
            // An uncacheable header (e.g. computed `#include MACRO`) still writes
            // valid output with `lookups_complete = false` so subsequent runs
            // regenerate conservatively while this run consumes what was generated.
            std::string manWhy;
            const auto k_Man = Agni::BindC::ReadManifest(k_Req->m_Paths.m_ManifestPath, manWhy);
            const auto k_CxBytes = Agni::ReadBounded(k_Req->m_Paths.m_CxPath, Agni::BindC::k_HeaderMaxBytes);
            if (k_Man && !k_Man->m_LookupsComplete && k_Man->m_Generator == Agni::BindC::k_GeneratorVersion &&
                k_Man->m_Target == k_Req->m_TargetProfile && k_Man->m_Module == k_Req->m_Module &&
                k_Man->m_Options == k_Req->m_KeyInput.m_OptionsDigest &&
                k_CxBytes.m_Status == Agni::BoundedRead::Status::Ok &&
                Agni::BindC::TextDigest(k_CxBytes.m_Text) == k_Man->m_Output)
            {
                hit = Agni::BindC::CImportCacheHit{k_Req->m_Paths, *k_Man, k_CxBytes.m_Text};
            }
            else
            {
                return std::unexpected(Cp::Error("PKG0002", "package " + m_Pkg.m_Name +
                                                                " [c-interop] cache output "
                                                                "missing after generation"));
            }
        }
    }

    // Sync generated module into attach_c_imports layout ONLY when bytes change
    // so compiler incremental cache keeps warm timestamps.
    Fs::path modCx;
    if (m_IsRoot)
    {
        modCx = Cp::CImportOutput(entryPkg.m_Root, synth);
    }
    else
    {
        modCx = entryPkg.m_Root / m_StateDir / "c-import" / "deps" / SanitizePkgIdForDir(m_PkgId);
        std::vector<std::string> segs;
        size_t segPos = 0;
        while (true)
        {
            const size_t k_Sep = synth.m_Module.find("::", segPos);
            segs.push_back(
                synth.m_Module.substr(segPos, k_Sep == std::string::npos ? std::string::npos : k_Sep - segPos));
            if (k_Sep == std::string::npos)
            {
                break;
            }
            segPos = k_Sep + 2;
        }
        for (const auto& seg : segs)
        {
            modCx /= seg;
        }
        if (segs.size() == 1)
        {
            modCx /= "lib";
        }
        modCx += ".agni";
    }
    if (const auto k_Ok = Agni::TryRequireNoLinks(root, modCx.lexically_relative(root), "c-import module file"); !k_Ok)
    {
        return std::unexpected(Cp::Error("PKG0002", k_Ok.error()));
    }
    if (const auto k_Ok = Agni::Cli::WriteGeneratedFileIfChanged(modCx, hit->m_CxText); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }

    if (m_IsRoot && m_Request.m_Vendor)
    {
        if (const auto k_Ok = k_CheckVendorNoLinks(); !k_Ok)
        {
            return k_Ok;
        }
        const auto k_VendCx = Cp::CImportVendored(root, synth);
        const auto k_ManBytes = Agni::ReadBounded(hit->m_Paths.m_ManifestPath, Agni::BindC::k_ManifestMaxBytes);
        if (k_ManBytes.m_Status != Agni::BoundedRead::Status::Ok)
        {
            return std::unexpected(Cp::Error("PKG0002", "[c-interop] cached manifest unreadable or too large: " +
                                                            hit->m_Paths.m_ManifestPath.string()));
        }
        if (const auto k_Ok = Agni::TryReplaceFileContents(k_VendCx, hit->m_CxText); !k_Ok)
        {
            return std::unexpected(Cp::Error("PKG0002", k_Ok.error()));
        }
        if (const auto k_Ok = Agni::TryReplaceFileContents(Agni::BindC::ManifestPath(k_VendCx), k_ManBytes.m_Text);
            !k_Ok)
        {
            return std::unexpected(Cp::Error("PKG0002", k_Ok.error()));
        }
    }

    auto row =
        CInteropLockRow(job.m_LockName, m_Pkg.m_Root, target, k_Req->m_Roots, hit->m_Manifest, hit->m_Paths.m_CxPath);
    if (!row)
    {
        return std::unexpected(row.error());
    }
    m_Out.m_LockRows.push_back(std::move(*row));
    m_Out.m_LockNames.insert(job.m_LockName);
    if (m_IsRoot)
    {
        m_Out.m_EntryCImports.push_back(std::move(synth));
    }
    else
    {
        m_Out.m_PerPkgCImports[m_PkgId].push_back(std::move(synth));
    }
    return {};
}

auto PackageBindings::ResolvePaths(const Cp::CInteropConfig& cfg) const -> std::expected<BindingPaths, Cp::Error>
{
    BindingPaths paths;
    // Confine binding to the resolved include subpaths. Library directories,
    // overlays and entire environment roots must stay outside this list.
    const auto k_Resolve = [&](const std::string& raw, bool confine) -> std::expected<Fs::path, Cp::Error>
    {
        std::string reason;
        auto resolved = Agni::BindC::ResolveInteropPath(m_Pkg.m_Root, raw, m_IsRoot, reason, nullptr);
        if (!resolved)
        {
            return std::unexpected(Cp::Error("PKG0001", "package " + m_Pkg.m_Name + " [c-interop]: " + reason));
        }
        if (confine)
        {
            const Fs::path k_Canon = Agni::BindC::CanonicalConfinedPath(*resolved);
            if (!k_Canon.empty() &&
                std::find(paths.m_Confined.begin(), paths.m_Confined.end(), k_Canon) == paths.m_Confined.end())
            {
                paths.m_Confined.push_back(k_Canon);
            }
        }
        return std::move(*resolved);
    };
    for (const auto& raw : cfg.m_IncludeDirs)
    {
        auto resolved = k_Resolve(raw, true);
        if (!resolved)
        {
            return std::unexpected(resolved.error());
        }
        paths.m_Includes.push_back(std::move(*resolved));
    }
    for (const auto& raw : cfg.m_SystemIncludes)
    {
        auto resolved = k_Resolve(raw, true);
        if (!resolved)
        {
            return std::unexpected(resolved.error());
        }
        paths.m_System.push_back(std::move(*resolved));
    }
    for (const auto& raw : cfg.m_LibraryDirs)
    {
        auto resolved = k_Resolve(raw, false);
        if (!resolved)
        {
            return std::unexpected(resolved.error());
        }
        paths.m_Libraries.push_back(std::move(*resolved));
    }
    if (!cfg.m_Overlay.empty())
    {
        auto resolved = k_Resolve(cfg.m_Overlay, false);
        if (!resolved)
        {
            return std::unexpected(resolved.error());
        }
        paths.m_Overlay = std::move(*resolved);
    }
    return paths;
}

auto PackageBindings::ResolveLinks(const Cp::CInteropConfig& cfg, const std::vector<Fs::path>& resolvedLibDirs) const
    -> std::expected<void, Cp::Error>
{
    const auto k_PushLinkLib = [&](const std::string& lib) -> std::expected<void, Cp::Error>
    {
        if (!Agni::BindC::ValidLinkLibName(lib))
        {
            return std::unexpected(Cp::Error("PKG0001", "[c-interop] invalid library name"));
        }
        if (std::find(m_Out.m_LinkLibraries.begin(), m_Out.m_LinkLibraries.end(), lib) == m_Out.m_LinkLibraries.end())
        {
            m_Out.m_LinkLibraries.push_back(lib);
        }
        return {};
    };
    const auto k_PushLinkArchive = [&](const Fs::path& arch)
    {
        if (std::find(m_Out.m_LinkArchives.begin(), m_Out.m_LinkArchives.end(), arch) == m_Out.m_LinkArchives.end())
        {
            m_Out.m_LinkArchives.push_back(arch);
        }
    };
    const auto k_PushLinkLibraryDir = [&](const Fs::path& dir)
    {
        std::error_code dirEc;
        const Fs::path k_Canon = Agni::BindC::CanonicalConfinedPath(dir);
        if (k_Canon.empty() || !Fs::is_directory(k_Canon, dirEc))
        {
            return;
        }
        if (std::find(m_Out.m_LinkLibraryDirs.begin(), m_Out.m_LinkLibraryDirs.end(), k_Canon) ==
            m_Out.m_LinkLibraryDirs.end())
        {
            m_Out.m_LinkLibraryDirs.push_back(k_Canon);
        }
    };

    const bool k_Windows = std::string_view(m_Request.m_Target.m_Os) == "windows";
    if (!m_IsRoot && !cfg.m_PkgConfig.empty())
    {
        return std::unexpected(Cp::Error("PKG0001", "package " + m_Pkg.m_Name +
                                                        " [c-interop]: pkg_config is restricted to root "
                                                        "package"));
    }
    std::vector<std::string> effLibs = cfg.m_Libs;
    std::vector<Fs::path> effLibDirs = resolvedLibDirs;
    if (!cfg.m_PkgConfig.empty())
    {
        std::string perr;
        const std::optional<Fs::path> k_SysrootOpt =
            m_Request.m_Sysroot.empty() ? std::nullopt : std::optional<Fs::path>(m_Request.m_Sysroot);
        const auto k_PkgCfg = Agni::BindC::ResolvePkgConfigForTarget(
            cfg.m_PkgConfig, m_IsRoot, "", 30000, m_Request.m_Target.m_LlvmTriple, k_SysrootOpt, perr);
        if (!k_PkgCfg)
        {
            return std::unexpected(Cp::Error("PKG0001", "package " + m_Pkg.m_Name + " [c-interop]: " + perr));
        }
        for (const auto& ld : k_PkgCfg->m_LibraryDirs)
        {
            effLibDirs.emplace_back(ld);
        }
        for (const auto& lb : k_PkgCfg->m_Libs)
        {
            if (std::find(effLibs.begin(), effLibs.end(), lb) == effLibs.end())
            {
                effLibs.push_back(lb);
            }
        }
    }
    for (const auto& libName : effLibs)
    {
        if (!Agni::ValidLinkLibrary(libName) || libName.find("..") != std::string::npos)
        {
            return std::unexpected(Cp::Error("PKG0001", "package " + m_Pkg.m_Name + " [c-interop] invalid lib"));
        }
        std::optional<Fs::path> staticArch;
        std::error_code ec;
        for (const auto& ldir : effLibDirs)
        {
            const Fs::path k_CanonLdir = Agni::BindC::CanonicalConfinedPath(ldir);
            const Fs::path k_Cand = ldir / (k_Windows ? (libName + ".lib") : ("lib" + libName + ".a"));
            if (Fs::is_symlink(k_Cand, ec))
            {
                return std::unexpected(
                    Cp::Error("PKG0001", "package " + m_Pkg.m_Name + " [c-interop] symlinked library disallowed"));
            }
            if (Fs::is_regular_file(k_Cand, ec))
            {
                const Fs::path k_CanonCand = Agni::BindC::CanonicalConfinedPath(k_Cand);
                if (!Agni::BindC::PathWithinRoot(k_CanonCand, k_CanonLdir))
                {
                    return std::unexpected(
                        Cp::Error("PKG0001", "package " + m_Pkg.m_Name + " [c-interop] library escapes library_dirs"));
                }
                staticArch = k_CanonCand;
                break;
            }
        }
        if (staticArch)
        {
            k_PushLinkArchive(*staticArch);
        }
        else
        {
            for (const auto& ldir : effLibDirs)
            {
                k_PushLinkLibraryDir(ldir);
            }
            if (const auto k_Ok = k_PushLinkLib(libName); !k_Ok)
            {
                return k_Ok;
            }
        }
    }
    return {};
}

auto PackageBindings::Prepare(const std::vector<Fs::path>& rootCsIncludeDirs) const -> std::expected<void, Cp::Error>
{
    const auto& target = m_Request.m_Target;
    const Cp::CInteropConfig* targetOver = nullptr;
    if (const auto k_Tit = m_Pkg.m_CInterop.m_Targets.find(target.m_Name); k_Tit != m_Pkg.m_CInterop.m_Targets.end())
    {
        targetOver = &k_Tit->second;
    }
    const Cp::CInteropConfig k_Eff = MergeCInteropConfig(m_Pkg.m_CInterop.m_Base, targetOver, true);

    // Enforce root-only pkg_config even if declared via target override.
    if (!m_IsRoot && !k_Eff.m_PkgConfig.empty())
    {
        return std::unexpected(
            Cp::Error("PKG0001", "package " + m_Pkg.m_Name + " [c-interop]: pkg_config is restricted to root package"));
    }

    if (m_Pkg.m_CInterop.m_Present)
    {
        const auto k_Paths = ResolvePaths(k_Eff);
        if (!k_Paths)
        {
            return std::unexpected(k_Paths.error());
        }
        if (const auto k_Ok = ResolveLinks(k_Eff, k_Paths->m_Libraries); !k_Ok)
        {
            return k_Ok;
        }
    }

    const auto k_ScannedSites = Scan();
    if (!k_ScannedSites)
    {
        return std::unexpected(k_ScannedSites.error());
    }
    // Collect all C header bindings required by this package:
    // 1) [c-interop] headers = ...
    // 2) [c-interop.<subname>] sub-tables
    // 3) Scanned source `import c` / `@import_c` declarations
    std::vector<Fs::path> pkgCsIncludeDirs;
    if (m_IsRoot)
    {
        pkgCsIncludeDirs = rootCsIncludeDirs;
    }
    else
    {
        auto dirs = CollectPkgCSourceIncludeDirs(m_Pkg);
        if (!dirs)
        {
            return std::unexpected(dirs.error());
        }
        pkgCsIncludeDirs = std::move(*dirs);
    }
    std::vector<BindingJob> jobs;
    std::map<std::string, size_t> byModule;

    const auto k_AddJob = [&](BindingJob job) -> std::expected<void, Cp::Error>
    {
        const std::string k_Key = job.m_Module;
        if (const auto k_Found = byModule.find(k_Key); k_Found != byModule.end())
        {
            const auto& prev = jobs[k_Found->second];
            bool sameResolved = false;
            if (!prev.m_ResolvedHeader.empty() && !job.m_ResolvedHeader.empty())
            {
                sameResolved = (prev.m_ResolvedHeader == job.m_ResolvedHeader);
            }
            else if (prev.m_ResolvedHeader.empty() && job.m_ResolvedHeader.empty() &&
                     prev.m_HeaderSpec == job.m_HeaderSpec)
            {
                std::string specErr;
                const auto k_Spec = Agni::BindC::ValidateHeaderSpec(job.m_HeaderSpec, specErr);
                sameResolved = (k_Spec && k_Spec->m_IsAngledSystem) || (prev.m_CallerDir == job.m_CallerDir);
            }
            if (!sameResolved || prev.m_IncDirs != job.m_IncDirs || prev.m_SysDirs != job.m_SysDirs ||
                prev.m_IncConfine != job.m_IncConfine || prev.m_Cfg.m_Defines != job.m_Cfg.m_Defines ||
                prev.m_Cfg.m_ClangBuiltins.value_or(true) != job.m_Cfg.m_ClangBuiltins.value_or(true) ||
                prev.m_Cfg.m_PkgConfig != job.m_Cfg.m_PkgConfig ||
                prev.m_Cfg.m_StripPrefix != job.m_Cfg.m_StripPrefix ||
                prev.m_Cfg.m_DylibTable != job.m_Cfg.m_DylibTable || prev.m_Overlay != job.m_Overlay)
            {
                return std::unexpected(Cp::Error("PKG0001", "conflicting C import bindings for module '" + k_Key +
                                                                "' in package " + m_Pkg.m_Name));
            }
            return {};
        }
        if (m_IsRoot && m_Pkg.m_CImports.contains(job.m_Alias))
        {
            return std::unexpected(Cp::Error("PKG0001", "[c-interop] module '" + job.m_Module +
                                                            "' duplicates existing [c-import." + job.m_Alias + "]"));
        }
        byModule.emplace(k_Key, jobs.size());
        jobs.push_back(std::move(job));
        return {};
    };

    const auto k_MakeJob = [&](const std::string& alias, const std::string& modulePath, const std::string& headerSpec,
                               const Fs::path& callerDir,
                               const Cp::CInteropConfig& cfg) -> std::expected<BindingJob, Cp::Error>
    {
        BindingJob job;
        job.m_Alias = alias;
        job.m_Module = modulePath;
        job.m_HeaderSpec = headerSpec;
        job.m_CallerDir = Agni::BindC::CanonicalConfinedPath(callerDir);
        job.m_Cfg = cfg;
        auto paths = ResolvePaths(cfg);
        if (!paths)
        {
            return std::unexpected(paths.error());
        }
        job.m_IncConfine = std::move(paths->m_Confined);
        job.m_IncDirs = std::move(paths->m_Includes);
        job.m_SysDirs = std::move(paths->m_System);
        job.m_Overlay = std::move(paths->m_Overlay);
        // Append package `[c-source]` include dirs, and root
        // `vendor-stage/<lib>/include`.
        for (const auto& d : pkgCsIncludeDirs)
        {
            if (std::find(job.m_IncDirs.begin(), job.m_IncDirs.end(), d) == job.m_IncDirs.end())
            {
                job.m_IncDirs.push_back(d);
            }
        }
        if (m_IsRoot)
        {
            for (const auto& d : m_VendorStageDirs)
            {
                if (std::find(job.m_IncDirs.begin(), job.m_IncDirs.end(), d) == job.m_IncDirs.end())
                {
                    job.m_IncDirs.push_back(d);
                }
            }
        }
        // Resolve canonical header path so identical imports from different
        // subdirs/tests deduplicate cleanly.
        {
            std::string herr;
            if (const auto k_Spec = Agni::BindC::ValidateHeaderSpec(headerSpec, herr))
            {
                std::vector<Fs::path> searchRoots;
                if (k_Spec->m_IsAngledSystem)
                {
                    searchRoots.insert(searchRoots.end(), job.m_SysDirs.begin(), job.m_SysDirs.end());
                    searchRoots.insert(searchRoots.end(), job.m_IncDirs.begin(), job.m_IncDirs.end());
                }
                else
                {
                    searchRoots.push_back(job.m_CallerDir);
                    searchRoots.insert(searchRoots.end(), job.m_IncDirs.begin(), job.m_IncDirs.end());
                }
                std::error_code rec;
                for (const auto& sr : searchRoots)
                {
                    const Fs::path k_Csr = Agni::BindC::CanonicalConfinedPath(sr);
                    const Fs::path k_Cand = Agni::BindC::CanonicalConfinedPath(k_Csr / Fs::path(k_Spec->m_InnerPath));
                    if (Agni::BindC::PathWithinRoot(k_Cand, k_Csr) && Fs::is_regular_file(k_Cand, rec))
                    {
                        job.m_ResolvedHeader = k_Cand;
                        break;
                    }
                }
            }
        }
        job.m_LockName =
            (m_IsRoot ? std::string("cinterop_") : ("cinterop_" + SanitizePkgIdForDir(m_PkgId) + "_")) + alias;
        return job;
    };

    for (const auto& [k_Alias, k_Spec] : k_Eff.m_Headers)
    {
        auto job = k_MakeJob(k_Alias, "c::" + k_Alias, k_Spec, m_Pkg.m_Root, k_Eff);
        if (!job)
        {
            return std::unexpected(job.error());
        }
        if (const auto k_Ok = k_AddJob(std::move(*job)); !k_Ok)
        {
            return k_Ok;
        }
    }
    for (const auto& [k_Subname, k_Subcfg] : m_Pkg.m_CInterop.m_Named)
    {
        const Cp::CInteropConfig* subT = nullptr;
        if (const auto k_Nt = m_Pkg.m_CInterop.m_NamedTargets.find(k_Subname);
            k_Nt != m_Pkg.m_CInterop.m_NamedTargets.end())
        {
            if (const auto k_Tit = k_Nt->second.find(target.m_Name); k_Tit != k_Nt->second.end())
            {
                subT = &k_Tit->second;
            }
        }
        const Cp::CInteropConfig k_MergedSub =
            MergeCInteropConfig(MergeCInteropConfig(k_Eff, &k_Subcfg, true), subT, true);
        if (!m_IsRoot && !k_MergedSub.m_PkgConfig.empty())
        {
            return std::unexpected(Cp::Error("PKG0001", "package " + m_Pkg.m_Name + " [c-interop." + k_Subname +
                                                            "]: pkg_config is restricted to root "
                                                            "package"));
        }
        // Resolve and push links declared inside `[c-interop.<subname>]` / its
        // target override.
        {
            const auto k_Paths = ResolvePaths(k_MergedSub);
            if (!k_Paths)
            {
                return std::unexpected(k_Paths.error());
            }
            Cp::CInteropConfig subLinkOnly;
            subLinkOnly.m_Libs = subT && !subT->m_Libs.empty() ? subT->m_Libs : k_Subcfg.m_Libs;
            subLinkOnly.m_PkgConfig = subT && !subT->m_PkgConfig.empty() ? subT->m_PkgConfig : k_Subcfg.m_PkgConfig;
            if (!subLinkOnly.m_Libs.empty() || !subLinkOnly.m_PkgConfig.empty())
            {
                if (const auto k_Ok = ResolveLinks(subLinkOnly, k_Paths->m_Libraries); !k_Ok)
                {
                    return k_Ok;
                }
            }
        }
        if (!k_MergedSub.m_Header.empty())
        {
            const std::string k_Mod = k_MergedSub.m_Module.empty() ? ("c::" + k_Subname) : k_MergedSub.m_Module;
            auto job = k_MakeJob(k_Subname, k_Mod, k_MergedSub.m_Header, m_Pkg.m_Root, k_MergedSub);
            if (!job)
            {
                return std::unexpected(job.error());
            }
            if (const auto k_Ok = k_AddJob(std::move(*job)); !k_Ok)
            {
                return k_Ok;
            }
        }
        std::map<std::string, std::string> subHeaders = k_Subcfg.m_Headers;
        if (subT)
        {
            for (const auto& [k_Ak, k_Hv] : subT->m_Headers)
            {
                subHeaders[k_Ak] = k_Hv;
            }
        }
        for (const auto& [k_Alias, k_Spec] : subHeaders)
        {
            auto job = k_MakeJob(k_Alias, "c::" + k_Alias, k_Spec, m_Pkg.m_Root, k_MergedSub);
            if (!job)
            {
                return std::unexpected(job.error());
            }
            if (const auto k_Ok = k_AddJob(std::move(*job)); !k_Ok)
            {
                return k_Ok;
            }
        }
    }
    for (const auto& site : *k_ScannedSites)
    {
        auto job = k_MakeJob(site.m_Alias, "c::" + site.m_Alias, site.m_HeaderSpec, site.m_CallerDir, k_Eff);
        if (!job)
        {
            return std::unexpected(job.error());
        }
        if (const auto k_Ok = k_AddJob(std::move(*job)); !k_Ok)
        {
            return k_Ok;
        }
    }

    for (const auto& job : jobs)
    {
        if (const auto k_Ok = Bind(job, pkgCsIncludeDirs); !k_Ok)
        {
            return k_Ok;
        }
    }
    return {};
}
} // namespace

auto CInteropRequest::Prepare() const -> std::expected<CInteropPrepared, Cp::Error>
{
    CInteropPrepared out;
    const auto k_EntryIt = m_Graph.m_Packages.find(m_Graph.m_Entry);
    if (k_EntryIt == m_Graph.m_Packages.end())
    {
        return std::unexpected(Cp::Error("PKG0002", "[c-interop] entry package missing from graph"));
    }
    const auto& entryPkg = k_EntryIt->second;
    const std::string k_StateDir = std::string(".agni");
    const Fs::path k_CacheDir = m_Root / k_StateDir / "cimport";
    // Verify state_dir & `.agni/cimport` hold no planted links BEFORE any write.
    if (const auto k_Ok = Agni::TryRequireNoLinks(m_Root, Fs::path(k_StateDir), "state directory"); !k_Ok)
    {
        return std::unexpected(Cp::Error("PKG0002", k_Ok.error()));
    }
    std::error_code ec;
    if (Fs::exists(k_CacheDir, ec))
    {
        if (const auto k_Ok =
                Agni::TryRequireNoLinks(m_Root, Fs::path(k_StateDir) / "cimport", "cimport cache directory");
            !k_Ok)
        {
            return std::unexpected(Cp::Error("PKG0002", k_Ok.error()));
        }
    }
    // Only root package gets vendor-stage and root [c-source] include
    // auto-discovery.
    const auto k_RootCsIncludeDirs = CollectPkgCSourceIncludeDirs(entryPkg);
    if (!k_RootCsIncludeDirs)
    {
        return std::unexpected(k_RootCsIncludeDirs.error());
    }
    const auto k_VendorStageDirs = DiscoverVendorStageIncludes(m_Root, m_ExeDir);

    // Order root package first, then dependencies deterministically by id.
    std::vector<std::string> pkgIds{m_Graph.m_Entry};
    for (const auto& [k_Id, k_UnusedPkg] : m_Graph.m_Packages)
    {
        (void)k_UnusedPkg;
        if (k_Id != m_Graph.m_Entry)
        {
            pkgIds.push_back(k_Id);
        }
    }

    for (const std::string& pkgId : pkgIds)
    {
        const PackageBindings k_Package{
            *this,      pkgId, m_Graph.m_Packages.at(pkgId), pkgId == m_Graph.m_Entry, k_VendorStageDirs, k_StateDir,
            k_CacheDir, out};
        if (const auto k_Ok = k_Package.Prepare(*k_RootCsIncludeDirs); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
    }
    return out;
}
} // namespace Agni::Cli
