#include "package/manifest.h"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "git_source.hpp"
#include "noop.hpp"
#include "package/c_import_table.h"
#include "package/c_inputs.h"
#include "package/c_interop_table.h"
#include "package/c_source_table.h"
#include "package/dependency_choice.h"
#include "package/diagnostic.h"
#include "package/discovery.h"
#include "package/document.h"
#include "package/link_inputs.h"
#include "package/manifest_path_options.h"
#include "package/manifest_section.h"
#include "package/package_graph.h"
#include "package/panic_policy.h"
#include "package/paths.h"
#include "package/workspace.h"
#include "registry_source.hpp"
#include "support/fingerprint.h"
#include "target.hpp"
#include "toml_include.hpp"

namespace crux::project {
namespace fs = std::filesystem;
}  // namespace crux::project

namespace crux::project::internal {
namespace {

std::expected<void, Error> CheckPackageName(std::string_view name) {
  if (!std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_' || c == '-';
      })) {
    return PackageError(
        "PKG0001",
        "package names use ASCII letters, digits, '_' or '-'; import "
        "aliases are "
        "explicit dependency keys");
  }
  return {};
}

}  // namespace
}  // namespace crux::project::internal

namespace crux::project::internal {

std::expected<Package, Error> ReadPackage(
    GitFetch git_fetch, const fs::path& root, const fs::path& workspace,
    const fs::path& logical_root, const fs::path& workspace_logical,
    const toml::table* replacement, const GitResolverFn* git_resolver,
    bool resolve_dependencies, const RegistryResolverFn* registry_resolver,
    std::shared_ptr<const ProjectInputs>* application_inputs) {
  toml::table data;
  if (replacement) {
    data = *replacement;
  } else {
    auto doc = ReadDocument(RequiredManifestIn(root));
    if (!doc) return std::unexpected(doc.error());
    data = std::move(*doc);
  }
  for (const auto& [key, unused] : data) {
    (void)unused;
    if (key.str() != "package" && key.str() != "dependencies" &&
        key.str() != "tool" && key.str() != "native" &&
        key.str() != "profile" && key.str() != "target" &&
        key.str() != "c-import" && key.str() != "c-interop" &&
        key.str() != "c-source" && key.str() != "features" &&
        key.str() != "lib" && key.str() != "workspace" &&
        key.str() != kProjectSection.name && key.str() != "build") {  // D-B20
      return PackageError("PKG0901",
                          "unsupported manifest section: " +
                              ShownKey(key.str()) +
                              "; arbitrary hooks are not executed");
    }
  }
  std::error_code root_ec;
  const auto canonical_root = fs::canonical(root, root_ec);
  if (root_ec) {
    return PackageError("PKG0002",
                        "cannot resolve directory: " + root.string());
  }
  std::error_code ws_ec;
  const auto canonical_workspace = fs::canonical(workspace, ws_ec);
  if (ws_ec) {
    return PackageError("PKG0002",
                        "cannot resolve directory: " + workspace.string());
  }
  Package package;
  if (auto ok = ParseBuildTable(data, canonical_root, package); !ok) {
    return std::unexpected(ok.error());
  }
  // Commit 3: remove throwing adapters once ManifestRules uses std::expected.
  auto inputs = ReadProjectInputs(
      data, root, workspace,
      {[](const toml::table& t, const std::string& k) {
         auto r = RequireString(t, k);
         if (!r) throw r.error();
         return std::move(*r);
       },
       [](const fs::path& r_root, const std::string& rel) {
         auto r = ContainedPath(r_root, rel);
         if (!r) throw r.error();
         return std::move(*r);
       },
       CImportIdentifier});
  if (application_inputs) {
    *application_inputs = std::move(inputs);
  }
  // RF2.a2 (history.md#library-output): `[lib]`. Untrusted input: the three
  // keys only, `kind` one of two words, `name` a bounded file stem
  // ([A-Za-z0-9_-], <= 64), `header` a contained `.h` path; values are never
  // echoed.
  if (data.contains("lib")) {
    const auto* lib = data["lib"].as_table();
    if (!lib) {
      return PackageError("PKG0001", "[lib] must be a table");
    }
    for (const auto& [field, value] : *lib) {
      const auto* text = value.as_string();
      if (field.str() != "kind" && field.str() != "name" &&
          field.str() != "header" && field.str() != "deny-panic-from" &&
          field.str() != "panic-allowlist") {
        return PackageError("PKG0001",
                            "[lib] takes kind, name, header, deny-panic-from "
                            "and panic-allowlist only");
      }
      if (field.str() == "deny-panic-from") {
        // F-040: untrusted input: bounded count, C identifiers only, never
        // echoed.
        const auto* list = value.as_array();
        if (!list || list->size() > kMaxPanicEntries) {
          return PackageError("PKG0001",
                              "[lib] deny-panic-from must be an array of at "
                              "most " +
                                  std::to_string(kMaxPanicEntries) +
                                  " C symbols");
        }
        for (const auto& item : *list) {
          const auto* symbol = item.as_string();
          if (!symbol || !ValidCSymbol(symbol->get())) {
            return PackageError("PKG0001",
                                "[lib] deny-panic-from entries are `export C "
                                "fn` symbols (C identifiers, at most 255 "
                                "characters)");
          }
          auto& entries = package.lib_deny_panic_from;
          if (std::find(entries.begin(), entries.end(), symbol->get()) ==
              entries.end()) {
            entries.push_back(symbol->get());
          }
        }
        continue;
      }
      if (!text) {
        return PackageError(
            "PKG0001",
            "[lib] " + std::string(field.str()) + " must be a string");
      }
      const std::string& v = text->get();
      if (field.str() == "kind") {
        if (v != "shared" && v != "static" && v != "reloadable") {
          return PackageError(
              "PKG0001",
              "[lib] kind must be \"shared\", \"static\", or \"reloadable\"");
        }
        package.lib_kind = v;
      } else if (field.str() == "name") {
        const bool valid =
            !v.empty() && v.size() <= 64 &&
            std::all_of(v.begin(), v.end(), [](char c) {
              return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') || c == '_' || c == '-';
            });
        if (!valid) {
          return PackageError(
              "PKG0001", "[lib] name must be 1-64 letters, digits, '_' or '-'");
        }
        package.lib_name = v;
      } else if (field.str() == "panic-allowlist") {
        if (v.empty() || v.size() > 4096) {
          return PackageError(
              "PKG0001", "[lib] panic-allowlist must be a relative file path");
        }
        auto p = ContainedPath(root, v);
        if (!p) return std::unexpected(p.error());
        package.lib_panic_allowlist = std::move(*p);
      } else {
        if (v.size() > 4096 || !v.ends_with(".h")) {
          return PackageError("PKG0001",
                              "[lib] header must be a relative .h path");
        }
        auto p = ContainedPath(root, v);
        if (!p) return std::unexpected(p.error());
        package.lib_header = std::move(*p);
      }
    }
    if (package.lib_kind.empty()) {
      return PackageError(
          "PKG0001",
          "[lib] needs kind = \"shared\", \"static\", or \"reloadable\"");
    }
  }
  // R6a.8 (D988): `[target.<alias>] libraries = ["user32"]`. Untrusted input:
  // known target names only, the keys below, bare library names
  // (valid_link_library: never a linker flag or a path), at most
  // max_link_libraries per target, no repeats. Values are never echoed.
  if (data.contains("target")) {
    const auto* targets = data["target"].as_table();
    if (!targets) {
      return PackageError("PKG0001",
                          "[target] must be a table of [target.<name>] tables");
    }
    std::string known;
    for (const auto& description : target_descriptions()) {
      known += (known.empty() ? "" : ", ") + std::string(description.name);
    }
    for (const auto& [name, node] : *targets) {
      if (!find_target(name.str())) {
        return PackageError(
            "PKG0001", "unknown target in [target.*]; targets are " + known);
      }
      const std::string where = "[target." + std::string(name.str()) + "]";
      const auto* table = node.as_table();
      if (!table) {
        return PackageError("PKG0001", where + " must be a table");
      }
      for (const auto& [field, value] : *table) {
        if (field.str() == "cpu") {
          // H5.2: a known CPU of that target; values are never echoed.
          const auto* cpu = value.as_string();
          const auto error = cpu ? target_config_error(*find_target(name.str()),
                                                       cpu->get(), {})
                                 : std::string("must be a string");
          if (!error.empty()) {
            auto message = where;
            message.append(" cpu: ").append(error);
            return PackageError("PKG0001", message);
          }
          package.cpus[std::string(name.str())] = cpu->get();
          continue;
        }
        if (field.str() == "features") {
          // H5.2: `+name` / `-name` changes of known features, bounded.
          const auto* list = value.as_array();
          if (!list || list->size() > max_target_feature_changes) {
            return PackageError(
                "PKG0001", where + " features must be an array of at most " +
                               std::to_string(max_target_feature_changes) +
                               " `+name` / `-name` strings");
          }
          std::vector<std::string> changes;
          for (const auto& entry : *list) {
            const auto* change = entry.as_string();
            if (!change) {
              return PackageError(
                  "PKG0001",
                  where + " features holds `+name` / `-name` strings");
            }
            changes.push_back(change->get());
          }
          if (const auto error =
                  target_config_error(*find_target(name.str()), {}, changes);
              !error.empty()) {
            auto message = where;
            message.append(" features: ").append(error);
            return PackageError("PKG0001", message);
          }
          package.target_features[std::string(name.str())] = std::move(changes);
          continue;
        }
        if (field.str() == "library-dirs") {
          // CI.2: package-relative directories, syntax only here (`check`
          // passes before the library is built); resolve_link_inputs confines
          // them.
          const auto* list = value.as_array();
          if (!list || list->size() > kMaxLibraryDirs) {
            return PackageError(
                "PKG0001",
                where + " library-dirs must be an array of at most " +
                    std::to_string(kMaxLibraryDirs) +
                    " package-relative directories");
          }
          if (list->empty()) {
            continue;
          }
          auto& dirs = package.library_dirs[std::string(name.str())];
          for (size_t i = 0; i < list->size(); ++i) {
            const auto* entry = (*list)[i].as_string();
            const std::string at =
                where + " library-dirs[" + std::to_string(i) + "]";
            if (!entry || !ValidLibraryDir(entry->get())) {
              return PackageError(
                  "PKG0001",
                  at +
                      " must be a package-relative directory: '/'-separated "
                      "segments of ASCII letters, digits, '_', '.', '+' or "
                      "'-', "
                      "no '.' or '..' segment, not starting with '-', 1 to " +
                      std::to_string(kMaxLibraryDirBytes) + " bytes");
            }
            if (std::find(dirs.begin(), dirs.end(), entry->get()) !=
                dirs.end()) {
              return PackageError("PKG0001",
                                  at + " repeats an earlier directory");
            }
            dirs.push_back(entry->get());
          }
          continue;
        }
        if (field.str() != "libraries") {
          return PackageError(
              "PKG0001", where +
                             " supports only the libraries, library-dirs, cpu "
                             "and features keys");
        }
        const auto* list = value.as_array();
        if (!list) {
          return PackageError(
              "PKG0001", where + " libraries must be an array of library names");
        }
        if (list->size() > max_link_libraries) {
          return PackageError("PKG0001",
                              where + " libraries holds at most " +
                                  std::to_string(max_link_libraries) +
                                  " names");
        }
        if (list->empty()) {
          continue;  // HX1.7 (L313): names nothing -> no entry, lock digest
                     // unchanged
        }
        auto& names = package.libraries[std::string(name.str())];
        for (size_t i = 0; i < list->size(); ++i) {
          const auto* entry = (*list)[i].as_string();
          const std::string at =
              where + " libraries[" + std::to_string(i) + "]";
          if (!entry || !valid_link_library(entry->get())) {
            return PackageError(
                "PKG0001",
                at +
                    " must be a bare library name: ASCII letters, "
                    "digits, '_', '.', '+' or '-', 1 to " +
                    std::to_string(max_link_library_name) +
                    " bytes, not starting with '-' or '.'");
          }
          if (std::find(names.begin(), names.end(), entry->get()) !=
              names.end()) {
            return PackageError("PKG0001", at + " repeats an earlier library");
          }
          names.push_back(entry->get());
        }
      }
    }
  }
  if (data.contains("c-import")) {
    // D-C288: only the root package builds c-imports (attach_c_imports /
    // generate_c_imports act on the entry); a dependency that declared one
    // would fail later as an unresolved import, so it is a config error here.
    if (canonical_root != canonical_workspace) {
      return PackageError(
          "PKG0001",
          "[c-import] is allowed only in the root package (slice 1); "
          "dependency at " +
              root.string() + " declares it");
    }
    auto ci = CImports(*data["c-import"].node(), canonical_root);
    if (!ci) return std::unexpected(ci.error());
    package.c_imports = std::move(*ci);
  }
  if (data.contains("c-interop")) {
    const bool is_root = canonical_root == canonical_workspace;
    auto ci = CInteropFromToml(*data["c-interop"].node(), is_root);
    if (!ci) return std::unexpected(ci.error());
    package.c_interop = std::move(*ci);
  }
  if (data.contains("c-source")) {
    auto cs = CSourcesFromToml(*data["c-source"].node());
    if (!cs) return std::unexpected(cs.error());
    package.c_sources = std::move(*cs);
  }
  const auto* declaration = data["package"].as_table();
  if (!declaration) {
    return PackageError("PKG0001", "manifest requires [package]");
  }
  if (declaration->contains("build") || declaration->contains("hooks")) {
    return PackageError(
        "PKG0901", "ordinary packages cannot execute arbitrary build hooks");
  }
  package.root = canonical_root;
  package.logical_root = logical_root.empty() ? NormalizeLogical(package.root)
                                              : NormalizeLogical(logical_root);
  const fs::path ws_logical = workspace_logical.empty()
                                  ? NormalizeLogical(workspace)
                                  : NormalizeLogical(workspace_logical);
  auto pkg_name = RequireString(*declaration, "name");
  if (!pkg_name) return std::unexpected(pkg_name.error());
  auto pkg_ver = RequireString(*declaration, "version");
  if (!pkg_ver) return std::unexpected(pkg_ver.error());
  package.name = std::move(*pkg_name);
  package.version = std::move(*pkg_ver);
  if (auto ok = CheckPackageName(package.name); !ok) {
    return std::unexpected(ok.error());
  }
  // H1.3a: `[profile.dev|release] debug = "none|lines|full"`. Untrusted input:
  // only the two profile names and the one key are accepted, the value is one
  // of three fixed spellings (the value itself is never echoed: the diagnostic
  // names the profile only).
  if (data.contains("profile")) {
    const auto* profiles = data["profile"].as_table();
    if (!profiles) {
      return PackageError(
          "PKG0001",
          "[profile] must be a table of [profile.dev] / [profile.release]");
    }
    if (profiles->size() > crux::max_build_features) {
      return PackageError("PKG0001", "[profile] declares more than " +
                                         std::to_string(crux::max_build_features) +
                                         " profiles");
    }
    for (const auto& [name, node] : *profiles) {
      const bool dev = name.str() == "dev";
      if (!dev && name.str() != "release") {
        // H5.3a (D-H5.7): a custom profile names only what it inherits. The
        // name and value are never echoed.
        const auto* custom = node.as_table();
        const auto* inherits = custom && custom->size() == 1
                                   ? (*custom)["inherits"].as_string()
                                   : nullptr;
        if (!crux::valid_build_name(name.str()) || !inherits ||
            (inherits->get() != "dev" && inherits->get() != "release")) {
          return PackageError(
              "PKG0001",
              "a custom [profile.<name>] (name: lowercase ASCII letters, "
              "digits, '_' or '-', at most 64 bytes) takes exactly "
              "inherits = \"dev\" or \"release\"");
        }
        package.profile_inherits[std::string(name.str())] = inherits->get();
        continue;
      }
      const auto* profile = node.as_table();
      if (!profile) {
        return PackageError(
            "PKG0001",
            "[profile." + std::string(name.str()) + "] must be a table");
      }
      for (const auto& [field, value] : *profile) {
        if (field.str() == "sanitize") {
          // H1.5 slice 5c (D515): a compiler sanitizer set name or `none`;
          // value never echoed.
          const auto* text = value.as_string();
          const auto set = text ? sanitizer_set(text->get()) : std::nullopt;
          if (!text || (!set && text->get() != "none")) {
            return PackageError("PKG0001",
                                "[profile." + std::string(name.str()) +
                                    "] sanitize must be " +
                                    sanitizer_choices(true, true));
          }
          (dev ? package.sanitize_dev : package.sanitize_release) =
              set ? *set : std::string("none");
          continue;
        }
        if (field.str() == "opt-level") {
          // P2 a6 (D-P2.35): the code generator's level; value never echoed.
          const auto* number = value.as_integer();
          if (!number || number->get() < 0 || number->get() > 3) {
            return PackageError("PKG0001",
                                "[profile." + std::string(name.str()) +
                                    "] opt-level must be 0, 1, 2 or 3");
          }
          (dev ? package.opt_level_dev : package.opt_level_release) =
              static_cast<int>(number->get());
          continue;
        }
        if (field.str() == "lto") {
          // R10.3 / L4.7 A6: `"off"`, `"full"`, or alias `"thin"`; value never
          // echoed.
          const auto* text = value.as_string();
          if (!text || (text->get() != "off" && text->get() != "full" &&
                        text->get() != "thin")) {
            return PackageError(
                "PKG0001", "[profile." + std::string(name.str()) +
                               "] lto must be \"off\", \"full\" or \"thin\"");
          }
          (dev ? package.lto_dev : package.lto_release) = text->get();
          continue;
        }
        if (field.str() != "debug") {
          return PackageError(
              "PKG0001",
              "[profile." + std::string(name.str()) +
                  "] supports only the debug, lto, opt-level and sanitize "
                  "keys");
        }
        const auto* level = value.as_string();
        if (!level || (level->get() != "none" && level->get() != "lines" &&
                       level->get() != "full")) {
          return PackageError(
              "PKG0001", "[profile." + std::string(name.str()) +
                             "] debug must be \"none\", \"lines\" or \"full\"");
        }
        (dev ? package.debug_dev : package.debug_release) = level->get();
      }
    }
  }
  // H5.3a slice 1: `[features]` (spec 16 rule 4). Untrusted input: bounded
  // counts (D-H5.5), names checked by spelling, entries must name declared
  // features; names and values are never echoed.
  if (data.contains("features")) {
    const auto* table = data["features"].as_table();
    if (!table) {
      return PackageError("PKG0001",
                          "[features] must be a table of name = [features]");
    }
    if (table->size() > crux::max_build_features) {
      return PackageError("PKG0001", "[features] declares more than " +
                                         std::to_string(crux::max_build_features) +
                                         " features");
    }
    for (const auto& [name, node] : *table) {
      const auto* list = node.as_array();
      const bool is_default = name.str() == "default";
      if (!list || (!is_default && !crux::valid_build_name(name.str()))) {
        return PackageError(
            "PKG0001",
            "a [features] entry is name = [\"feature\", ..] with a name of "
            "lowercase ASCII letters, digits, '_' or '-', at most 64 bytes");
      }
      if (list->size() > crux::max_build_features) {
        return PackageError("PKG0001",
                            "a [features] entry lists more than " +
                                std::to_string(crux::max_build_features) +
                                " features");
      }
      std::vector<std::string> entries;
      for (const auto& item : *list) {
        const auto* text = item.as_string();
        // H5.3a slice 2: `feature` of this package or `dep/feature` of a
        // dependency (one level; the dependency key and its feature are checked
        // below / at resolution).
        const auto slash = text ? text->get().find('/') : std::string::npos;
        if (!text || (slash == std::string::npos
                          ? !crux::valid_build_name(text->get())
                          : !ValidAlias(text->get().substr(0, slash)) ||
                                !crux::valid_build_name(
                                    text->get().substr(slash + 1)))) {
          return PackageError(
              "PKG0001",
              "[features] entries are \"feature\" or \"dependency/feature\" "
              "(lowercase ASCII letters, digits, '_' or '-', at most 64 "
              "bytes)");
        }
        entries.push_back(text->get());
      }
      (is_default ? package.default_features
                  : package.features[std::string(name.str())]) =
          std::move(entries);
    }
    auto declared =
        [&](const std::vector<std::string>& entries) -> std::expected<void, Error> {
      for (const auto& entry : entries) {
        if (entry.find('/') == std::string::npos &&
            !package.features.contains(entry)) {
          return PackageError(
              "PKG0001",
              "a [features] entry names a feature [features] does not "
              "declare");
        }
      }
      return {};
    };
    if (auto ok = declared(package.default_features); !ok) {
      return std::unexpected(ok.error());
    }
    for (const auto& [unused, entries] : package.features) {
      (void)unused;
      if (auto ok = declared(entries); !ok) {
        return std::unexpected(ok.error());
      }
    }
  }
  auto src_root = ContainedPath(
      root, (*declaration)["source_root"].value_or(std::string{"src"}));
  if (!src_root) return std::unexpected(src_root.error());
  package.source_root = std::move(*src_root);
  std::string entry = (*declaration)["entry"].value_or(std::string{});
  if (entry.empty()) {
    entry = "src/lib.agni";
    for (const std::string stem : {"src/main", "src/lib"}) {
      std::error_code ec;
      if (fs::is_regular_file(root / (stem + ".agni"), ec) && !ec) {
        entry = stem + ".agni";
        break;
      }
    }
  }
  auto pkg_entry = ContainedPath(root, entry);
  if (!pkg_entry) return std::unexpected(pkg_entry.error());
  package.entry = std::move(*pkg_entry);
  std::error_code entry_error;
  if (!fs::is_regular_file(package.entry, entry_error)) {
    return PackageError("PKG0002",
                        "missing package entry: " + package.entry.string());
  }
  if (package.entry.extension() != ".agni") {
    return PackageError("PKG0003", "package entries require .agni sources");
  }
  if (data.contains("native")) {
    return PackageError(
        "PKG0901",
        "native recipes are being integrated; foreign-call/binding execution "
        "remains unsupported");
  }
  if (!resolve_dependencies) {
    return package;
  }
  toml::table resolution{
      {"name", package.name},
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
      if (auto ok = RequireDependencyAlias(alias); !ok) {
        return std::unexpected(ok.error());
      }
      if (!requirement && !shorthand) {
        return PackageError(
            "PKG0004",
            "dependency keys must be explicit source identifiers with a local "
            "path table or version requirement: " +
                ShownKey(alias));
      }
      if (requirement) {
        for (const auto& [field, unused] : *requirement) {
          (void)unused;
          if (field.str() != "path" && field.str() != "version" &&
              field.str() != "features" && field.str() != "default_features" &&
              field.str() != "git" && field.str() != "rev" &&
              field.str() != "tag" && field.str() != "branch" &&
              field.str() != "subdir" && field.str() != "package" &&
              field.str() != "registry") {
            return PackageError("PKG0901",
                                "only path, git, and registry sources are "
                                "supported; unsupported field: " +
                                    ShownKey(field.str()));
          }
        }
      }
      Dependency dependency;
      toml::table locked;
      const bool is_git = requirement && requirement->contains("git");
      const bool is_path = requirement && requirement->contains("path");
      if (requirement && requirement->contains("registry") &&
          (is_git || is_path)) {
        return PackageError("PKG0001",
                            "[dependencies] " + alias +
                                " cannot mix registry with path or git "
                                "sources");
      }
      if (in_registry_pkg && (is_git || is_path)) {
        return PackageError(
            "PKG0001",
            "published registry package '" + package.name +
                "' cannot declare path or git dependencies ('" + alias + "')");
      }
      if (is_git) {
        // RF2.c PK.1 & G0.1: untrusted URL / ref selectors / monorepo
        // selectors.
        if (is_path) {
          return PackageError("PKG0001",
                              "[dependencies] " + alias +
                                  " names both a path and a git source");
        }
        GitDepSpec spec;
        auto url = RequireString(*requirement, "git");
        if (!url) return std::unexpected(url.error());
        spec.url = std::move(*url);
        if (!valid_git_url(spec.url)) {
          return PackageError(
              "PKG0001",
              "[dependencies] " + alias +
                  " git URL must use https://, ssh://, file://, or "
                  "user@host:path, <= 2048 bytes of safe printable ASCII "
                  "without spaces, '\\', brackets, or leading '-'");
        }
        if (const auto here = git_location(root);
            here && !here->source->url.starts_with("file://") &&
            spec.url.starts_with("file://")) {
          return PackageError(
              "PKG0001",
              "[dependencies] " + alias +
                  " inside a remote git package cannot depend on a file:// "
                  "repository");
        }
        int ref_count = 0;
        if (requirement->contains("rev")) {
          auto rev = RequireString(*requirement, "rev");
          if (!rev) return std::unexpected(rev.error());
          spec.rev = std::move(*rev);
          if (!valid_git_rev_spec(spec.rev)) {
            return PackageError(
                "PKG0001",
                "[dependencies] " + alias +
                    " rev must be a 7- to 64-digit lower-case hex commit "
                    "hash");
          }
          ++ref_count;
        }
        if (requirement->contains("tag")) {
          auto tag = RequireString(*requirement, "tag");
          if (!tag) return std::unexpected(tag.error());
          spec.tag = std::move(*tag);
          if (!valid_git_ref(spec.tag)) {
            return PackageError("PKG0001",
                                "[dependencies] " + alias +
                                    " tag must be 1..256 bytes of safe "
                                    "printable ASCII without whitespace, '..', "
                                    "or leading '-'");
          }
          ++ref_count;
        }
        if (requirement->contains("branch")) {
          auto br = RequireString(*requirement, "branch");
          if (!br) return std::unexpected(br.error());
          spec.branch = std::move(*br);
          if (!valid_git_ref(spec.branch)) {
            return PackageError(
                "PKG0001",
                "[dependencies] " + alias +
                    " branch must be 1..256 bytes of safe printable ASCII "
                    "without whitespace, '..', or leading '-'");
          }
          ++ref_count;
        }
        if (requirement->contains("version")) {
          auto ver = RequireString(*requirement, "version");
          if (!ver) return std::unexpected(ver.error());
          spec.version = std::move(*ver);
          if (!valid_semver_req(spec.version)) {
            return PackageError(
                "PKG0001",
                "[dependencies] " + alias +
                    " version must be a valid semver requirement "
                    "(1..256 bytes, no '..', no leading '-', no control "
                    "bytes)");
          }
          ++ref_count;
        }
        if (ref_count != 1) {
          return PackageError("PKG0001",
                              "[dependencies] " + alias +
                                  " git dependency requires exactly one of "
                                  "rev, tag, branch, or version");
        }
        if (requirement->contains("subdir") &&
            requirement->contains("package")) {
          return PackageError(
              "PKG0001",
              "[dependencies] " + alias +
                  " git dependency cannot specify both subdir and package");
        }
        if (requirement->contains("subdir")) {
          auto sub = RequireString(*requirement, "subdir");
          if (!sub) return std::unexpected(sub.error());
          spec.subdir = std::move(*sub);
          if (!valid_git_subdir(spec.subdir)) {
            return PackageError(
                "PKG0001",
                "[dependencies] " + alias +
                    " subdir must be a safe package-relative path (1..256 "
                    "bytes, no '..', whitespace, '\\', ':', or leading "
                    "'-')");
          }
        }
        if (requirement->contains("package")) {
          auto pkg = RequireString(*requirement, "package");
          if (!pkg) return std::unexpected(pkg.error());
          spec.package = std::move(*pkg);
          if (!valid_git_package_name(spec.package)) {
            return PackageError(
                "PKG0001",
                "[dependencies] " + alias +
                    " package must be a valid package name (1..256 bytes "
                    "of [A-Za-z0-9_-], no '..' or leading '-')");
          }
        }
        GitResolvedChoice chosen;
        if (git_resolver) {
          auto resolved = (*git_resolver)(package.name, alias, spec);
          if (!resolved) return std::unexpected(resolved.error());
          if (!*resolved) {
            return package;  // caller signalled stale lock
          }
          chosen = std::move(**resolved);
        } else {
          if (!spec.rev.empty()) {
            auto r = try_git_resolve_short_rev(spec.url, spec.rev, git_fetch);
            if (!r) return std::unexpected(r.error());
            chosen.rev = std::move(*r);
          } else if (!spec.tag.empty()) {
            auto r = try_git_resolve_tag(spec.url, spec.tag, git_fetch);
            if (!r) return std::unexpected(r.error());
            chosen.rev = std::move(*r);
            chosen.resolved_tag = spec.tag;
          } else if (!spec.branch.empty()) {
            auto r = try_git_resolve_branch(spec.url, spec.branch, git_fetch);
            if (!r) return std::unexpected(r.error());
            chosen.rev = std::move(*r);
          } else {
            const auto tags = try_git_list_tags(spec.url, git_fetch);
            if (!tags) return std::unexpected(tags.error());
            const auto picked = select_semver_tag(*tags, {spec.version},
                                                  spec.package, spec.subdir);
            if (!picked) {
              return PackageError("PKG0002", "no tag in " + spec.url +
                                                 " matches version requirement "
                                                 "'" +
                                                 spec.version + "'");
            }
            chosen.rev = picked->rev;
            chosen.resolved_tag = picked->tag;
          }
        }
        const auto checkout_res =
            try_git_checkout(spec.url, chosen.rev, git_fetch);
        if (!checkout_res) return std::unexpected(checkout_res.error());
        const fs::path& checkout = *checkout_res;
        fs::path selected;
        std::string actual_subdir;
        if (chosen.has_subdir) {
          if (chosen.subdir.empty()) {
            selected = checkout;
          } else {
            auto contained = ContainedPath(checkout, chosen.subdir);
            if (!contained) return std::unexpected(contained.error());
            selected = std::move(*contained);
          }
          actual_subdir = chosen.subdir;
        } else if (!spec.subdir.empty()) {
          auto contained = ContainedPath(checkout, spec.subdir);
          if (!contained) return std::unexpected(contained.error());
          selected = std::move(*contained);
          std::error_code dir_err;
          if (!fs::is_directory(selected, dir_err)) {
            return PackageError("PKG0002", "git dependency subdir '" +
                                               spec.subdir +
                                               "' does not exist in " +
                                               spec.url);
          }
          actual_subdir = spec.subdir;
        } else if (!spec.package.empty()) {
          auto located = LocateGitPackage(checkout, spec.package, spec.url);
          if (!located) return std::unexpected(located.error());
          selected = std::move(*located);
          actual_subdir = selected == checkout
                              ? std::string{}
                              : PortablePath(selected, checkout);
        } else {
          selected = checkout;
        }
        dependency =
            Dependency{selected,    selected,      spec.version,       spec.url,
                       chosen.rev,  actual_subdir, spec.rev,           spec.tag,
                       spec.branch, spec.package,  chosen.resolved_tag};
        dependency.is_git_source = true;
        if (!spec.rev.empty() && valid_git_rev(spec.rev) &&
            spec.subdir.empty() && spec.package.empty()) {
          locked = toml::table{
              {"git", spec.url}, {"rev", spec.rev}, {"version", ""}};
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
        // G0.2: registry dependency (`alias = "^1.0"` or `{ version = ...,
        // registry = ..., package = ... }`).
        std::string req_version;
        std::string raw_registry;
        std::string reg_pkg_name = alias;
        if (shorthand) {
          req_version = shorthand->get();
        } else {
          for (const char* git_only : {"rev", "tag", "branch", "subdir"}) {
            if (requirement->contains(git_only)) {
              return PackageError("PKG0001", std::string("[dependencies] ") +
                                                 alias + " " + git_only +
                                                 " needs a git source");
            }
          }
          auto ver = RequireString(*requirement, "version");
          if (!ver) return std::unexpected(ver.error());
          req_version = std::move(*ver);
          if (requirement->contains("registry")) {
            auto reg = RequireString(*requirement, "registry");
            if (!reg) return std::unexpected(reg.error());
            raw_registry = std::move(*reg);
          }
          if (requirement->contains("package")) {
            auto pkg = RequireString(*requirement, "package");
            if (!pkg) return std::unexpected(pkg.error());
            reg_pkg_name = std::move(*pkg);
          }
        }
        if (!valid_semver_req(req_version)) {
          return PackageError("PKG0001",
                              "[dependencies] " + alias +
                                  " version must be a valid semver "
                                  "requirement");
        }
        if (!valid_registry_package_name(reg_pkg_name)) {
          return PackageError("PKG0001",
                              "[dependencies] " + alias +
                                  " package must be a valid registry package "
                                  "name");
        }
        const bool remote_cfg =
            (registry_resolver == nullptr) && (git_fetch == GitFetch::allowed);
        const auto reg_cfg = try_resolve_registry_config(
            workspace, raw_registry, git_fetch == GitFetch::offline,
            remote_cfg);
        if (!reg_cfg) return std::unexpected(reg_cfg.error());
        RegistryDepSpec spec{reg_cfg->canonical_url, reg_pkg_name, req_version};
        RegistryResolvedChoice chosen;
        if (registry_resolver) {
          auto resolved = (*registry_resolver)(package.name, alias, spec);
          if (!resolved) return std::unexpected(resolved.error());
          if (!*resolved) {
            return package;  // caller signalled stale / restart
          }
          chosen = std::move(**resolved);
        } else {
          const auto versions = try_fetch_sparse_index(
              *reg_cfg, reg_pkg_name, git_fetch != GitFetch::allowed);
          if (!versions) return std::unexpected(versions.error());
          const RegistryIndexVersion* best = nullptr;
          std::optional<SemVer> best_sv;
          for (const auto& v : *versions) {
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
            msg += reg_pkg_name;
            msg += "' matches '";
            msg += req_version;
            msg += '\'';
            return PackageError("PKG0002", msg);
          }
          chosen = {best->vers, best->cksum, best->tree_blake3, *reg_cfg};
        }
        const auto checkout_res = try_registry_checkout(
            chosen.cfg, reg_pkg_name, chosen.version, chosen.archive_sha256,
            chosen.tree_blake3, git_fetch);
        if (!checkout_res) return std::unexpected(checkout_res.error());
        const fs::path& checkout = *checkout_res;
        dependency = Dependency{checkout, checkout, req_version};
        dependency.registry = chosen.cfg.canonical_url;
        dependency.registry_package = reg_pkg_name;
        dependency.archive_sha256 = chosen.archive_sha256;
        dependency.is_registry_source = true;
        locked = toml::table{{"registry", chosen.cfg.canonical_url},
                             {"package", reg_pkg_name},
                             {"version", req_version}};
      } else {
        for (const char* git_only :
             {"rev", "tag", "branch", "subdir", "package"}) {
          if (requirement->contains(git_only)) {
            return PackageError("PKG0001", std::string("[dependencies] ") +
                                               alias + " " + git_only +
                                               " needs a git source");
          }
        }
        auto version = (*requirement)["version"].value_or(std::string{});
        auto path = RequireString(*requirement, "path");
        if (!path) return std::unexpected(path.error());
        fs::path selected;
        fs::path logical_selected;
        const auto here = git_location(root);
        if (here) {
          // A fetched package's path dependencies stay inside its checkout, at
          // any depth: a package nested in the checkout (checkout/sub) is held
          // to the checkout root, not to its own directory (which would break
          // sibling packages) and not to nothing (which would let it climb
          // out).
          if (fs::path(*path).is_absolute()) {
            return PackageError("PKG0001",
                                "package source paths must be relative: " +
                                    *path);
          }
          auto contained = ContainedPath(
              here->checkout,
              (fs::path(here->subdir) / *path).generic_string());
          if (!contained) return std::unexpected(contained.error());
          selected = std::move(*contained);
          logical_selected = selected;
        }
        std::error_code selected_error;
        if (selected.empty()) {
          const fs::path given(*path);
          if (given.is_absolute() || given.has_root_name() ||
              given.has_root_directory()) {
            selected = fs::weakly_canonical(given, selected_error);
            logical_selected = selected;
          } else {
            logical_selected = NormalizeLogical(package.logical_root / given);
            selected = fs::weakly_canonical(logical_selected, selected_error);
            if (logical_selected.lexically_relative(package.logical_root)
                    .empty()) {
              logical_selected = selected;
            }
          }
        }
        if (selected_error || !fs::is_directory(selected, selected_error)) {
          return PackageError("PKG0002",
                              "local dependency is unavailable: " +
                                  (selected_error ? *path : selected.string()));
        }
        dependency = Dependency{selected, logical_selected, version};
        // A target inside a fetched checkout is identified by the checkout,
        // never by where the cache happens to sit on this machine.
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
      // H5.3a slice 2: `features = [..]` / `default_features = false` request
      // features of the dependency (untrusted: bounded count, names by
      // spelling, never echoed; whether the dependency declares them is checked
      // at resolution). Only a requirement that sets them adds them to the
      // declaration digest.
      if (requirement && requirement->contains("features")) {
        const auto* list = (*requirement)["features"].as_array();
        if (!list || list->size() > crux::max_build_features) {
          return PackageError("PKG0001",
                              "[dependencies] " + alias +
                                  " features must be an array of at most " +
                                  std::to_string(crux::max_build_features) +
                                  " names");
        }
        toml::array names;
        for (const auto& item : *list) {
          const auto* name = item.as_string();
          if (!name || !crux::valid_build_name(name->get())) {
            return PackageError(
                "PKG0001",
                "[dependencies] " + alias +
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
          return PackageError("PKG0001", "[dependencies] " + alias +
                                             " default_features is a boolean");
        }
        dependency.default_features = *flag;
        locked.insert("default_features", *flag);
      }
      package.requirements.emplace(alias, std::move(dependency));
      requirements.insert(alias, std::move(locked));
    }
  }
  // H5.3a slice 2: a `dep/feature` entry names a declared dependency key.
  auto dependency_keys =
      [&](const std::vector<std::string>& entries) -> std::expected<void, Error> {
    for (const auto& entry : entries) {
      if (const auto slash = entry.find('/');
          slash != std::string::npos &&
          !package.requirements.contains(entry.substr(0, slash))) {
        return PackageError(
            "PKG0001",
            "a [features] entry names a dependency [dependencies] does not "
            "declare");
      }
    }
    return {};
  };
  if (auto ok = dependency_keys(package.default_features); !ok) {
    return std::unexpected(ok.error());
  }
  for (const auto& [unused, entries] : package.features) {
    (void)unused;
    if (auto ok = dependency_keys(entries); !ok) {
      return std::unexpected(ok.error());
    }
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
  // CI.2: and only a package that names library-dirs (keys absent otherwise,
  // digests kept).
  if (!package.libraries.empty() || !package.library_dirs.empty()) {
    toml::table targets;
    const auto add =
        [&](const std::map<std::string, std::vector<std::string>>& by_target,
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
      const auto arr = [&](const std::vector<std::string>& vals,
                           const char* key) {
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
  // Persisted in agni.lock: keep the legacy spelling so existing locks stay
  // valid.
  package.declaration = lock_fingerprint(FormatDocument(resolution));
  // RF2.c PK.1: a git package's identity is its (url, rev) plus, for a package
  // nested in the checkout, its path inside it; never the cache location.
  if (const auto at = git_location(root)) {
    package.git = at->source->url;
    package.rev = at->source->rev;
    package.checksum = at->source->checksum;
    package.subdir = at->subdir;
    package.id =
        "p_" +
        lock_fingerprint(package.name + '\n' + package.version + '\n' + "git+" +
                         package.git + '#' + package.rev +
                         (package.subdir.empty() ? "" : "/" + package.subdir));
    return package;
  }
  if (const auto reg = registry_origin(root)) {
    package.registry = reg->registry;
    package.archive_sha256 = reg->archive_sha256;
    package.checksum = reg->checksum;
    package.id = "p_" + lock_fingerprint(package.name + '\n' + package.version +
                                         '\n' + "registry+" + package.registry +
                                         '#' + package.archive_sha256);
    return package;
  }
  package.id =
      "p_" + lock_fingerprint(package.name + '\n' + package.version + '\n' +
                              PortablePath(package.logical_root, ws_logical));
  return package;
}

}  // namespace crux::project::internal

namespace crux::project {

std::expected<std::string, Error> TryManifestPackageName(const fs::path& root) {
  const auto data = internal::ReadDocument(internal::RequiredManifestIn(root));
  if (!data) return std::unexpected(data.error());
  const auto* declaration = (*data)["package"].as_table();
  if (!declaration) {
    return internal::PackageError("PKG0001", "manifest requires [package]");
  }
  auto name = internal::RequireString(*declaration, "name");
  if (!name) return std::unexpected(name.error());
  if (auto ok = internal::CheckPackageName(*name); !ok) {
    return std::unexpected(ok.error());
  }
  return name;
}

// Wave R6: remove once cli/lsp switch to Try*
std::string ManifestPackageName(const fs::path& root) {
  auto result = TryManifestPackageName(root);
  if (!result) throw result.error();
  return std::move(*result);
}

std::expected<std::optional<fs::path>, Error> TryConfiguredBuildDir(
    const fs::path& root) {
  std::error_code ec;
  const auto canonical_root = fs::canonical(root, ec);
  if (ec) {
    return internal::PackageError("PKG0002",
                                  "cannot resolve directory: " + root.string());
  }
  const auto manifest = internal::ManifestIn(canonical_root);
  if (!manifest) {
    return std::optional<fs::path>{std::nullopt};
  }
  const auto data = internal::ReadDocument(*manifest);
  if (!data) return std::unexpected(data.error());
  Package package;
  if (auto ok = internal::ParseBuildTable(*data, canonical_root, package);
      !ok) {
    return std::unexpected(ok.error());
  }
  if (package.build_dir_path.empty()) {
    return std::optional<fs::path>{std::nullopt};
  }
  return std::optional<fs::path>{package.build_dir_path};
}

// Wave R6: remove once cli/lsp switch to Try*
std::optional<fs::path> ConfiguredBuildDir(const fs::path& root) {
  auto result = TryConfiguredBuildDir(root);
  if (!result) throw result.error();
  return std::move(*result);
}

}  // namespace crux::project
