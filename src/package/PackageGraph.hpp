#pragma once

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "model/LanguageMode.hpp"
#include "package/CInputs.hpp"

namespace Agni::Project
{

struct Dependency
{
    std::filesystem::path m_Path;        // the selected directory (a git checkout's cache
                                         // directory for git sources)
    std::filesystem::path m_LogicalPath; // un-dereferenced logical directory for
                                         // non-git path sources
    std::string m_Version;
    // RF2.c PK.1 & G0.1: `{ git = URL, rev|tag|branch|version = ... }` sources,
    // and path sources inside a fetched checkout (`subdir` = the directory in
    // it). All empty for other path sources.
    std::string m_Git = {}, m_Rev = {}, m_Subdir = {};
    std::string m_GitRevSpec = {}, m_GitTag = {}, m_GitBranch = {}, m_GitPackage = {}, m_ResolvedTag = {};
    // G0.2: registry dependency source fields (`foo = "^1.2"` or `{ version =
    // ..., registry = ...
    // }`).
    std::string m_Registry = {}, m_RegistryPackage = {}, m_ArchiveSha256 = {};
    // H5.3a slice 2: `features = [..]` / `default_features = false` of the
    // requirement.
    std::vector<std::string> m_Features = {};
    bool m_DefaultFeatures = true;
    bool m_IsGitSource = false;
    bool m_IsRegistrySource = false;
    // Dev/O1 `--dev-shared-deps` per-dependency opt-in/opt-out (`shared = true|false`).
    // Build-time link preference only; never part of dependency resolution or lockfile.
    std::optional<bool> m_Shared = std::nullopt;
};

struct ProjectInputs;

struct Package
{
    std::string m_Id, m_Name, m_Version, m_Declaration;
    // R6a.9e: `[c-import.<name>]` tables of this package, by name (root package
    // only builds them).
    std::map<std::string, CImport> m_CImports;
    // VG G3a (PK.2): `[c-source.<name>]` host C / C++ tables (root or dependency
    // package).
    std::map<std::string, CSource> m_CSources;
    // G0.3 Phase 2A: declarative `[c-interop]` manifest config (root or
    // dependency package; dependencies stay strictly package-confined without
    // ${ENV} or pkg_config).
    CInteropSpec m_CInterop;
    std::filesystem::path m_Root, m_LogicalRoot, m_SourceRoot, m_Entry;
    // RF2.c PK.1 & G0.1: set when the package lies in a git checkout (`source =
    // "git"` row); `subdir` is its directory inside the checkout (empty at the
    // checkout root).
    std::string m_Git, m_Rev, m_Checksum, m_Subdir;
    std::vector<std::string> m_GitTags, m_GitBranches;
    // G0.2: set when the package comes from a package registry (`source =
    // "registry"` row).
    std::string m_Registry, m_ArchiveSha256;
    std::map<std::string, Dependency> m_Requirements;
    std::map<std::string, std::string> m_Dependencies;
    // H1.3a: `[profile.dev]` / `[profile.release]` `debug` (none|lines|full;
    // empty = unset). Only the root package's profiles apply (like Cargo); not a
    // resolution input (lock unchanged).
    std::string m_DebugDev, m_DebugRelease;
    // H1.5 slice 5c: `sanitize` (a compiler sanitizer set name, normalized, or
    // `none`; empty = unset).
    std::string m_SanitizeDev, m_SanitizeRelease;
    // P2 a6 (D-P2.35): `opt-level = 0 | 1 | 2 | 3` (-1 = unset: dev 0, release
    // 2).
    int m_OptLevelDev = -1, m_OptLevelRelease = -1;
    // R10.3: `[profile.dev]` / `[profile.release]` `lto` (`off` | `thin`; empty =
    // unset -> off).
    std::string m_LtoDev, m_LtoRelease;
    // R6a.8 (D988): `[target.<alias>] libraries = [..]`: target name -> system
    // libraries, in manifest order. A resolution input only when present (other
    // locks keep their digest).
    std::map<std::string, std::vector<std::string>> m_Libraries;
    // CI.2 (project-link-inputs.md): `[target.<alias>] library-dirs = [..]`:
    // target name -> package-relative directories (syntax checked at parse;
    // confined + resolved at build by resolve_link_inputs). A resolution input
    // only when present.
    std::map<std::string, std::vector<std::string>> m_LibraryDirs;
    // H5.2: `[target.<alias>] cpu = ".."` / `features = ["+a", "-b"]` (root
    // package only, D-H5.3; checked against the target's table). Build inputs,
    // not resolution inputs.
    std::map<std::string, std::string> m_Cpus;
    std::map<std::string, std::vector<std::string>> m_TargetFeatures;
    // H5.3a: `[features]`: name -> what it enables (`feature` or `dep/feature`,
    // dep = a
    // `[dependencies]` key); `default` kept apart. Every package's set resolves
    // (slice 2).
    std::map<std::string, std::vector<std::string>> m_Features;
    std::vector<std::string> m_DefaultFeatures;
    // H5.3a: `[profile.<custom>] inherits = "dev" | "release"` (root package
    // only, D-H5.7).
    std::map<std::string, std::string> m_ProfileInherits;
    // RF2.a2 (history.md#library-output, D-C379): `[lib] kind = "shared" |
    // "static"`, optional `name` (file stem, default: the package name) and
    // `header` (RF2.b, a contained `.h` path; empty = none). Empty `lib_kind` =
    // no [lib] table. Root package only builds it; a build input, not a
    // resolution input.
    std::string m_LibKind, m_LibName;
    std::filesystem::path m_LibHeader;
    // RF2.d.5 (F-040): `[lib] deny-panic-from = ["sym", ..]` (C symbols, at most
    // max_panic_entries) and `panic-allowlist = "file"` (contained path): `agni
    // check|build` forward them as compiler options --deny-panic-from /
    // --panic-allowlist when no flag is given.
    std::vector<std::string> m_LibDenyPanicFrom;
    std::filesystem::path m_LibPanicAllowlist;
    // Configurable build directory and post-build copy destination (`[build] dir`
    // / `copy_to`). Root/entry package only (build inputs, not resolution
    // inputs).
    std::string m_BuildDir, m_CopyTo;
    LanguageMode m_LanguageMode = k_DefaultLanguageMode;
    bool m_LanguageModeExplicit = false;
    std::filesystem::path m_BuildDirPath, m_CopyToPath;
    std::vector<std::filesystem::path> m_BuildEnvBases;
    Package() = default;
    Package(const Package&) = default;
    auto operator=(const Package&) -> Package& = default;
};
struct Graph
{
    std::filesystem::path m_Root;
    std::filesystem::path m_LogicalRoot;
    std::string m_Entry;
    std::map<std::string, Package> m_Packages;
    // Opaque application inputs follow the resolved package identity, including
    // lock reuse. They are never part of dependency resolution or serialized.
    std::map<std::string, std::shared_ptr<const ProjectInputs>> m_ProjectInputs;
    bool m_ReusedLock = false;
    // PK.1 workspaces (D-B20): `root` is the workspace root (where agni.lock
    // lives) and `members` the ids of its member packages, root package first;
    // empty outside a workspace. A graph resolve returns for a member holds only
    // what that member reaches. `virtual_root`: the command ran at a workspace
    // root without a `[package]` (only fetch / update apply there).
    std::vector<std::string> m_Members = {};
    bool m_VirtualRoot = false;
    std::vector<std::string> m_Warnings = {};
    Graph() = default;
    Graph(const Graph&) = default;
    auto operator=(const Graph&) -> Graph& = default;
};

} // namespace Agni::Project
