#include "package/add.h"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "git_source.hpp"
#include "package/diagnostic.h"
#include "package/discovery.h"
#include "package/document.h"
#include "package/graph_checks.h"
#include "package/lock_format.h"
#include "package/lock_writer.h"
#include "package/package_graph.h"
#include "package/paths.h"
#include "package/pins.h"
#include "package/resolve.h"
#include "package/resolve_fresh.h"
#include "package/workspace.h"
#include "platform/files.h"
#include "platform/input_limits.h"
#include "registry_source.hpp"
#include "toml_include.hpp"

namespace crux::project {
namespace fs = std::filesystem;
}  // namespace crux::project

namespace crux::project::internal {
namespace {

std::string TomlBasicString(std::string_view text) {
  std::string out = "\"";
  for (char ch : text) {
    const auto c = static_cast<unsigned char>(ch);
    if (ch == '\\') {
      out += "\\\\";
    } else if (ch == '"') {
      out += "\\\"";
    } else if (ch == '\b') {
      out += "\\b";
    } else if (ch == '\f') {
      out += "\\f";
    } else if (ch == '\n') {
      out += "\\n";
    } else if (ch == '\r') {
      out += "\\r";
    } else if (ch == '\t') {
      out += "\\t";
    } else if (c < 0x20 || c == 0x7f) {
      static constexpr char kHex[] = "0123456789ABCDEF";
      out += "\\u00";
      out.push_back(kHex[(c >> 4) & 0xf]);
      out.push_back(kHex[c & 0xf]);
    } else {
      out.push_back(ch);
    }
  }
  out.push_back('"');
  return out;
}

std::string FormatInlineDependency(const toml::table& entry) {
  if (!entry.contains("path") && !entry.contains("git")) {
    const auto ver = entry["version"].value<std::string>();
    if (ver && !entry.contains("registry") && !entry.contains("package")) {
      return TomlBasicString(*ver);
    }
  }
  std::string out = "{ ";
  bool first = true;
  const auto append_str = [&](std::string_view key) {
    if (const auto val = entry[key].value<std::string>()) {
      if (!first) {
        out += ", ";
      }
      first = false;
      out += std::string(key) + " = " + TomlBasicString(*val);
    }
  };
  if (entry.contains("path")) {
    append_str("path");
  } else if (entry.contains("git")) {
    append_str("git");
    append_str("rev");
    append_str("tag");
    append_str("branch");
    append_str("version");
    append_str("subdir");
    append_str("package");
  } else {
    append_str("version");
    append_str("registry");
    append_str("package");
  }
  out += " }";
  return out;
}

std::expected<std::string, Error> UpdateManifestDependency(
    const fs::path& manifest_path, const std::string& alias,
    const toml::table& entry) {
  const auto raw_read = ReadBounded(manifest_path, MetadataSizeLimit());
  if (raw_read.status != BoundedRead::kOk) {
    return PackageError(
        "PKG0002", "cannot read package manifest: " + manifest_path.string());
  }
  const std::string& raw = raw_read.text;
  const auto skip_inline_ws = [&](size_t pos) {
    while (pos < raw.size() && (raw[pos] == ' ' || raw[pos] == '\t')) {
      ++pos;
    }
    return pos;
  };
  const auto line_end_from = [&](size_t pos) {
    while (pos < raw.size() && raw[pos] != '\n' && raw[pos] != '\r') {
      ++pos;
    }
    return pos;
  };
  const auto skip_line_break = [&](size_t pos) {
    if (pos < raw.size() && raw[pos] == '\r') {
      ++pos;
    }
    if (pos < raw.size() && raw[pos] == '\n') {
      ++pos;
    }
    return pos;
  };
  const auto skip_ws_and_comments = [&](size_t pos) {
    while (pos < raw.size()) {
      const char c = raw[pos];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        ++pos;
      } else if (c == '#') {
        pos = skip_line_break(line_end_from(pos));
      } else {
        break;
      }
    }
    return pos;
  };
  const auto skip_string = [&](size_t pos) {
    if (pos + 2 < raw.size() && raw.compare(pos, 3, "\"\"\"") == 0) {
      pos += 3;
      while (pos < raw.size()) {
        if (raw[pos] == '\\' && pos + 1 < raw.size()) {
          pos += 2;
          continue;
        }
        if (raw.compare(pos, 3, "\"\"\"") == 0) {
          pos += 3;
          for (int extra = 0; extra < 2 && pos < raw.size() && raw[pos] == '"';
               ++extra, ++pos) {
          }
          return pos;
        }
        ++pos;
      }
      return raw.size();
    }
    if (pos + 2 < raw.size() && raw.compare(pos, 3, "'''") == 0) {
      pos += 3;
      const auto close = raw.find("'''", pos);
      if (close == std::string::npos) {
        return raw.size();
      }
      pos = close + 3;
      for (int extra = 0; extra < 2 && pos < raw.size() && raw[pos] == '\'';
           ++extra, ++pos) {
      }
      return pos;
    }
    const char quote = raw[pos++];
    while (pos < raw.size()) {
      if (quote == '"' && raw[pos] == '\\' && pos + 1 < raw.size()) {
        pos += 2;
        continue;
      }
      if (raw[pos] == quote) {
        return pos + 1;
      }
      ++pos;
    }
    return raw.size();
  };
  const auto parse_key_part = [&](size_t& pos) -> std::optional<std::string> {
    pos = skip_inline_ws(pos);
    if (pos >= raw.size()) {
      return std::nullopt;
    }
    if (raw[pos] == '"') {
      std::string key;
      ++pos;
      while (pos < raw.size() && raw[pos] != '"') {
        if (raw[pos] == '\\' && pos + 1 < raw.size()) {
          const char esc = raw[++pos];
          if (esc == 'n') {
            key.push_back('\n');
          } else if (esc == 'r') {
            key.push_back('\r');
          } else if (esc == 't') {
            key.push_back('\t');
          } else {
            key.push_back(esc);
          }
          ++pos;
        } else {
          key.push_back(raw[pos++]);
        }
      }
      if (pos >= raw.size() || raw[pos] != '"') {
        return std::nullopt;
      }
      ++pos;
      return key;
    }
    if (raw[pos] == '\'') {
      ++pos;
      const auto close = raw.find('\'', pos);
      if (close == std::string::npos) {
        return std::nullopt;
      }
      std::string key = raw.substr(pos, close - pos);
      pos = close + 1;
      return key;
    }
    const size_t start = pos;
    while (pos < raw.size()) {
      const char c = raw[pos];
      if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '_' || c == '-') {
        ++pos;
      } else {
        break;
      }
    }
    if (pos == start) {
      return std::nullopt;
    }
    return raw.substr(start, pos - start);
  };
  const auto parse_dotted_key =
      [&](size_t& pos,
          char stop_char) -> std::optional<std::vector<std::string>> {
    std::vector<std::string> parts;
    for (;;) {
      auto part = parse_key_part(pos);
      if (!part) {
        return std::nullopt;
      }
      parts.push_back(std::move(*part));
      pos = skip_inline_ws(pos);
      if (pos < raw.size() && raw[pos] == '.') {
        ++pos;
        continue;
      }
      if (pos < raw.size() && raw[pos] == stop_char) {
        return parts;
      }
      return std::nullopt;
    }
  };

  bool at_root = true;
  bool in_deps = false;
  bool found_deps = false;
  size_t last_dep_line_end = 0;
  std::optional<std::pair<size_t, size_t>> matched_span;

  for (size_t pos = skip_ws_and_comments(0); pos < raw.size();
       pos = skip_ws_and_comments(pos)) {
    if (raw[pos] == '[') {
      at_root = false;
      const bool is_array = pos + 1 < raw.size() && raw[pos + 1] == '[';
      size_t k = pos + (is_array ? 2 : 1);
      const auto parts = parse_dotted_key(k, ']');
      const size_t line_end = line_end_from(k);
      const size_t after_nl = skip_line_break(line_end);
      if (!is_array && parts && parts->size() == 1 &&
          (*parts)[0] == "dependencies") {
        in_deps = true;
        found_deps = true;
        last_dep_line_end = line_end;
      } else {
        if (parts && parts->size() >= 2 && (*parts)[0] == "dependencies" &&
            (*parts)[1] == alias) {
          return PackageError(
              "PKG0001",
              "cannot update [dependencies." + alias +
                  "] subtable; use an inline table under [dependencies]");
        }
        in_deps = false;
      }
      pos = after_nl;
      continue;
    }

    const size_t stmt_start = pos;
    size_t k = pos;
    const auto parts = parse_dotted_key(k, '=');
    if (!parts) {
      pos = skip_line_break(line_end_from(pos));
      continue;
    }
    ++k;  // skip '='
    k = skip_inline_ws(k);
    int brace_depth = 0;
    int bracket_depth = 0;
    size_t value_end = k;
    while (k < raw.size()) {
      const char c = raw[k];
      if (c == '"' || c == '\'') {
        k = skip_string(k);
        value_end = k;
        continue;
      }
      if (c == '{') {
        ++brace_depth;
        ++k;
        value_end = k;
        continue;
      }
      if (c == '}' && brace_depth > 0) {
        --brace_depth;
        ++k;
        value_end = k;
        continue;
      }
      if (c == '[') {
        ++bracket_depth;
        ++k;
        value_end = k;
        continue;
      }
      if (c == ']' && bracket_depth > 0) {
        --bracket_depth;
        ++k;
        value_end = k;
        continue;
      }
      if (c == '#') {
        if (brace_depth > 0 || bracket_depth > 0) {
          k = skip_line_break(line_end_from(k));
          continue;
        }
        break;
      }
      if (c == '\r' || c == '\n') {
        if (brace_depth > 0 || bracket_depth > 0) {
          ++k;
          continue;
        }
        break;
      }
      ++k;
      if (c != ' ' && c != '\t') {
        value_end = k;
      }
    }
    const size_t line_end = line_end_from(k);
    const size_t after_nl = skip_line_break(line_end);
    if (at_root && parts->size() >= 2 && (*parts)[0] == "dependencies" &&
        (*parts)[1] == alias) {
      return PackageError("PKG0001",
                          "cannot update dotted key dependencies." + alias +
                              "; use an inline table under [dependencies]");
    }
    if (in_deps) {
      last_dep_line_end = line_end;
      if ((*parts)[0] == alias) {
        if (parts->size() > 1) {
          return PackageError("PKG0001",
                              "cannot update dotted dependency key " + alias +
                                  ".*; use an inline table under "
                                  "[dependencies]");
        }
        matched_span = {stmt_start, value_end};
      }
    }
    pos = after_nl;
  }

  const std::string nl = raw.find("\r\n") != std::string::npos ? "\r\n" : "\n";
  const std::string formatted = alias + " = " + FormatInlineDependency(entry);
  std::string updated;
  if (matched_span) {
    updated = raw.substr(0, matched_span->first) + formatted +
              raw.substr(matched_span->second);
  } else if (found_deps) {
    updated = raw.substr(0, last_dep_line_end) + nl + formatted +
              raw.substr(last_dep_line_end);
  } else {
    updated = raw;
    if (!updated.empty() && updated.back() != '\n') {
      updated += nl;
    }
    if (!updated.empty() && !updated.ends_with("\n\n") &&
        !updated.ends_with("\r\n\r\n")) {
      updated += nl;
    }
    updated += "[dependencies]" + nl + formatted + nl;
  }
  if (auto parsed = TryParseToml(updated); !parsed) {
    return PackageError(
        "PKG0001",
        "cannot update manifest dependencies without corrupting TOML "
        "structure");
  }
  return updated;
}

}  // namespace
}  // namespace crux::project::internal

namespace crux::project {

std::expected<void, Error> TryAddDependency(const fs::path& root,
                                            const std::string& alias,
                                            const AddSource& source,
                                            bool locked, bool offline,
                                            const fs::path& logical_root) {
  if (auto ok = internal::RequireDependencyAlias(alias); !ok) {
    return ok;
  }
  const fs::path eff_logical_root =
      logical_root.empty() ? internal::NormalizeLogical(root)
                           : internal::NormalizeLogical(logical_root);
  const auto scope = internal::FindLockScope(root, eff_logical_root);
  if (!scope) return std::unexpected(scope.error());
  if (auto ok = internal::RefuseVirtualRoot(*scope, root, "add"); !ok) {
    return ok;
  }
  const auto lock = LockPath(scope->root);
  const auto manifest_path = internal::RequiredManifestIn(root);
  const bool from_git = !source.git.empty();
  const bool from_registry = source.is_registry;
  const int git_selectors =
      (!source.rev.empty() ? 1 : 0) + (!source.tag.empty() ? 1 : 0) +
      (!source.branch.empty() ? 1 : 0) + (!source.version.empty() ? 1 : 0);
  if (!from_registry && from_git == !source.path.empty()) {
    return internal::PackageError(
        "PKG0001",
        "add requires an alias and either --path DIRECTORY, --git URL "
        "[--rev H | --tag T | --branch B | --version V], or a registry "
        "package");
  }
  if (from_registry && (from_git || !source.path.empty())) {
    return internal::PackageError(
        "PKG0001", "add cannot combine registry package with --path or --git");
  }
  if (from_git && git_selectors != 1) {
    return internal::PackageError(
        "PKG0001",
        "add --git requires exactly one of --rev, --tag, "
        "--branch, or --version");
  }
  if (from_git && !source.subdir.empty() && !source.package.empty()) {
    return internal::PackageError(
        "PKG0001", "add --git cannot combine --subdir and --package");
  }
  if (!from_git && !from_registry &&
      (git_selectors != 0 || !source.subdir.empty() ||
       !source.package.empty())) {
    return internal::PackageError(
        "PKG0001",
        "add --rev, --tag, --branch, --version, --subdir, "
        "and --package require "
        "--git");
  }
  fs::path selected;
  toml::table entry;
  if (from_registry) {
    const std::string pkg_name =
        source.package.empty() ? alias : source.package;
    if (!valid_registry_package_name(pkg_name)) {
      return internal::PackageError("PKG0001",
                                    "add registry package name is invalid: " +
                                        internal::ShownKey(pkg_name));
    }
    const auto reg_cfg = try_resolve_registry_config(
        scope->root, source.registry, offline, !offline);
    if (!reg_cfg) return std::unexpected(reg_cfg.error());
    std::string req_ver = source.version;
    if (req_ver.empty()) {
      const auto versions = try_fetch_sparse_index(*reg_cfg, pkg_name, offline);
      if (!versions) return std::unexpected(versions.error());
      std::optional<SemVer> best_sv;
      std::string best_str;
      for (const auto& v : *versions) {
        if (v.yanked) {
          continue;
        }
        const auto sv = parse_semver(v.vers);
        if (sv && (!best_sv || *sv > *best_sv)) {
          best_sv = *sv;
          best_str = v.vers;
        }
      }
      if (!best_sv) {
        return internal::PackageError(
            "PKG0002",
            "no non-yanked versions available for registry package '" +
                pkg_name + "' in " + reg_cfg->canonical_url);
      }
      req_ver = "^" + best_str;
    } else if (!valid_semver_req(req_ver)) {
      return internal::PackageError(
          "PKG0001", "add registry version must be a valid semver requirement");
    }
    entry.insert("version", req_ver);
    if (!source.registry.empty()) {
      entry.insert("registry", source.registry);
    }
    if (pkg_name != alias) {
      entry.insert("package", pkg_name);
    }
  } else if (from_git) {
    // Untrusted URL / selectors: the same checks as a manifest row, before
    // anything is written.
    if (!valid_git_url(source.git)) {
      return internal::PackageError(
          "PKG0001",
          "add --git takes an https://, ssh://, file://, or user@host:path "
          "URL (<= 2048 bytes)");
    }
    entry = toml::table{{"git", source.git}};
    if (!source.rev.empty()) {
      if (!valid_git_rev_spec(source.rev)) {
        return internal::PackageError(
            "PKG0001",
            "add --rev takes a 7- to 64-digit lower-case hex commit hash");
      }
      entry.insert("rev", source.rev);
    } else if (!source.tag.empty()) {
      if (!valid_git_ref(source.tag)) {
        return internal::PackageError(
            "PKG0001",
            "add --tag takes 1..256 bytes of safe printable ASCII without "
            "whitespace, '..', or leading '-'");
      }
      entry.insert("tag", source.tag);
    } else if (!source.branch.empty()) {
      if (!valid_git_ref(source.branch)) {
        return internal::PackageError(
            "PKG0001",
            "add --branch takes 1..256 bytes of safe printable ASCII without "
            "whitespace, '..', or leading '-'");
      }
      entry.insert("branch", source.branch);
    } else {
      if (!valid_semver_req(source.version)) {
        return internal::PackageError(
            "PKG0001",
            "add --version takes a valid semver requirement (1..256 bytes)");
      }
      entry.insert("version", source.version);
    }
    if (!source.subdir.empty()) {
      if (!valid_git_subdir(source.subdir)) {
        return internal::PackageError(
            "PKG0001",
            "add --subdir takes a safe relative path (1..256 bytes)");
      }
      entry.insert("subdir", source.subdir);
    } else if (!source.package.empty()) {
      if (!valid_git_package_name(source.package)) {
        return internal::PackageError(
            "PKG0001",
            "add --package takes a valid package name (1..256 bytes)");
      }
      entry.insert("package", source.package);
    }
  } else {
    const fs::path logical_selected = internal::NormalizeLogical(source.path);
    std::error_code ec;
    selected = fs::weakly_canonical(logical_selected, ec);
    if (ec || !fs::is_directory(selected, ec) || ec) {
      return internal::PackageError(
          "PKG0002", "local dependency is unavailable: " +
                         (ec ? logical_selected.string() : selected.string()));
    }
    const std::string dep_path =
        logical_selected.lexically_relative(eff_logical_root).empty()
            ? internal::PortablePath(selected, root)
            : internal::PortablePath(logical_selected, eff_logical_root);
    entry = toml::table{{"path", dep_path}};
  }
  auto manifest = internal::ReadDocument(manifest_path);
  if (!manifest) return std::unexpected(manifest.error());
  auto* dependencies = (*manifest)["dependencies"].as_table();
  if (!dependencies) {
    manifest->insert("dependencies", toml::table{});
    dependencies = (*manifest)["dependencies"].as_table();
  }
  if (const auto* existing_node = dependencies->get(alias)) {
    bool same = false;
    if (from_registry) {
      const auto new_ver = entry["version"].value<std::string>().value_or("");
      const auto new_reg = entry["registry"].value<std::string>().value_or("");
      const auto new_pkg = entry["package"].value<std::string>().value_or("");
      if (const auto* s = existing_node->as_string()) {
        same = new_reg.empty() && new_pkg.empty() && s->get() == new_ver;
      } else if (const auto* t = existing_node->as_table()) {
        same = !t->contains("path") && !t->contains("git") &&
               (*t)["version"].value<std::string>().value_or("") == new_ver &&
               (*t)["registry"].value<std::string>().value_or("") == new_reg &&
               (*t)["package"].value<std::string>().value_or("") == new_pkg;
      }
    } else if (const auto* existing = existing_node->as_table()) {
      const auto old_path = (*existing)["path"].value<std::string>();
      const auto old_git = (*existing)["git"].value<std::string>();
      const auto old_rev = (*existing)["rev"].value<std::string>().value_or("");
      const auto old_tag = (*existing)["tag"].value<std::string>().value_or("");
      const auto old_branch =
          (*existing)["branch"].value<std::string>().value_or("");
      const auto old_version =
          (*existing)["version"].value<std::string>().value_or("");
      const auto old_subdir =
          (*existing)["subdir"].value<std::string>().value_or("");
      const auto old_package =
          (*existing)["package"].value<std::string>().value_or("");
      const auto old_resolved = [&]() -> fs::path {
        if (!old_path) {
          return {};
        }
        const fs::path given(*old_path);
        std::error_code ec;
        return fs::weakly_canonical(
            given.is_absolute() || given.has_root_name() ||
                    given.has_root_directory()
                ? given
                : internal::NormalizeLogical(eff_logical_root / given),
            ec);
      };
      same = from_git ? !old_path && old_git == source.git &&
                            old_rev == source.rev && old_tag == source.tag &&
                            old_branch == source.branch &&
                            old_version == source.version &&
                            old_subdir == source.subdir &&
                            old_package == source.package
                      : !old_git && old_path && old_resolved() == selected;
    }
    if (same) {
      auto resolved = TryResolve(root, locked, true, offline, eff_logical_root);
      if (!resolved) return std::unexpected(resolved.error());
      return {};
    }
  }
  if (locked) {
    return internal::PackageError(
        "PKG0007",
        "add would change dependency resolution under "
        "--locked; no files were modified");
  }
  std::optional<toml::table> existing_lock;
  std::error_code ec;
  if (fs::is_regular_file(lock, ec) && !ec) {
    auto doc = internal::ReadDocument(lock);
    if (!doc) return std::unexpected(doc.error());
    if (auto ok = internal::CheckLockFormat(*doc, lock); !ok) {
      return std::unexpected(ok.error());
    }
    existing_lock = std::move(*doc);
  }
  std::map<std::pair<std::string, std::string>, internal::GitKeepPin> kept_pins;
  std::map<std::pair<std::string, std::string>, internal::RegistryKeepPin>
      kept_reg_pins;
  if (existing_lock) {
    kept_pins = internal::ExtractLockPins(*existing_lock, scope->root,
                                          scope->logical_root, root, alias,
                                          nullptr, &kept_reg_pins);
  }
  const auto manifest_text =
      internal::UpdateManifestDependency(manifest_path, alias, entry);
  if (!manifest_text) return std::unexpected(manifest_text.error());
  dependencies->insert_or_assign(alias, entry);
  const auto git_fetch = offline ? GitFetch::offline : GitFetch::allowed;
  auto candidate = internal::ResolveFreshGraph(
      git_fetch, scope->root, &*manifest, scope->members, root,
      scope->logical_root, scope->logical_members,
      existing_lock ? &kept_pins : nullptr,
      existing_lock ? &kept_reg_pins : nullptr);
  if (!candidate) return std::unexpected(candidate.error());
  if (auto ok = internal::WritableMetadata(manifest_path); !ok) return ok;
  if (auto ok = internal::WritableMetadata(lock); !ok) return ok;
  // Check both sizes before writing either, so a refusal leaves the pair
  // consistent.
  auto encoded_lock = internal::EncodeLock(*candidate);
  if (!encoded_lock) return std::unexpected(encoded_lock.error());
  auto fresh_lock = std::move(*encoded_lock);
  if (existing_lock) {
    fresh_lock =
        internal::WithCImportRows(std::move(fresh_lock), *existing_lock);
  }
  const auto lock_text = internal::FormatDocument(fresh_lock);
  if (auto ok = internal::CheckMetadataSize(manifest_path, *manifest_text);
      !ok) {
    return ok;
  }
  if (auto ok = internal::CheckMetadataSize(lock, lock_text); !ok) return ok;
  // Both are staged before either is published; lock first, so a failed second
  // rename leaves the user-authored manifest exactly as it was.
  return internal::WriteIfChanged(
      {{lock, lock_text}, {manifest_path, *manifest_text}});
}

// Wave R6: remove once cli/lsp switch to Try*
void AddDependency(const fs::path& root, const std::string& alias,
                   const AddSource& source, bool locked, bool offline,
                   const fs::path& logical_root) {
  auto result =
      TryAddDependency(root, alias, source, locked, offline, logical_root);
  if (!result) {
    if (result.error().code.empty()) {
      throw std::runtime_error(result.error().what());
    }
    throw result.error();
  }
}

std::expected<Graph, Error> TryUpdate(const fs::path& root,
                                      const std::string& alias, bool offline,
                                      const fs::path& logical_root) {
  const auto git_fetch = offline ? GitFetch::offline : GitFetch::allowed;
  const auto scope = internal::FindLockScope(root, logical_root);
  if (!scope) return std::unexpected(scope.error());
  const auto lock = LockPath(scope->root);
  std::optional<toml::table> old;
  std::map<std::pair<std::string, std::string>, std::string> pinned;
  std::map<std::tuple<std::string, std::string, std::string>,
           std::pair<std::string, std::string>>
      pinned_reg;
  std::map<std::tuple<std::string, std::string, std::string>, std::string>
      old_tags;
  std::error_code ec;
  if (fs::is_regular_file(lock, ec) && !ec) {
    auto doc = internal::ReadDocument(lock);
    if (!doc) return std::unexpected(doc.error());
    if (auto ok = internal::CheckLockFormat(*doc, lock); !ok) {
      return std::unexpected(ok.error());
    }
    old = std::move(*doc);
    // The old lock is untrusted: validate every row strictly before using any
    // pin or warning text, and never echo untrusted values or open paths from
    // it.
    const auto* rows = (*old)["packages"].as_array();
    if (!rows) {
      return internal::PackageError("PKG0007",
                                    "invalid locked packages metadata");
    }
    for (const auto& node : *rows) {
      const auto* row = node.as_table();
      if (!row) {
        return internal::PackageError("PKG0007",
                                      "invalid locked package entry");
      }
      const auto source = (*row)["source"].value<std::string>();
      if (!source ||
          (*source != "path" && *source != "git" && *source != "registry")) {
        return internal::PackageError("PKG0007",
                                      "invalid locked package source");
      }
      if (*source == "registry") {
        const auto reg = (*row)["registry"].value<std::string>();
        const auto nm = (*row)["name"].value<std::string>();
        const auto ver = (*row)["version"].value<std::string>();
        const auto sha = (*row)["archive_sha256"].value<std::string>();
        const auto sum = (*row)["checksum"].value<std::string>();
        if (!reg || !nm || !ver || !sha || !sum || !valid_registry_url(*reg) ||
            !valid_registry_package_name(*nm) || !parse_semver(*ver) ||
            !internal::ValidLockChecksum(*sha) ||
            !internal::ValidLockChecksum(*sum)) {
          return internal::PackageError("PKG0007",
                                        "invalid locked registry source");
        }
        pinned_reg.emplace(std::tuple{*reg, *nm, *ver}, std::pair{*sha, *sum});
        continue;
      }
      if (*source != "git") {
        continue;
      }
      const auto git = (*row)["git"].value<std::string>();
      const auto rev = (*row)["rev"].value<std::string>();
      const auto sum = (*row)["checksum"].value<std::string>();
      if (!git || !rev || !sum || !valid_git_url(*git) ||
          !valid_git_rev(*rev) || !internal::ValidLockChecksum(*sum)) {
        return internal::PackageError("PKG0007", "invalid locked git source");
      }
      std::string sub;
      if (row->contains("subdir")) {
        const auto parsed_sub = (*row)["subdir"].value<std::string>();
        if (!parsed_sub || !internal::LockedSubdir(*parsed_sub)) {
          return internal::PackageError("PKG0007",
                                        "invalid locked git subdirectory");
        }
        sub = *parsed_sub;
      }
      const auto tags = internal::ReadLockGitRefs(*row, "tag", "tags",
                                                  "invalid locked git tag");
      if (!tags) return std::unexpected(tags.error());
      const auto branches = internal::ReadLockGitRefs(
          *row, "branch", "branches", "invalid locked git branch");
      if (!branches) return std::unexpected(branches.error());
      pinned.emplace(std::pair{*git, *rev}, *sum);
      for (const auto& t : *tags) {
        old_tags.emplace(std::tuple{*git, sub, t}, *rev);
      }
    }
  }
  std::map<std::pair<std::string, std::string>, internal::GitKeepPin> kept_pins;
  std::map<std::pair<std::string, std::string>, internal::RegistryKeepPin>
      kept_reg_pins;
  if (!alias.empty()) {
    if (auto ok = internal::RefuseVirtualRoot(*scope, root, "update ALIAS");
        !ok) {
      return std::unexpected(ok.error());
    }
    const auto manifest =
        internal::ReadDocument(internal::RequiredManifestIn(root));
    if (!manifest) return std::unexpected(manifest.error());
    const auto* deps_tbl = (*manifest)["dependencies"].as_table();
    const auto* dep_node = deps_tbl ? deps_tbl->get(alias) : nullptr;
    if (!ValidAlias(alias) || !dep_node) {
      return internal::PackageError(
          "PKG0001", "update names no dependency of the root package: " +
                         internal::ShownKey(alias));
    }
    std::string locked_rev;
    if (old) {
      kept_pins =
          internal::ExtractLockPins(*old, scope->root, scope->logical_root,
                                    root, alias, &locked_rev, &kept_reg_pins);
    }
    if (const auto* entry = dep_node->as_table()) {
      const auto url = (*entry)["git"].value<std::string>();
      if (url && !offline) {
        const auto manifest_rev =
            (*entry)["rev"].value<std::string>().value_or("");
        const std::string& discard_rev =
            valid_git_rev(manifest_rev) ? manifest_rev : locked_rev;
        if (!discard_rev.empty()) {
          if (auto ok = try_discard_git_checkout(*url, discard_rev); !ok) {
            return std::unexpected(ok.error());
          }
        }
      }
    }
  }
  auto graph = internal::ResolveFreshGraph(
      git_fetch, scope->root, nullptr, scope->members, {}, scope->logical_root,
      scope->logical_members, (!alias.empty() && old) ? &kept_pins : nullptr,
      (!alias.empty() && old) ? &kept_reg_pins : nullptr);
  if (!graph) return std::unexpected(graph.error());
  if (old) {
    for (const auto& [id, package] : graph->packages) {
      (void)id;
      if (!package.registry.empty()) {
        const auto found_reg =
            pinned_reg.find({package.registry, package.name, package.version});
        if (found_reg != pinned_reg.end() &&
            (found_reg->second.first != package.archive_sha256 ||
             found_reg->second.second != package.checksum)) {
          return internal::PackageError(
              "PKG0007",
              "registry package content changed under locked version " +
                  package.name + "@" + package.version);
        }
      }
      const auto found = pinned.find({package.git, package.rev});
      if (!package.git.empty() && found != pinned.end() &&
          found->second != package.checksum) {
        return internal::PackageError(
            "PKG0007",
            "git dependency content changed under its locked rev (history "
            "rewritten or cache tampered); " +
                lock.filename().string() + " was not changed: " + package.git +
                " " + package.rev);
      }
      if (!package.git.empty()) {
        for (const auto& tag : package.git_tags) {
          if (const auto prev =
                  old_tags.find({package.git, package.subdir, tag});
              prev != old_tags.end() && prev->second != package.rev) {
            graph->warnings.push_back("git tag '" + tag + "' for " +
                                      package.git + " moved from " +
                                      prev->second + " to " + package.rev);
          }
        }
      }
    }
  }
  auto encoded = internal::EncodeLock(*graph);
  if (!encoded) return std::unexpected(encoded.error());
  auto fresh = std::move(*encoded);
  if (old) {
    fresh = internal::WithCImportRows(std::move(fresh), *old);
  }
  if (auto ok = internal::WriteMetadata(lock, internal::FormatDocument(fresh));
      !ok) {
    return std::unexpected(ok.error());
  }
  auto warnings = std::move(graph->warnings);
  internal::MemberView(*graph, root, *scope);
  graph->warnings = std::move(warnings);
  return std::move(*graph);
}

// Wave R6: remove once cli/lsp switch to Try*
Graph Update(const fs::path& root, const std::string& alias, bool offline,
             const fs::path& logical_root) {
  auto result = TryUpdate(root, alias, offline, logical_root);
  if (!result) {
    if (result.error().code.empty()) {
      throw std::runtime_error(result.error().what());
    }
    throw result.error();
  }
  return std::move(*result);
}

}  // namespace crux::project
