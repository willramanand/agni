#include "package/manifest.h"

#include "project.hpp"
#include "git_source.hpp"
#include "noop.hpp"
#include "package/manifest_section.h"
#include "registry_source.hpp"
#include "support/fingerprint.h"
#include "toml_include.hpp"
#include <algorithm>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "package/c_import_table.h"
#include "package/c_interop_table.h"
#include "package/c_source_table.h"
#include "package/dependency_choice.h"
#include "package/diagnostic.h"
#include "package/document.h"
#include "package/manifest_path_options.h"
#include "package/paths.h"
#include "package/workspace.h"
#include "target.hpp"
#include <filesystem>
#include <system_error>

namespace crux::project::internal {
namespace {

void CheckPackageName(std::string_view name) {
    if (!std::all_of(name.begin(), name.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                   c == '_' || c == '-';
        })) {
        FailPackage("PKG0001", "package names use ASCII letters, digits, '_' or '-'; import aliases are "
                        "explicit dependency keys");
    }
}


} // namespace
} // namespace crux::project::internal

namespace crux::project::internal {

Package ReadPackage(GitFetch git_fetch, const fs::path& root, const fs::path& workspace,
                   const fs::path& logical_root, const fs::path& workspace_logical,
                   const toml::table* replacement,
                   const GitResolverFn* git_resolver, bool resolve_dependencies,
                   const RegistryResolverFn* registry_resolver,
                   std::shared_ptr<const ProjectInputs>* application_inputs) {
    auto data = replacement ? *replacement : ReadDocument(RequiredManifestIn(root));
    for (const auto& [key, unused] : data) {
        (void)unused;
        if (key.str() != "package" && key.str() != "dependencies" && key.str() != "tool" &&
            key.str() != "native" && key.str() != "profile" && key.str() != "target" &&
            key.str() != "c-import" && key.str() != "c-interop" && key.str() != "c-source" &&
            key.str() != "features" && key.str() != "lib" && key.str() != "workspace" &&
            key.str() != kProjectSection.name && key.str() != "build") { // D-B20
            FailPackage("PKG0901", "unsupported manifest section: " + ShownKey(key.str()) +
                                "; arbitrary hooks are not executed");
        }
    }
    Package package;
    ParseBuildTable(data, fs::canonical(root), package);
    auto inputs =
        ReadProjectInputs(data, root, workspace, {RequireString, ContainedPath, CImportIdentifier});
    if (application_inputs) {
        *application_inputs = std::move(inputs);
    }
    // RF2.a2 (history.md#library-output): `[lib]`. Untrusted input: the three keys only, `kind` one
    // of two words, `name` a bounded file stem ([A-Za-z0-9_-], <= 64), `header` a contained `.h`
    // path; values are never echoed.
    if (data.contains("lib")) {
        const auto* lib = data["lib"].as_table();
        if (!lib) {
            FailPackage("PKG0001", "[lib] must be a table");
        }
        for (const auto& [field, value] : *lib) {
            const auto* text = value.as_string();
            if (field.str() != "kind" && field.str() != "name" && field.str() != "header" &&
                field.str() != "deny-panic-from" && field.str() != "panic-allowlist") {
                FailPackage("PKG0001",
                     "[lib] takes kind, name, header, deny-panic-from and panic-allowlist only");
            }
            if (field.str() == "deny-panic-from") {
                // F-040: untrusted input: bounded count, C identifiers only, never echoed.
                const auto* list = value.as_array();
                if (!list || list->size() > max_panic_entries) {
                    FailPackage("PKG0001", "[lib] deny-panic-from must be an array of at most " +
                                        std::to_string(max_panic_entries) + " C symbols");
                }
                for (const auto& item : *list) {
                    const auto* symbol = item.as_string();
                    if (!symbol || !valid_c_symbol(symbol->get())) {
                        FailPackage("PKG0001", "[lib] deny-panic-from entries are `export C fn` "
                                        "symbols (C identifiers, at most 255 characters)");
                    }
                    auto& entries = package.lib_deny_panic_from;
                    if (std::find(entries.begin(), entries.end(), symbol->get()) == entries.end()) {
                        entries.push_back(symbol->get());
                    }
                }
                continue;
            }
            if (!text) {
                FailPackage("PKG0001", "[lib] " + std::string(field.str()) + " must be a string");
            }
            const std::string& v = text->get();
            if (field.str() == "kind") {
                if (v != "shared" && v != "static" && v != "reloadable") {
                    FailPackage("PKG0001", "[lib] kind must be \"shared\", \"static\", or \"reloadable\"");
                }
                package.lib_kind = v;
            } else if (field.str() == "name") {
                const bool valid =
                    !v.empty() && v.size() <= 64 && std::all_of(v.begin(), v.end(), [](char c) {
                        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                               (c >= '0' && c <= '9') || c == '_' || c == '-';
                    });
                if (!valid) {
                    FailPackage("PKG0001", "[lib] name must be 1-64 letters, digits, '_' or '-'");
                }
                package.lib_name = v;
            } else if (field.str() == "panic-allowlist") {
                if (v.empty() || v.size() > 4096) {
                    FailPackage("PKG0001", "[lib] panic-allowlist must be a relative file path");
                }
                package.lib_panic_allowlist = ContainedPath(root, v);
            } else {
                if (v.size() > 4096 || !v.ends_with(".h")) {
                    FailPackage("PKG0001", "[lib] header must be a relative .h path");
                }
                package.lib_header = ContainedPath(root, v);
            }
        }
        if (package.lib_kind.empty()) {
            FailPackage("PKG0001", "[lib] needs kind = \"shared\", \"static\", or \"reloadable\"");
        }
    }
    // R6a.8 (D988): `[target.<alias>] libraries = ["user32"]`. Untrusted input: known target
    // names only, the keys below, bare library names (valid_link_library: never a linker flag or a
    // path), at most max_link_libraries per target, no repeats. Values are never echoed.
    if (data.contains("target")) {
        const auto* targets = data["target"].as_table();
        if (!targets) {
            FailPackage("PKG0001", "[target] must be a table of [target.<name>] tables");
        }
        std::string known;
        for (const auto& description : target_descriptions()) {
            known += (known.empty() ? "" : ", ") + std::string(description.name);
        }
        for (const auto& [name, node] : *targets) {
            if (!find_target(name.str())) {
                FailPackage("PKG0001", "unknown target in [target.*]; targets are " + known);
            }
            const std::string where = "[target." + std::string(name.str()) + "]";
            const auto* table = node.as_table();
            if (!table) {
                FailPackage("PKG0001", where + " must be a table");
            }
            for (const auto& [field, value] : *table) {
                if (field.str() == "cpu") {
                    // H5.2: a known CPU of that target; values are never echoed.
                    const auto* cpu = value.as_string();
                    const auto error =
                        cpu ? target_config_error(*find_target(name.str()), cpu->get(), {})
                            : std::string("must be a string");
                    if (!error.empty()) {
                        auto message = where;
                        message.append(" cpu: ").append(error);
                        FailPackage("PKG0001", message);
                    }
                    package.cpus[std::string(name.str())] = cpu->get();
                    continue;
                }
                if (field.str() == "features") {
                    // H5.2: `+name` / `-name` changes of known features, bounded.
                    const auto* list = value.as_array();
                    if (!list || list->size() > max_target_feature_changes) {
                        FailPackage("PKG0001", where + " features must be an array of at most " +
                                            std::to_string(max_target_feature_changes) +
                                            " `+name` / `-name` strings");
                    }
                    std::vector<std::string> changes;
                    for (const auto& entry : *list) {
                        const auto* change = entry.as_string();
                        if (!change) {
                            FailPackage("PKG0001", where + " features holds `+name` / `-name` strings");
                        }
                        changes.push_back(change->get());
                    }
                    if (const auto error =
                            target_config_error(*find_target(name.str()), {}, changes);
                        !error.empty()) {
                        auto message = where;
                        message.append(" features: ").append(error);
                        FailPackage("PKG0001", message);
                    }
                    package.target_features[std::string(name.str())] = std::move(changes);
                    continue;
                }
                if (field.str() == "library-dirs") {
                    // CI.2: package-relative directories, syntax only here (`check` passes
                    // before the library is built); resolve_link_inputs confines them.
                    const auto* list = value.as_array();
                    if (!list || list->size() > max_library_dirs) {
                        FailPackage("PKG0001", where + " library-dirs must be an array of at most " +
                                            std::to_string(max_library_dirs) +
                                            " package-relative directories");
                    }
                    if (list->empty()) {
                        continue;
                    }
                    auto& dirs = package.library_dirs[std::string(name.str())];
                    for (size_t i = 0; i < list->size(); ++i) {
                        const auto* entry = (*list)[i].as_string();
                        const std::string at = where + " library-dirs[" + std::to_string(i) + "]";
                        if (!entry || !ValidLibraryDir(entry->get())) {
                            FailPackage("PKG0001",
                                 at +
                                     " must be a package-relative directory: '/'-separated "
                                     "segments of ASCII letters, digits, '_', '.', '+' or '-', "
                                     "no '.' or '..' segment, not starting with '-', 1 to " +
                                     std::to_string(max_library_dir_bytes) + " bytes");
                        }
                        if (std::find(dirs.begin(), dirs.end(), entry->get()) != dirs.end()) {
                            FailPackage("PKG0001", at + " repeats an earlier directory");
                        }
                        dirs.push_back(entry->get());
                    }
                    continue;
                }
                if (field.str() != "libraries") {
                    FailPackage("PKG0001", where + " supports only the libraries, library-dirs, cpu and "
                                            "features keys");
                }
                const auto* list = value.as_array();
                if (!list) {
                    FailPackage("PKG0001", where + " libraries must be an array of library names");
                }
                if (list->size() > max_link_libraries) {
                    FailPackage("PKG0001", where + " libraries holds at most " +
                                        std::to_string(max_link_libraries) + " names");
                }
                if (list->empty()) {
                    continue; // HX1.7 (L313): names nothing -> no entry, lock digest unchanged
                }
                auto& names = package.libraries[std::string(name.str())];
                for (size_t i = 0; i < list->size(); ++i) {
                    const auto* entry = (*list)[i].as_string();
                    const std::string at = where + " libraries[" + std::to_string(i) + "]";
                    if (!entry || !valid_link_library(entry->get())) {
                        FailPackage("PKG0001", at +
                                            " must be a bare library name: ASCII letters, "
                                            "digits, '_', '.', '+' or '-', 1 to " +
                                            std::to_string(max_link_library_name) +
                                            " bytes, not starting with '-' or '.'");
                    }
                    if (std::find(names.begin(), names.end(), entry->get()) != names.end()) {
                        FailPackage("PKG0001", at + " repeats an earlier library");
                    }
                    names.push_back(entry->get());
                }
            }
        }
    }
    if (data.contains("c-import")) {
        // D-C288: only the root package builds c-imports (attach_c_imports / generate_c_imports
        // act on the entry); a dependency that declared one would fail later as an unresolved
        // import, so it is a config error here.
        if (fs::canonical(root) != fs::canonical(workspace)) {
            FailPackage("PKG0001", "[c-import] is allowed only in the root package (slice 1); "
                            "dependency at " +
                                root.string() + " declares it");
        }
        package.c_imports = CImports(*data["c-import"].node(), fs::canonical(root));
    }
    if (data.contains("c-interop")) {
        const bool is_root = fs::canonical(root) == fs::canonical(workspace);
        package.c_interop = CInteropFromToml(*data["c-interop"].node(), is_root);
    }
    if (data.contains("c-source")) {
        package.c_sources = CSourcesFromToml(*data["c-source"].node());
    }
    const auto* declaration = data["package"].as_table();
    if (!declaration) {
        FailPackage("PKG0001", "manifest requires [package]");
    }
    if (declaration->contains("build") || declaration->contains("hooks")) {
        FailPackage("PKG0901", "ordinary packages cannot execute arbitrary build hooks");
    }
    package.root = fs::canonical(root);
    package.logical_root =
        logical_root.empty() ? NormalizeLogical(package.root) : NormalizeLogical(logical_root);
    const fs::path ws_logical = workspace_logical.empty() ? NormalizeLogical(workspace)
                                                          : NormalizeLogical(workspace_logical);
    package.name = RequireString(*declaration, "name");
    package.version = RequireString(*declaration, "version");
    CheckPackageName(package.name);
    // H1.3a: `[profile.dev|release] debug = "none|lines|full"`. Untrusted input: only the two
    // profile names and the one key are accepted, the value is one of three fixed spellings (the
    // value itself is never echoed: the diagnostic names the profile only).
    if (data.contains("profile")) {
        const auto* profiles = data["profile"].as_table();
        if (!profiles) {
            FailPackage("PKG0001", "[profile] must be a table of [profile.dev] / [profile.release]");
        }
        if (profiles->size() > crux::max_build_features) {
            FailPackage("PKG0001", "[profile] declares more than " +
                                std::to_string(crux::max_build_features) + " profiles");
        }
        for (const auto& [name, node] : *profiles) {
            const bool dev = name.str() == "dev";
            if (!dev && name.str() != "release") {
                // H5.3a (D-H5.7): a custom profile names only what it inherits. The name and
                // value are never echoed.
                const auto* custom = node.as_table();
                const auto* inherits =
                    custom && custom->size() == 1 ? (*custom)["inherits"].as_string() : nullptr;
                if (!crux::valid_build_name(name.str()) || !inherits ||
                    (inherits->get() != "dev" && inherits->get() != "release")) {
                    FailPackage("PKG0001", "a custom [profile.<name>] (name: lowercase ASCII letters, "
                                    "digits, '_' or '-', at most 64 bytes) takes exactly "
                                    "inherits = \"dev\" or \"release\"");
                }
                package.profile_inherits[std::string(name.str())] = inherits->get();
                continue;
            }
            const auto* profile = node.as_table();
            if (!profile) {
                FailPackage("PKG0001", "[profile." + std::string(name.str()) + "] must be a table");
            }
            for (const auto& [field, value] : *profile) {
                if (field.str() == "sanitize") {
                    // H1.5 slice 5c (D515): a compiler sanitizer set name or `none`; value never
                    // echoed.
                    const auto* text = value.as_string();
                    const auto set = text ? sanitizer_set(text->get()) : std::nullopt;
                    if (!text || (!set && text->get() != "none")) {
                        FailPackage("PKG0001", "[profile." + std::string(name.str()) +
                                            "] sanitize must be " + sanitizer_choices(true, true));
                    }
                    (dev ? package.sanitize_dev : package.sanitize_release) =
                        set ? *set : std::string("none");
                    continue;
                }
                if (field.str() == "opt-level") {
                    // P2 a6 (D-P2.35): the code generator's level; value never echoed.
                    const auto* number = value.as_integer();
                    if (!number || number->get() < 0 || number->get() > 3) {
                        FailPackage("PKG0001", "[profile." + std::string(name.str()) +
                                            "] opt-level must be 0, 1, 2 or 3");
                    }
                    (dev ? package.opt_level_dev : package.opt_level_release) =
                        static_cast<int>(number->get());
                    continue;
                }
                if (field.str() == "lto") {
                    // R10.3 / L4.7 A6: `"off"`, `"full"`, or alias `"thin"`; value never echoed.
                    const auto* text = value.as_string();
                    if (!text ||
                        (text->get() != "off" && text->get() != "full" && text->get() != "thin")) {
                        FailPackage("PKG0001", "[profile." + std::string(name.str()) +
                                            "] lto must be \"off\", \"full\" or \"thin\"");
                    }
                    (dev ? package.lto_dev : package.lto_release) = text->get();
                    continue;
                }
                if (field.str() != "debug") {
                    FailPackage("PKG0001", "[profile." + std::string(name.str()) +
                                        "] supports only the debug, lto, opt-level and sanitize "
                                        "keys");
                }
                const auto* level = value.as_string();
                if (!level ||
                    (level->get() != "none" && level->get() != "lines" && level->get() != "full")) {
                    FailPackage("PKG0001", "[profile." + std::string(name.str()) +
                                        "] debug must be \"none\", \"lines\" or \"full\"");
                }
                (dev ? package.debug_dev : package.debug_release) = level->get();
            }
        }
    }
    // H5.3a slice 1: `[features]` (spec 16 rule 4). Untrusted input: bounded counts
    // (D-H5.5), names checked by spelling, entries must name declared features; names and
    // values are never echoed.
    if (data.contains("features")) {
        const auto* table = data["features"].as_table();
        if (!table) {
            FailPackage("PKG0001", "[features] must be a table of name = [features]");
        }
        if (table->size() > crux::max_build_features) {
            FailPackage("PKG0001", "[features] declares more than " +
                                std::to_string(crux::max_build_features) + " features");
        }
        for (const auto& [name, node] : *table) {
            const auto* list = node.as_array();
            const bool is_default = name.str() == "default";
            if (!list || (!is_default && !crux::valid_build_name(name.str()))) {
                FailPackage("PKG0001", "a [features] entry is name = [\"feature\", ..] with a name of "
                                "lowercase ASCII letters, digits, '_' or '-', at most 64 bytes");
            }
            if (list->size() > crux::max_build_features) {
                FailPackage("PKG0001", "a [features] entry lists more than " +
                                    std::to_string(crux::max_build_features) + " features");
            }
            std::vector<std::string> entries;
            for (const auto& item : *list) {
                const auto* text = item.as_string();
                // H5.3a slice 2: `feature` of this package or `dep/feature` of a dependency
                // (one level; the dependency key and its feature are checked below / at
                // resolution).
                const auto slash = text ? text->get().find('/') : std::string::npos;
                if (!text || (slash == std::string::npos
                                  ? !crux::valid_build_name(text->get())
                                  : !valid_alias(text->get().substr(0, slash)) ||
                                        !crux::valid_build_name(text->get().substr(slash + 1)))) {
                    FailPackage("PKG0001", "[features] entries are \"feature\" or \"dependency/feature\" "
                                    "(lowercase ASCII letters, digits, '_' or '-', at most 64 "
                                    "bytes)");
                }
                entries.push_back(text->get());
            }
            (is_default ? package.default_features : package.features[std::string(name.str())]) =
                std::move(entries);
        }
        auto declared = [&](const std::vector<std::string>& entries) {
            for (const auto& entry : entries) {
                if (entry.find('/') == std::string::npos && !package.features.contains(entry)) {
                    FailPackage("PKG0001", "a [features] entry names a feature [features] does not "
                                    "declare");
                }
            }
        };
        declared(package.default_features);
        for (const auto& [unused, entries] : package.features) {
            declared(entries);
        }
    }
    package.source_root =
        ContainedPath(root, (*declaration)["source_root"].value_or(std::string{"src"}));
    std::string entry = (*declaration)["entry"].value_or(std::string{});
    if (entry.empty()) {
        entry = "src/lib.agni";
        for (const std::string stem : {"src/main", "src/lib"}) {
            if (fs::is_regular_file(root / (stem + ".agni"))) {
                entry = stem + ".agni";
                break;
            }
        }
    }
    package.entry = ContainedPath(root, entry);
    std::error_code entry_error;
    if (!fs::is_regular_file(package.entry, entry_error)) {
        FailPackage("PKG0002", "missing package entry: " + package.entry.string());
    }
    if (package.entry.extension() != ".agni") {
        FailPackage("PKG0003", "package entries require .agni sources");
    }
    if (data.contains("native")) {
        FailPackage("PKG0901", "native recipes are being integrated; foreign-call/binding execution "
                        "remains unsupported");
    }
    if (!resolve_dependencies) {
        return package;
    }
    toml::table resolution{{"name", package.name},
                           {"version", package.version},
                           {"source_root", PortablePath(package.source_root, root)},
                           {"entry", PortablePath(package.entry, root)}};
    toml::table requirements;
    if (const auto* dependencies = data["dependencies"].as_table()) {
        const bool in_registry_pkg = registry_origin(package.root) != nullptr;
        for (const auto& [key, node] : *dependencies) {
            std::string alias{key.str()};
            const auto* requirement = node.as_table();
            const auto* shorthand = node.as_string();
            RequireDependencyAlias(alias);
            if (!requirement && !shorthand) {
                FailPackage("PKG0004", "dependency keys must be explicit source identifiers with a local "
                                "path table or version requirement: " +
                                    ShownKey(alias));
            }
            if (requirement) {
                for (const auto& [field, unused] : *requirement) {
                    (void)unused;
                    if (field.str() != "path" && field.str() != "version" &&
                        field.str() != "features" && field.str() != "default_features" &&
                        field.str() != "git" && field.str() != "rev" && field.str() != "tag" &&
                        field.str() != "branch" && field.str() != "subdir" &&
                        field.str() != "package" && field.str() != "registry") {
                        FailPackage("PKG0901", "only path, git, and registry sources are supported; "
                                        "unsupported field: " +
                                            ShownKey(field.str()));
                    }
                }
            }
            Dependency dependency;
            toml::table locked;
            const bool is_git = requirement && requirement->contains("git");
            const bool is_path = requirement && requirement->contains("path");
            if (requirement && requirement->contains("registry") && (is_git || is_path)) {
                FailPackage("PKG0001",
                     "[dependencies] " + alias + " cannot mix registry with path or git sources");
            }
            if (in_registry_pkg && (is_git || is_path)) {
                FailPackage("PKG0001", "published registry package '" + package.name +
                                    "' cannot declare path or git dependencies ('" + alias + "')");
            }
            if (is_git) {
                // RF2.c PK.1 & G0.1: untrusted URL / ref selectors / monorepo selectors.
                if (is_path) {
                    FailPackage("PKG0001",
                         "[dependencies] " + alias + " names both a path and a git source");
                }
                GitDepSpec spec;
                spec.url = RequireString(*requirement, "git");
                if (!valid_git_url(spec.url)) {
                    FailPackage("PKG0001", "[dependencies] " + alias +
                                        " git URL must use https://, ssh://, file://, or "
                                        "user@host:path, <= 2048 bytes of safe printable ASCII "
                                        "without spaces, '\\', brackets, or leading '-'");
                }
                if (const auto here = git_location(root);
                    here && !here->source->url.starts_with("file://") &&
                    spec.url.starts_with("file://")) {
                    FailPackage("PKG0001", "[dependencies] " + alias +
                                        " inside a remote git package cannot depend on a file:// "
                                        "repository");
                }
                int ref_count = 0;
                if (requirement->contains("rev")) {
                    spec.rev = RequireString(*requirement, "rev");
                    if (!valid_git_rev_spec(spec.rev)) {
                        FailPackage("PKG0001", "[dependencies] " + alias +
                                            " rev must be a 7- to 64-digit lower-case hex commit "
                                            "hash");
                    }
                    ++ref_count;
                }
                if (requirement->contains("tag")) {
                    spec.tag = RequireString(*requirement, "tag");
                    if (!valid_git_ref(spec.tag)) {
                        FailPackage("PKG0001", "[dependencies] " + alias +
                                            " tag must be 1..256 bytes of safe printable ASCII "
                                            "without whitespace, '..', or leading '-'");
                    }
                    ++ref_count;
                }
                if (requirement->contains("branch")) {
                    spec.branch = RequireString(*requirement, "branch");
                    if (!valid_git_ref(spec.branch)) {
                        FailPackage("PKG0001", "[dependencies] " + alias +
                                            " branch must be 1..256 bytes of safe printable ASCII "
                                            "without whitespace, '..', or leading '-'");
                    }
                    ++ref_count;
                }
                if (requirement->contains("version")) {
                    spec.version = RequireString(*requirement, "version");
                    if (!valid_semver_req(spec.version)) {
                        FailPackage("PKG0001", "[dependencies] " + alias +
                                            " version must be a valid semver requirement "
                                            "(1..256 bytes, no '..', no leading '-', no control "
                                            "bytes)");
                    }
                    ++ref_count;
                }
                if (ref_count != 1) {
                    FailPackage("PKG0001", "[dependencies] " + alias +
                                        " git dependency requires exactly one of rev, tag, "
                                        "branch, or version");
                }
                if (requirement->contains("subdir") && requirement->contains("package")) {
                    FailPackage("PKG0001", "[dependencies] " + alias +
                                        " git dependency cannot specify both subdir and package");
                }
                if (requirement->contains("subdir")) {
                    spec.subdir = RequireString(*requirement, "subdir");
                    if (!valid_git_subdir(spec.subdir)) {
                        FailPackage("PKG0001", "[dependencies] " + alias +
                                            " subdir must be a safe package-relative path (1..256 "
                                            "bytes, no '..', whitespace, '\\', ':', or leading "
                                            "'-')");
                    }
                }
                if (requirement->contains("package")) {
                    spec.package = RequireString(*requirement, "package");
                    if (!valid_git_package_name(spec.package)) {
                        FailPackage("PKG0001", "[dependencies] " + alias +
                                            " package must be a valid package name (1..256 bytes "
                                            "of [A-Za-z0-9_-], no '..' or leading '-')");
                    }
                }
                GitResolvedChoice chosen;
                if (git_resolver) {
                    auto resolved = (*git_resolver)(package.name, alias, spec);
                    if (!resolved) {
                        return package; // caller signalled stale lock
                    }
                    chosen = std::move(*resolved);
                } else {
                    if (!spec.rev.empty()) {
                        chosen.rev = git_resolve_short_rev(spec.url, spec.rev, git_fetch);
                    } else if (!spec.tag.empty()) {
                        chosen.rev = git_resolve_tag(spec.url, spec.tag, git_fetch);
                        chosen.resolved_tag = spec.tag;
                    } else if (!spec.branch.empty()) {
                        chosen.rev = git_resolve_branch(spec.url, spec.branch, git_fetch);
                    } else {
                        const auto tags = git_list_tags(spec.url, git_fetch);
                        const auto picked =
                            select_semver_tag(tags, {spec.version}, spec.package, spec.subdir);
                        if (!picked) {
                            FailPackage("PKG0002", "no tag in " + spec.url +
                                                " matches version requirement '" + spec.version +
                                                "'");
                        }
                        chosen.rev = picked->rev;
                        chosen.resolved_tag = picked->tag;
                    }
                }
                const fs::path checkout = git_checkout(spec.url, chosen.rev, git_fetch);
                fs::path selected;
                std::string actual_subdir;
                if (chosen.has_subdir) {
                    selected =
                        chosen.subdir.empty() ? checkout : ContainedPath(checkout, chosen.subdir);
                    actual_subdir = chosen.subdir;
                } else if (!spec.subdir.empty()) {
                    selected = ContainedPath(checkout, spec.subdir);
                    std::error_code dir_err;
                    if (!fs::is_directory(selected, dir_err)) {
                        FailPackage("PKG0002", "git dependency subdir '" + spec.subdir +
                                            "' does not exist in " + spec.url);
                    }
                    actual_subdir = spec.subdir;
                } else if (!spec.package.empty()) {
                    selected = LocateGitPackage(checkout, spec.package, spec.url);
                    actual_subdir =
                        selected == checkout ? std::string{} : PortablePath(selected, checkout);
                } else {
                    selected = checkout;
                }
                dependency = Dependency{selected,    selected,      spec.version,       spec.url,
                                        chosen.rev,  actual_subdir, spec.rev,           spec.tag,
                                        spec.branch, spec.package,  chosen.resolved_tag};
                dependency.is_git_source = true;
                if (!spec.rev.empty() && valid_git_rev(spec.rev) && spec.subdir.empty() &&
                    spec.package.empty()) {
                    locked = toml::table{{"git", spec.url}, {"rev", spec.rev}, {"version", ""}};
                } else {
                    locked = toml::table{{"git", spec.url}};
                    if (!spec.rev.empty()) {
                        locked.insert("rev", spec.rev);
                    }
                    if (!spec.tag.empty()) {
                        locked.insert("tag", spec.tag);
                    }
                    if (!spec.branch.empty()) {
                        locked.insert("branch", spec.branch);
                    }
                    if (!spec.version.empty()) {
                        locked.insert("version", spec.version);
                    }
                    if (!spec.subdir.empty()) {
                        locked.insert("subdir", spec.subdir);
                    }
                    if (!spec.package.empty()) {
                        locked.insert("package", spec.package);
                    }
                }
            } else if (!is_path) {
                // G0.2: registry dependency (`alias = "^1.0"` or `{ version = ..., registry = ...,
                // package = ... }`).
                std::string req_version;
                std::string raw_registry;
                std::string pkg_name = alias;
                if (shorthand) {
                    req_version = shorthand->get();
                } else {
                    for (const char* git_only : {"rev", "tag", "branch", "subdir"}) {
                        if (requirement->contains(git_only)) {
                            FailPackage("PKG0001", std::string("[dependencies] ") + alias + " " +
                                                git_only + " needs a git source");
                        }
                    }
                    req_version = RequireString(*requirement, "version");
                    if (requirement->contains("registry")) {
                        raw_registry = RequireString(*requirement, "registry");
                    }
                    if (requirement->contains("package")) {
                        pkg_name = RequireString(*requirement, "package");
                    }
                }
                if (!valid_semver_req(req_version)) {
                    FailPackage("PKG0001",
                         "[dependencies] " + alias + " version must be a valid semver requirement");
                }
                if (!valid_registry_package_name(pkg_name)) {
                    FailPackage("PKG0001", "[dependencies] " + alias +
                                        " package must be a valid registry package name");
                }
                const bool remote_cfg =
                    (registry_resolver == nullptr) && (git_fetch == GitFetch::allowed);
                const RegistryConfig reg_cfg = resolve_registry_config(
                    workspace, raw_registry, git_fetch == GitFetch::offline, remote_cfg);
                RegistryDepSpec spec{reg_cfg.canonical_url, pkg_name, req_version};
                RegistryResolvedChoice chosen;
                if (registry_resolver) {
                    auto resolved = (*registry_resolver)(package.name, alias, spec);
                    if (!resolved) {
                        return package; // caller signalled stale / restart
                    }
                    chosen = std::move(*resolved);
                } else {
                    const auto versions =
                        fetch_sparse_index(reg_cfg, pkg_name, git_fetch != GitFetch::allowed);
                    const RegistryIndexVersion* best = nullptr;
                    std::optional<SemVer> best_sv;
                    for (const auto& v : versions) {
                        if (v.yanked) {
                            continue;
                        }
                        const auto sv = parse_semver(v.vers);
                        if (sv && semver_req_matches(*sv, req_version) &&
                            (!best_sv || *sv > *best_sv)) {
                            best = &v;
                            best_sv = *sv;
                        }
                    }
                    if (!best) {
                        std::string msg = "no non-yanked version of registry package '";
                        msg += pkg_name;
                        msg += "' matches '";
                        msg += req_version;
                        msg += '\'';
                        FailPackage("PKG0002", msg);
                    }
                    chosen = {best->vers, best->cksum, best->tree_blake3, reg_cfg};
                }
                const fs::path checkout =
                    registry_checkout(chosen.cfg, pkg_name, chosen.version, chosen.archive_sha256,
                                      chosen.tree_blake3, git_fetch);
                dependency = Dependency{checkout, checkout, req_version};
                dependency.registry = chosen.cfg.canonical_url;
                dependency.registry_package = pkg_name;
                dependency.archive_sha256 = chosen.archive_sha256;
                dependency.is_registry_source = true;
                locked = toml::table{{"registry", chosen.cfg.canonical_url},
                                     {"package", pkg_name},
                                     {"version", req_version}};
            } else {
                for (const char* git_only : {"rev", "tag", "branch", "subdir", "package"}) {
                    if (requirement->contains(git_only)) {
                        FailPackage("PKG0001", std::string("[dependencies] ") + alias + " " + git_only +
                                            " needs a git source");
                    }
                }
                auto version = (*requirement)["version"].value_or(std::string{});
                auto path = RequireString(*requirement, "path");
                fs::path selected;
                fs::path logical_selected;
                const auto here = git_location(root);
                if (here) {
                    // A fetched package's path dependencies stay inside its checkout, at any
                    // depth: a package nested in the checkout (checkout/sub) is held to the
                    // checkout root, not to its own directory (which would break sibling
                    // packages) and not to nothing (which would let it climb out).
                    if (fs::path(path).is_absolute()) {
                        FailPackage("PKG0001", "package source paths must be relative: " + path);
                    }
                    selected =
                        ContainedPath(here->checkout, (fs::path(here->subdir) / path).generic_string());
                    logical_selected = selected;
                }
                std::error_code selected_error;
                if (selected.empty()) {
                    const fs::path given(path);
                    if (given.is_absolute() || given.has_root_name() ||
                        given.has_root_directory()) {
                        selected = fs::weakly_canonical(given, selected_error);
                        logical_selected = selected;
                    } else {
                        logical_selected = NormalizeLogical(package.logical_root / given);
                        selected = fs::weakly_canonical(logical_selected, selected_error);
                        if (logical_selected.lexically_relative(package.logical_root).empty()) {
                            logical_selected = selected;
                        }
                    }
                }
                if (selected_error || !fs::is_directory(selected, selected_error)) {
                    FailPackage("PKG0002", "local dependency is unavailable: " +
                                        (selected_error ? path : selected.string()));
                }
                dependency = Dependency{selected, logical_selected, version};
                // A target inside a fetched checkout is identified by the checkout, never by
                // where the cache happens to sit on this machine.
                if (const auto target = git_location(selected)) {
                    dependency.git = target->source->url;
                    dependency.rev = target->source->rev;
                    dependency.subdir = target->subdir;
                }
                const std::string locked_dep_path =
                    here ? PortablePath(selected, root)
                         : PortablePath(logical_selected, package.logical_root);
                locked = toml::table{{"path", locked_dep_path}, {"version", version}};
            }
            // H5.3a slice 2: `features = [..]` / `default_features = false` request features of
            // the dependency (untrusted: bounded count, names by spelling, never echoed; whether
            // the dependency declares them is checked at resolution). Only a requirement that
            // sets them adds them to the declaration digest.
            if (requirement && requirement->contains("features")) {
                const auto* list = (*requirement)["features"].as_array();
                if (!list || list->size() > crux::max_build_features) {
                    FailPackage("PKG0001", "[dependencies] " + alias +
                                        " features must be an array of at most " +
                                        std::to_string(crux::max_build_features) + " names");
                }
                toml::array names;
                for (const auto& item : *list) {
                    const auto* name = item.as_string();
                    if (!name || !crux::valid_build_name(name->get())) {
                        FailPackage("PKG0001", "[dependencies] " + alias +
                                            " features name features of that package "
                                            "(lowercase ASCII letters, digits, '_' or '-', at "
                                            "most 64 bytes)");
                    }
                    dependency.features.push_back(name->get());
                    names.push_back(name->get());
                }
                locked.insert("features", std::move(names));
            }
            if (requirement && requirement->contains("default_features")) {
                const auto flag = (*requirement)["default_features"].value<bool>();
                if (!flag) {
                    FailPackage("PKG0001", "[dependencies] " + alias + " default_features is a boolean");
                }
                dependency.default_features = *flag;
                locked.insert("default_features", *flag);
            }
            package.requirements.emplace(alias, std::move(dependency));
            requirements.insert(alias, std::move(locked));
        }
    }
    // H5.3a slice 2: a `dep/feature` entry names a declared dependency key.
    auto dependency_keys = [&](const std::vector<std::string>& entries) {
        for (const auto& entry : entries) {
            if (const auto slash = entry.find('/');
                slash != std::string::npos &&
                !package.requirements.contains(entry.substr(0, slash))) {
                FailPackage("PKG0001", "a [features] entry names a dependency [dependencies] does not "
                                "declare");
            }
        }
    };
    dependency_keys(package.default_features);
    for (const auto& [unused, entries] : package.features) {
        dependency_keys(entries);
    }
    if (!package.features.empty() || !package.default_features.empty()) {
        toml::table features;
        auto list = [](const std::vector<std::string>& names) {
            toml::array array;
            for (const auto& name : names) {
                array.push_back(name);
            }
            return array;
        };
        features.insert("default", list(package.default_features));
        for (const auto& [name, entries] : package.features) {
            features.insert(name, list(entries));
        }
        resolution.insert("features", std::move(features));
    }
    resolution.insert("dependencies", std::move(requirements));
    // R6a.8: only a package that names libraries changes its lock digest.
    // CI.2: and only a package that names library-dirs (keys absent otherwise, digests kept).
    if (!package.libraries.empty() || !package.library_dirs.empty()) {
        toml::table targets;
        const auto add = [&](const std::map<std::string, std::vector<std::string>>& by_target,
                             const char* key) {
            for (const auto& [name, entries] : by_target) {
                toml::array list;
                for (const auto& entry : entries) {
                    list.push_back(entry);
                }
                if (!targets.contains(name)) {
                    targets.insert(name, toml::table{});
                }
                targets[name].as_table()->insert(key, std::move(list));
            }
        };
        add(package.libraries, "libraries");
        add(package.library_dirs, "library-dirs");
        resolution.insert("target", std::move(targets));
    }
    if (package.c_interop.present) {
        const auto cfg_table = [](const CInteropConfig& cfg) {
            toml::table t;
            const auto arr = [&](const std::vector<std::string>& vals, const char* key) {
                if (!vals.empty()) {
                    toml::array a;
                    for (const auto& s : vals) {
                        a.push_back(s);
                    }
                    t.insert(key, std::move(a));
                }
            };
            arr(cfg.include_dirs, "include_dirs");
            arr(cfg.system_includes, "system_includes");
            arr(cfg.defines, "defines");
            arr(cfg.libs, "libs");
            arr(cfg.library_dirs, "library_dirs");
            arr(cfg.pkg_config, "pkg_config");
            if (!cfg.headers.empty()) {
                toml::table h;
                for (const auto& [ak, hv] : cfg.headers) {
                    h.insert(ak, hv);
                }
                t.insert("headers", std::move(h));
            }
            if (!cfg.header.empty()) {
                t.insert("header", cfg.header);
            }
            if (!cfg.module.empty()) {
                t.insert("module", cfg.module);
            }
            if (!cfg.overlay.empty()) {
                t.insert("overlay", cfg.overlay);
            }
            if (cfg.clang_builtins.has_value()) {
                t.insert("clang_builtins", *cfg.clang_builtins);
            }
            if (!cfg.strip_prefix.empty()) {
                t.insert("strip_prefix", cfg.strip_prefix);
            }
            if (!cfg.dylib_table.empty()) {
                t.insert("dylib_table", cfg.dylib_table);
            }
            return t;
        };
        toml::table ci = cfg_table(package.c_interop.base);
        if (!package.c_interop.targets.empty()) {
            toml::table targets;
            for (const auto& [tk, tv] : package.c_interop.targets) {
                targets.insert(tk, cfg_table(tv));
            }
            ci.insert("target", std::move(targets));
        }
        for (const auto& [nk, nv] : package.c_interop.named) {
            toml::table sub = cfg_table(nv);
            if (const auto nt = package.c_interop.named_targets.find(nk);
                nt != package.c_interop.named_targets.end()) {
                toml::table targets;
                for (const auto& [tk, tv] : nt->second) {
                    targets.insert(tk, cfg_table(tv));
                }
                sub.insert("target", std::move(targets));
            }
            ci.insert(nk, std::move(sub));
        }
        resolution.insert("c-interop", std::move(ci));
    }
    // Persisted in agni.lock: keep the legacy spelling so existing locks stay valid.
    package.declaration = lock_fingerprint(FormatDocument(resolution));
    // RF2.c PK.1: a git package's identity is its (url, rev) plus, for a package nested in the
    // checkout, its path inside it; never the cache location.
    if (const auto at = git_location(root)) {
        package.git = at->source->url;
        package.rev = at->source->rev;
        package.checksum = at->source->checksum;
        package.subdir = at->subdir;
        package.id = "p_" + lock_fingerprint(package.name + '\n' + package.version + '\n' + "git+" +
                                             package.git + '#' + package.rev +
                                             (package.subdir.empty() ? "" : "/" + package.subdir));
        return package;
    }
    if (const auto reg = registry_origin(root)) {
        package.registry = reg->registry;
        package.archive_sha256 = reg->archive_sha256;
        package.checksum = reg->checksum;
        package.id =
            "p_" + lock_fingerprint(package.name + '\n' + package.version + '\n' + "registry+" +
                                    package.registry + '#' + package.archive_sha256);
        return package;
    }
    package.id = "p_" + lock_fingerprint(package.name + '\n' + package.version + '\n' +
                                         PortablePath(package.logical_root, ws_logical));
    return package;
}


} // namespace crux::project::internal

namespace crux::project {

std::string manifest_package_name(const fs::path& root) {
    const auto data = internal::ReadDocument(internal::RequiredManifestIn(root));
    const auto* declaration = data["package"].as_table();
    if (!declaration) {
        internal::FailPackage("PKG0001", "manifest requires [package]");
    }
    auto name = internal::RequireString(*declaration, "name");
    internal::CheckPackageName(name);
    return name;
}


std::optional<fs::path> configured_build_dir(const fs::path& root) {
    const auto canonical_root = fs::canonical(root);
    const auto manifest = internal::ManifestIn(canonical_root);
    if (!manifest) {
        return std::nullopt;
    }
    const auto data = internal::ReadDocument(*manifest);
    Package package;
    internal::ParseBuildTable(data, canonical_root, package);
    if (package.build_dir_path.empty()) {
        return std::nullopt;
    }
    return package.build_dir_path;
}


} // namespace crux::project
