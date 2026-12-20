#ifndef AGNI_SRC_PACKAGE_PACKAGE_GRAPH_H_
#define AGNI_SRC_PACKAGE_PACKAGE_GRAPH_H_

#include <string>
#include <filesystem>
#include <map>
#include <vector>
#include <memory>

#include "package/c_inputs.h"

namespace crux::project {

struct Dependency {
    std::filesystem::path path; // the selected directory (a git checkout's cache directory for git sources)
    std::filesystem::path logical_path; // un-dereferenced logical directory for non-git path sources
    std::string version;
    // RF2.c PK.1 & G0.1: `{ git = URL, rev|tag|branch|version = ... }` sources, and path sources
    // inside a fetched checkout (`subdir` = the directory in it). All empty for other path sources.
    std::string git = {}, rev = {}, subdir = {};
    std::string git_rev_spec = {}, git_tag = {}, git_branch = {}, git_package = {},
                resolved_tag = {};
    // G0.2: registry dependency source fields (`foo = "^1.2"` or `{ version = ..., registry = ...
    // }`).
    std::string registry = {}, registry_package = {}, archive_sha256 = {};
    // H5.3a slice 2: `features = [..]` / `default_features = false` of the requirement.
    std::vector<std::string> features = {};
    bool default_features = true;
    bool is_git_source = false;
    bool is_registry_source = false;
};

struct ProjectInputs;


struct Package {
    std::string id, name, version, declaration;
    // R6a.9e: `[c-import.<name>]` tables of this package, by name (root package only builds them).
    std::map<std::string, CImport> c_imports;
    // VG G3a (PK.2): `[c-source.<name>]` host C / C++ tables (root or dependency package).
    std::map<std::string, CSource> c_sources;
    // G0.3 Phase 2A: declarative `[c-interop]` manifest config (root or dependency package;
    // dependencies stay strictly package-confined without ${ENV} or pkg_config).
    CInteropSpec c_interop;
    std::filesystem::path root, logical_root, source_root, entry;
    // RF2.c PK.1 & G0.1: set when the package lies in a git checkout (`source = "git"` row);
    // `subdir` is its directory inside the checkout (empty at the checkout root).
    std::string git, rev, checksum, subdir;
    std::vector<std::string> git_tags, git_branches;
    // G0.2: set when the package comes from a package registry (`source = "registry"` row).
    std::string registry, archive_sha256;
    std::map<std::string, Dependency> requirements;
    std::map<std::string, std::string> dependencies;
    // H1.3a: `[profile.dev]` / `[profile.release]` `debug` (none|lines|full; empty = unset).
    // Only the root package's profiles apply (like Cargo); not a resolution input (lock unchanged).
    std::string debug_dev, debug_release;
    // H1.5 slice 5c: `sanitize` (a compiler sanitizer set name, normalized, or `none`; empty =
    // unset).
    std::string sanitize_dev, sanitize_release;
    // P2 a6 (D-P2.35): `opt-level = 0 | 1 | 2 | 3` (-1 = unset: dev 0, release 2).
    int opt_level_dev = -1, opt_level_release = -1;
    // R10.3: `[profile.dev]` / `[profile.release]` `lto` (`off` | `thin`; empty = unset -> off).
    std::string lto_dev, lto_release;
    // R6a.8 (D988): `[target.<alias>] libraries = [..]`: target name -> system libraries, in
    // manifest order. A resolution input only when present (other locks keep their digest).
    std::map<std::string, std::vector<std::string>> libraries;
    // CI.2 (project-link-inputs.md): `[target.<alias>] library-dirs = [..]`: target name ->
    // package-relative directories (syntax checked at parse; confined + resolved at build by
    // resolve_link_inputs). A resolution input only when present.
    std::map<std::string, std::vector<std::string>> library_dirs;
    // H5.2: `[target.<alias>] cpu = ".."` / `features = ["+a", "-b"]` (root package only,
    // D-H5.3; checked against the target's table). Build inputs, not resolution inputs.
    std::map<std::string, std::string> cpus;
    std::map<std::string, std::vector<std::string>> target_features;
    // H5.3a: `[features]`: name -> what it enables (`feature` or `dep/feature`, dep = a
    // `[dependencies]` key); `default` kept apart. Every package's set resolves (slice 2).
    std::map<std::string, std::vector<std::string>> features;
    std::vector<std::string> default_features;
    // H5.3a: `[profile.<custom>] inherits = "dev" | "release"` (root package only, D-H5.7).
    std::map<std::string, std::string> profile_inherits;
    // RF2.a2 (history.md#library-output, D-C379): `[lib] kind = "shared" | "static"`, optional
    // `name` (file stem, default: the package name) and `header` (RF2.b, a contained `.h` path;
    // empty = none). Empty `lib_kind` = no [lib] table. Root package only builds it; a build input,
    // not a resolution input.
    std::string lib_kind, lib_name;
    std::filesystem::path lib_header;
    // RF2.d.5 (F-040): `[lib] deny-panic-from = ["sym", ..]` (C symbols, at most
    // max_panic_entries) and `panic-allowlist = "file"` (contained path): `agni check|build`
    // forward them as compiler options --deny-panic-from / --panic-allowlist when no flag is given.
    std::vector<std::string> lib_deny_panic_from;
    std::filesystem::path lib_panic_allowlist;
    // Configurable build directory and post-build copy destination (`[build] dir` / `copy_to`).
    // Root/entry package only (build inputs, not resolution inputs).
    std::string build_dir, copy_to;
    std::filesystem::path build_dir_path, copy_to_path;
    std::vector<std::filesystem::path> build_env_bases;
    Package() = default;
    Package(const Package&) = default;
    Package& operator=(const Package&) = default;
};
struct Graph {
    std::filesystem::path root;
    std::filesystem::path logical_root;
    std::string entry;
    std::map<std::string, Package> packages;
    // Opaque application inputs follow the resolved package identity, including
    // lock reuse. They are never part of dependency resolution or serialized.
    std::map<std::string, std::shared_ptr<const ProjectInputs>> project_inputs;
    bool reused_lock = false;
    // PK.1 workspaces (D-B20): `root` is the workspace root (where agni.lock lives) and `members`
    // the ids of its member packages, root package first; empty outside a workspace. A graph
    // resolve returns for a member holds only what that member reaches. `virtual_root`: the
    // command ran at a workspace root without a `[package]` (only fetch / update apply there).
    std::vector<std::string> members = {};
    bool virtual_root = false;
    std::vector<std::string> warnings = {};
    Graph() = default;
    Graph(const Graph&) = default;
    Graph& operator=(const Graph&) = default;
};

}  // namespace crux::project

#endif  // AGNI_SRC_PACKAGE_PACKAGE_GRAPH_H_
