#include "cli/PackageCommand.hpp"

#include <expected>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "cli/ProjectOptions.hpp"
#include "cli/ProjectReport.hpp"
#include "model/LanguageMode.hpp"
#include "package/Add.hpp"
#include "package/Discovery.hpp"
#include "package/Error.hpp"
#include "package/Resolve.hpp"
#include "platform/Files.hpp"
#include "query/QueryTypes.hpp"
#include "RegistrySource.hpp"
#include "support/ToolName.hpp"
#include "Upgrade.hpp"

namespace Agni::Cli
{
namespace
{
namespace Fs = std::filesystem;
namespace Cp = Agni::Project;
auto TryDiscoverProjectRoot(const Fs::path& manifest, bool manifestExplicit) -> std::expected<Fs::path, Cp::Error>
{
    auto root = Cp::TryDiscover(manifest);
    if (root)
    {
        return std::move(*root);
    }
    if (!manifestExplicit && root.error().m_Code == "PKG0002" &&
        std::string_view(root.error().what()).starts_with("no agni.toml found"))
    {
        return Fs::path{};
    }
    return std::unexpected(root.error());
}

auto RunNew(const ProjectOptions& options, const ProjectReport& report) -> std::expected<void, Cp::Error>
{
    if (options.m_Positional.size() != 1 || report.m_Locked)
    {
        return std::unexpected(Cp::Error("PKG0001", "new requires one destination and cannot use --locked"));
    }
    std::error_code ec;
    const auto k_Abs = Fs::absolute(options.m_Positional[0], ec);
    if (ec)
    {
        return std::unexpected(Cp::Error("PKG0002", "cannot resolve destination path"));
    }
    const auto k_Dest = k_Abs.lexically_normal();
    if (auto created = Cp::TryCreateProject(k_Dest, options.m_Library); !created)
    {
        return created;
    }
    if (options.m_Build.m_LanguageMode)
    {
        const Agni::LanguageMode k_Mode = *options.m_Build.m_LanguageMode;
        const auto k_ManifestPath = k_Dest / "agni.toml";
        auto read = Agni::TryReadWholeFile(k_ManifestPath, size_t{1024} * 1024);
        if (!read)
        {
            return std::unexpected(Cp::Error("PKG0002", read.error()));
        }
        std::string manifest = std::move(*read);
        const std::string k_Line = "language = \"" + std::string(Agni::LanguageModeName(k_Mode)) + "\"\n";
        const auto k_Header = manifest.find("[package]");
        if (k_Header != std::string::npos)
        {
            const auto k_LineEnd = manifest.find('\n', k_Header);
            const size_t k_InsertAt = k_LineEnd == std::string::npos ? manifest.size() : k_LineEnd + 1;
            if (k_LineEnd == std::string::npos)
            {
                manifest += '\n';
                manifest += k_Line;
            }
            else
            {
                manifest.insert(k_InsertAt, k_Line);
            }
        }
        else
        {
            manifest += '\n';
            manifest += k_Line;
        }
        if (auto ok = Agni::TryReplaceFileContents(k_ManifestPath, manifest); !ok)
        {
            return std::unexpected(Cp::Error("", ok.error()));
        }
        if (k_Mode == Agni::LanguageMode::Beta2026)
        {
            const auto k_Entry = options.m_Library ? (k_Dest / "src" / "lib.agni") : (k_Dest / "src" / "main.agni");
            const std::string k_Source = options.m_Library ? "module lib;\n\npub fn value(): i32 {\n    return 42;\n}\n"
                                                           : "module main;\n\nfn main(): i32 {\n    return 0;\n}\n";
            if (auto ok = Agni::TryReplaceFileContents(k_Entry, k_Source); !ok)
            {
                return std::unexpected(Cp::Error("", ok.error()));
            }
        }
        const auto k_Canonical = Fs::canonical(k_Dest, ec);
        if (ec)
        {
            return std::unexpected(Cp::Error("PKG0003", "cannot resolve directory: " + k_Dest.string()));
        }
        auto resolved = Cp::TryResolve(k_Canonical, false, true);
        if (!resolved)
        {
            return std::unexpected(resolved.error());
        }
    }
    if (options.m_Agents)
    {
        const auto k_AgentsPath = k_Dest / "AGENTS.md";
        ec.clear();
        const bool k_Exists = Fs::exists(k_AgentsPath, ec);
        if (ec)
        {
            return std::unexpected(Cp::Error("PKG0002", "cannot check AGENTS.md: " + ec.message()));
        }
        if (!k_Exists)
        {
            if (auto ok = Agni::TryWriteWholeFile(k_AgentsPath, Agni::Query::AgentsTemplateText()); !ok)
            {
                return std::unexpected(Cp::Error("PKG0002", ok.error()));
            }
        }
    }
    return {};
}

auto RunLogin(const ProjectOptions& options, const ProjectReport& report) -> std::expected<void, Cp::Error>
{
    if (!options.m_Positional.empty() || (options.m_Registry.m_HasLoginDevice && options.m_Registry.m_HasLoginToken))
    {
        return std::unexpected(
            Cp::Error("PKG0001", "login takes [--registry R] and at most one of --device | --token"));
    }
    const auto k_ProjRoot = TryDiscoverProjectRoot(options.m_Manifest, options.m_ManifestExplicit);
    if (!k_ProjRoot)
    {
        return std::unexpected(k_ProjRoot.error());
    }
    const auto k_Cfg =
        Cp::TryResolveRegistryConfig(*k_ProjRoot, options.m_Registry.m_Selector, report.m_Offline, !report.m_Offline);
    if (!k_Cfg)
    {
        return std::unexpected(k_Cfg.error());
    }
    std::string who;
    if (options.m_Registry.m_HasLoginToken)
    {
        std::string tok = options.m_Registry.m_LoginToken;
        if (tok.empty())
        {
            std::getline(std::cin, tok);
        }
        while (!tok.empty() && (tok.back() == '\r' || tok.back() == '\n' || tok.back() == ' ' || tok.back() == '\t'))
        {
            tok.pop_back();
        }
        if (tok.empty())
        {
            return std::unexpected(Cp::Error("PKG0001", "no token provided on --token or stdin"));
        }
        const auto k_WhoRes = Cp::TryRegistryWhoami(*k_Cfg, tok);
        if (!k_WhoRes)
        {
            return std::unexpected(k_WhoRes.error());
        }
        who = *k_WhoRes;
        if (const auto k_Saved = Cp::TrySaveRegistryToken(*k_Cfg, tok); !k_Saved)
        {
            return k_Saved;
        }
    }
    else if (options.m_Registry.m_HasLoginDevice)
    {
        const auto k_WhoRes = Cp::TryRegistryLoginDevice(*k_Cfg);
        if (!k_WhoRes)
        {
            return std::unexpected(k_WhoRes.error());
        }
        who = *k_WhoRes;
    }
    else
    {
        const auto k_WhoRes = Cp::TryRegistryLoginBrowser(*k_Cfg);
        if (!k_WhoRes)
        {
            return std::unexpected(k_WhoRes.error());
        }
        who = *k_WhoRes;
    }
    if (!report.m_Json && !report.m_Quiet)
    {
        std::cout << "Logged in to " << k_Cfg->m_CanonicalUrl << " as " << who << "\n";
    }
    return {};
}

auto RunLogout(const ProjectOptions& options, const ProjectReport& report) -> std::expected<void, Cp::Error>
{
    if (!options.m_Positional.empty())
    {
        return std::unexpected(Cp::Error("PKG0001", "logout takes [--registry R] with no positional args"));
    }
    const auto k_ProjRoot = TryDiscoverProjectRoot(options.m_Manifest, options.m_ManifestExplicit);
    if (!k_ProjRoot)
    {
        return std::unexpected(k_ProjRoot.error());
    }
    const auto k_Cfg = Cp::TryResolveRegistryConfig(*k_ProjRoot, options.m_Registry.m_Selector, true, false);
    if (!k_Cfg)
    {
        return std::unexpected(k_Cfg.error());
    }
    const auto k_Removed = Cp::TryRemoveRegistryToken(*k_Cfg);
    if (!k_Removed)
    {
        return std::unexpected(k_Removed.error());
    }
    if (!report.m_Json && !report.m_Quiet)
    {
        std::cout << (*k_Removed ? "Removed credentials for " : "Not logged in to ") << k_Cfg->m_CanonicalUrl << "\n";
    }
    return {};
}

auto RunPublish(const ProjectOptions& options, ProjectReport& report) -> std::expected<void, Cp::Error>
{
    if (!options.m_Positional.empty())
    {
        return std::unexpected(Cp::Error("PKG0001", "publish takes no positional arguments (use [--dry-run] "
                                                    "[--allow-dirty] [--registry R])"));
    }
    const auto k_Root = Cp::TryDiscover(options.m_Manifest);
    if (!k_Root)
    {
        return std::unexpected(k_Root.error());
    }
    auto summary = Cp::TryRegistryPublish(*k_Root, options.m_Registry.m_Selector, options.m_DryRun,
                                          options.m_Registry.m_AllowDirty);
    if (!summary)
    {
        return std::unexpected(summary.error());
    }
    if (!report.m_Json && !report.m_Quiet)
    {
        if (summary->m_DryRun)
        {
            std::cout << "Dry-run publish " << summary->m_Name << " " << summary->m_Version << " ("
                      << summary->m_Files.size() << " files, " << summary->m_UncompressedBytes << " bytes raw, "
                      << summary->m_CompressedBytes << " bytes .tar.gz)\n"
                      << "archive_sha256: " << summary->m_ArchiveSha256 << "\n"
                      << "tree_checksum:  " << summary->m_TreeBlake3 << "\n";
            for (const auto& f : summary->m_Files)
            {
                std::cout << "  " << f << "\n";
            }
        }
        else
        {
            std::cout << "Published " << summary->m_Name << " " << summary->m_Version << " to " << summary->m_Registry
                      << " (" << summary->m_ArchiveSha256 << ")\n";
        }
    }
    report.m_PublishSummary = std::move(*summary);
    return {};
}

auto RunYank(const ProjectOptions& options, const ProjectReport& report) -> std::expected<void, Cp::Error>
{
    if (options.m_Positional.size() != 1)
    {
        return std::unexpected(Cp::Error("PKG0001", "yank requires <PKG>@<VER> [--undo] [--reason R]"));
    }
    const auto k_At = options.m_Positional[0].find('@');
    if (k_At == std::string::npos || k_At == 0 || k_At + 1 >= options.m_Positional[0].size())
    {
        return std::unexpected(Cp::Error("PKG0001", "yank target must be <PKG>@<VER>"));
    }
    const std::string k_PkgName = options.m_Positional[0].substr(0, k_At);
    const std::string k_Ver = options.m_Positional[0].substr(k_At + 1);
    const auto k_ProjRoot = TryDiscoverProjectRoot(options.m_Manifest, options.m_ManifestExplicit);
    if (!k_ProjRoot)
    {
        return std::unexpected(k_ProjRoot.error());
    }
    const auto k_Cfg =
        Cp::TryResolveRegistryConfig(*k_ProjRoot, options.m_Registry.m_Selector, report.m_Offline, !report.m_Offline);
    if (!k_Cfg)
    {
        return std::unexpected(k_Cfg.error());
    }
    if (const auto k_Ok = Cp::TryRegistryYank(*k_Cfg, k_PkgName, k_Ver, options.m_Registry.m_YankUndo,
                                              options.m_Registry.m_YankReason);
        !k_Ok)
    {
        return k_Ok;
    }
    if (!report.m_Json && !report.m_Quiet)
    {
        std::cout << (options.m_Registry.m_YankUndo ? "Unyanked " : "Yanked ") << k_PkgName << "@" << k_Ver << " on "
                  << k_Cfg->m_CanonicalUrl << "\n";
    }
    return {};
}

auto RunOwner(const ProjectOptions& options, ProjectReport& report) -> std::expected<void, Cp::Error>
{
    std::string op;
    std::string pkgName;
    std::string targetLogin;
    if (!options.m_Registry.m_OwnerAddLogin.empty() || !options.m_Registry.m_OwnerRemoveLogin.empty() ||
        options.m_Registry.m_OwnerList)
    {
        if (options.m_Positional.size() != 1 ||
            (!options.m_Registry.m_OwnerAddLogin.empty() && !options.m_Registry.m_OwnerRemoveLogin.empty()) ||
            (options.m_Registry.m_OwnerList &&
             (!options.m_Registry.m_OwnerAddLogin.empty() || !options.m_Registry.m_OwnerRemoveLogin.empty())))
        {
            return std::unexpected(Cp::Error("PKG0001", "owner requires (--add LOGIN | --remove LOGIN | --list) PKG"));
        }
        pkgName = options.m_Positional[0];
        if (!options.m_Registry.m_OwnerAddLogin.empty())
        {
            op = "add";
            targetLogin = options.m_Registry.m_OwnerAddLogin;
        }
        else if (!options.m_Registry.m_OwnerRemoveLogin.empty())
        {
            op = "remove";
            targetLogin = options.m_Registry.m_OwnerRemoveLogin;
        }
        else
        {
            op = "list";
        }
    }
    else if (!options.m_Positional.empty() &&
             (options.m_Positional[0] == "add" || options.m_Positional[0] == "remove" ||
              options.m_Positional[0] == "list"))
    {
        op = options.m_Positional[0];
        if (op == "list")
        {
            if (options.m_Positional.size() != 2)
            {
                return std::unexpected(Cp::Error("PKG0001", "owner list requires PKG"));
            }
            pkgName = options.m_Positional[1];
        }
        else
        {
            if (options.m_Positional.size() != 3)
            {
                return std::unexpected(Cp::Error("PKG0001", "owner " + op + " requires PKG GITHUB_LOGIN"));
            }
            pkgName = options.m_Positional[1];
            targetLogin = options.m_Positional[2];
        }
    }
    else
    {
        return std::unexpected(Cp::Error("PKG0001", "owner requires (add|remove|list) PKG [LOGIN] or "
                                                    "(--add|--remove|--list) PKG"));
    }
    const auto k_ProjRoot = TryDiscoverProjectRoot(options.m_Manifest, options.m_ManifestExplicit);
    if (!k_ProjRoot)
    {
        return std::unexpected(k_ProjRoot.error());
    }
    const auto k_Cfg =
        Cp::TryResolveRegistryConfig(*k_ProjRoot, options.m_Registry.m_Selector, report.m_Offline, !report.m_Offline);
    if (!k_Cfg)
    {
        return std::unexpected(k_Cfg.error());
    }
    if (op == "list")
    {
        auto owners = Cp::TryRegistryOwners(*k_Cfg, pkgName);
        if (!owners)
        {
            return std::unexpected(owners.error());
        }
        report.m_OwnersList = std::move(*owners);
        report.m_OwnersListed = true;
        if (!report.m_Json && !report.m_Quiet)
        {
            for (const auto& [k_Login, k_AddedAt] : report.m_OwnersList)
            {
                std::cout << k_Login << (k_AddedAt.empty() ? "" : " (" + k_AddedAt + ")") << "\n";
            }
        }
    }
    else
    {
        if (const auto k_Ok = Cp::TryRegistryOwnerMutate(*k_Cfg, pkgName, targetLogin, op == "add"); !k_Ok)
        {
            return k_Ok;
        }
        if (!report.m_Json && !report.m_Quiet)
        {
            std::cout << (op == "add" ? "Added owner " : "Removed owner ") << targetLogin << " on " << pkgName << "\n";
        }
    }
    return {};
}

auto RunUpgrade(const ProjectOptions& options, ProjectReport& report) -> std::expected<void, Cp::Error>
{
    if (!options.m_Positional.empty())
    {
        return std::unexpected(Cp::Error("PKG0001", report.m_Command + " takes no positional arguments"));
    }
    if (options.m_Git.m_HasVersion && options.m_Git.m_Version.empty())
    {
        return std::unexpected(Cp::Error("PKG0001", "--version takes a version string (e.g. 0.5.0 or v0.5.0)"));
    }
    if (options.m_Upgrade.m_HasRepo && options.m_Upgrade.m_Repo.empty())
    {
        return std::unexpected(Cp::Error("PKG0001", "--repo takes owner/repo"));
    }
    if (options.m_Upgrade.m_HasApiUrl && options.m_Upgrade.m_ApiUrl.empty())
    {
        return std::unexpected(Cp::Error("PKG0001", "--api-url takes a URL"));
    }
    if (options.m_Upgrade.m_HasExpectedSha256 && options.m_Upgrade.m_ExpectedSha256.empty())
    {
        return std::unexpected(Cp::Error("PKG0001", "--expected-sha256 takes a 64-character hex SHA-256 digest"));
    }
    Cp::UpgradeOptions opts;
    opts.m_CheckOnly = options.m_Upgrade.m_Check;
    opts.m_Force = options.m_Upgrade.m_Force;
    opts.m_Quiet = report.m_Quiet;
    opts.m_Verbose = options.m_Verbose;
    opts.m_Json = report.m_Json;
    opts.m_Version = options.m_Git.m_Version;
    opts.m_Repo = options.m_Upgrade.m_Repo;
    opts.m_ApiUrl = options.m_Upgrade.m_ApiUrl;
    opts.m_ExpectedSha256 = options.m_Upgrade.m_ExpectedSha256;
    auto res = Cp::RunUpgrade(opts);
    if (!res)
    {
        return std::unexpected(res.error());
    }
    if (!report.m_Json && !report.m_Quiet)
    {
        if (res->m_CheckOnly)
        {
            if (res->m_UpdateAvailable)
            {
                std::cout << "Update available: " << res->m_CurrentVersion << " -> " << res->m_TargetVersion << " ("
                          << res->m_AssetName << ")\n";
            }
            else if (!opts.m_Version.empty() && res->m_TargetVersion != res->m_CurrentVersion)
            {
                std::cout << "Release " << res->m_TargetVersion << " is available (current: " << res->m_CurrentVersion
                          << ", asset: " << res->m_AssetName << ")\n";
            }
            else
            {
                std::cout << Agni::k_ToolName << " " << res->m_CurrentVersion
                          << " is already up to date (latest: " << res->m_TargetVersion << ")\n";
            }
        }
        else if (!res->m_Upgraded)
        {
            std::cout << Agni::k_ToolName << " " << res->m_CurrentVersion
                      << " is already up to date (use --force to reinstall)\n";
        }
        else
        {
            std::cout << "Upgraded " << Agni::k_ToolName << " from " << res->m_CurrentVersion << " to "
                      << res->m_TargetVersion << " in " << res->m_InstallRoot << "\n";
        }
    }
    report.m_UpgradeResult = std::move(*res);
    return {};
}

auto RunAdd(const ProjectOptions& options, ProjectReport& report) -> std::expected<void, Cp::Error>
{
    const bool k_EmptyGitArg = (options.m_Git.m_HasUrl && options.m_Git.m_Url.empty()) ||
                               (options.m_Git.m_HasRev && options.m_Git.m_Rev.empty()) ||
                               (options.m_Git.m_HasTag && options.m_Git.m_Tag.empty()) ||
                               (options.m_Git.m_HasBranch && options.m_Git.m_Branch.empty()) ||
                               (options.m_Git.m_HasVersion && options.m_Git.m_Version.empty()) ||
                               (options.m_Git.m_HasSubdir && options.m_Git.m_Subdir.empty()) ||
                               (options.m_Git.m_HasPackage && options.m_Git.m_Package.empty());
    const bool k_HasGitFlags = options.m_Git.m_HasRev || options.m_Git.m_HasTag || options.m_Git.m_HasBranch ||
                               options.m_Git.m_HasVersion || options.m_Git.m_HasSubdir || options.m_Git.m_HasPackage;
    if (k_EmptyGitArg || (!options.m_Path.empty() && options.m_Git.m_HasUrl) ||
        (k_HasGitFlags && !options.m_Git.m_HasUrl) ||
        ((!options.m_Path.empty() || options.m_Git.m_HasUrl) &&
         (!options.m_Registry.m_Selector.empty() || options.m_Positional.size() != 1)))
    {
        return std::unexpected(Cp::Error("PKG0001", "add requires <PKG>[@<VER>] [--registry R], or ALIAS "
                                                    "--path DIRECTORY | "
                                                    "--git URL [--rev H | --tag T | --branch B | --version V] "
                                                    "[--subdir D | "
                                                    "--package P]"));
    }
    Fs::path logicalRoot;
    const auto k_Root = Cp::TryDiscover(options.m_Manifest, &logicalRoot);
    if (!k_Root)
    {
        return std::unexpected(k_Root.error());
    }
    if (options.m_Path.empty() && !options.m_Git.m_HasUrl)
    {
        if (options.m_Positional.empty() || options.m_Positional.size() > 2)
        {
            return std::unexpected(Cp::Error("PKG0001", "add registry package takes PKG[@VER] [VER]"));
        }
        std::string pkgSpec = options.m_Positional[0];
        std::string reqVer = options.m_Positional.size() == 2 ? options.m_Positional[1] : std::string{};
        if (const auto k_At = pkgSpec.find('@'); k_At != std::string::npos)
        {
            if (!reqVer.empty() || k_At == 0 || k_At + 1 >= pkgSpec.size())
            {
                return std::unexpected(Cp::Error("PKG0001", "add takes PKG@VER, not both @VER and VER"));
            }
            reqVer = pkgSpec.substr(k_At + 1);
            pkgSpec = pkgSpec.substr(0, k_At);
        }
        const std::string k_Alias = Cp::CanonicalPackageName(pkgSpec);
        if (const auto k_Ok = Cp::TryAddDependency(
                *k_Root, k_Alias,
                {Fs::path(), "", "", "", "", reqVer, "", pkgSpec, options.m_Registry.m_Selector, true}, report.m_Locked,
                report.m_Offline, logicalRoot);
            !k_Ok)
        {
            return k_Ok;
        }
    }
    else
    {
        if (const auto k_Ok = Cp::TryAddDependency(
                *k_Root, options.m_Positional[0],
                {options.m_Path, options.m_Git.m_Url, options.m_Git.m_Rev, options.m_Git.m_Tag, options.m_Git.m_Branch,
                 options.m_Git.m_Version, options.m_Git.m_Subdir, options.m_Git.m_Package, "", false},
                report.m_Locked, report.m_Offline, logicalRoot);
            !k_Ok)
        {
            return k_Ok;
        }
    }
    auto resolved = Cp::TryResolve(*k_Root, report.m_Locked, true, report.m_Offline, logicalRoot);
    if (!resolved)
    {
        return std::unexpected(resolved.error());
    }
    report.m_Graph = std::move(*resolved);
    return {};
}

auto RunUpdate(const ProjectOptions& options, ProjectReport& report) -> std::expected<void, Cp::Error>
{
    // D-B19: a lock rewrite by definition, so --locked contradicts it.
    if (options.m_Positional.size() > 1 || report.m_Locked)
    {
        return std::unexpected(Cp::Error("PKG0001", "update takes at most one dependency alias and cannot "
                                                    "use --locked"));
    }
    Fs::path logicalRoot;
    const auto k_Root = Cp::TryDiscover(options.m_Manifest, &logicalRoot);
    if (!k_Root)
    {
        return std::unexpected(k_Root.error());
    }
    auto updated = Cp::TryUpdate(*k_Root, options.m_Positional.empty() ? std::string() : options.m_Positional[0],
                                 report.m_Offline, logicalRoot);
    if (!updated)
    {
        return std::unexpected(updated.error());
    }
    report.m_Graph = std::move(*updated);
    if (!report.m_Quiet && report.m_Json)
    {
        for (const auto& w : report.m_Graph->m_Warnings)
        {
            std::cerr << "warning: " << w << '\n';
        }
    }
    return {};
}

} // namespace

auto RunPackageCommand(const ProjectOptions& options, ProjectReport& report) -> std::expected<bool, Cp::Error>
{
    std::expected<void, Cp::Error> status;
    if (report.m_Command == "new")
    {
        status = RunNew(options, report);
    }
    else if (report.m_Command == "login")
    {
        status = RunLogin(options, report);
    }
    else if (report.m_Command == "logout")
    {
        status = RunLogout(options, report);
    }
    else if (report.m_Command == "publish")
    {
        status = RunPublish(options, report);
    }
    else if (report.m_Command == "yank")
    {
        status = RunYank(options, report);
    }
    else if (report.m_Command == "owner")
    {
        status = RunOwner(options, report);
    }
    else if (report.m_Command == "upgrade")
    {
        status = RunUpgrade(options, report);
    }
    else if (report.m_Command == "add")
    {
        status = RunAdd(options, report);
    }
    else if (report.m_Command == "update")
    {
        status = RunUpdate(options, report);
    }
    else
    {
        return false;
    }
    if (!status)
    {
        return std::unexpected(status.error());
    }
    report.Emit(0);
    return true;
}
} // namespace Agni::Cli
