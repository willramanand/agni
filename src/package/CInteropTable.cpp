#include "package/CInteropTable.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <utility>

#include "package/CImportTable.hpp"
#include "package/CInputs.hpp"
#include "package/Diagnostic.hpp"
#include "package/LinkInputs.hpp"
#include "package/PanicPolicy.hpp"
#include "target.hpp"
#include "toml_include.hpp"

namespace Agni::project::internal {
namespace fs = std::filesystem;

std::expected<CInteropSpec, Error> CInteropFromToml(const toml::node& node,
                                                     bool is_root) {
  const auto* root_table = node.as_table();
  if (!root_table) {
    return PackageError("PKG0001", "[c-interop] must be a table");
  }
  size_t total_bytes = 0;
  const auto text_of = [&](const toml::node& value, const std::string& where)
      -> std::expected<std::string, Error> {
    const auto* entry = value.as_string();
    if (!entry || entry->get().empty()) {
      return PackageError("PKG0001", where + " must be a non-empty string");
    }
    const auto& s = entry->get();
    if (!std::all_of(s.begin(), s.end(),
                     [](unsigned char c) { return c >= 0x20 && c < 0x7f; })) {
      return PackageError("PKG0001",
                          where + " must contain printable ASCII only");
    }
    total_bytes += s.size();
    if (total_bytes > kMaxCImportTotalBytes) {
      return PackageError("PKG0001", "[c-interop] strings exceed " +
                                         std::to_string(kMaxCImportTotalBytes) +
                                         " bytes together");
    }
    return s;
  };
  const auto list_of = [&](const toml::node& value, const std::string& where,
                           size_t limit)
      -> std::expected<const toml::array*, Error> {
    const auto* list = value.as_array();
    if (!list) {
      return PackageError("PKG0001", where + " must be an array of strings");
    }
    if (list->size() > limit) {
      return PackageError("PKG0001", where + " holds at most " +
                                         std::to_string(limit) + " entries");
    }
    return list;
  };
  const auto check_interop_path =
      [&](const std::string& raw,
          const std::string& where) -> std::expected<void, Error> {
    if (raw.size() > 4096) {
      return PackageError("PKG0001", where + " path exceeds 4096 bytes");
    }
    if (raw.starts_with("${")) {
      if (!is_root) {
        return PackageError(
            "PKG0001",
            where + ": ${ENV} path roots are restricted to the root package");
      }
      const size_t close = raw.find('}');
      if (close == std::string::npos || close == 2) {
        return PackageError("PKG0001",
                            where + ": malformed ${ENV} path syntax");
      }
      const std::string_view env_name =
          std::string_view(raw).substr(2, close - 2);
      if (!ValidCSymbol(env_name)) {
        return PackageError(
            "PKG0001",
            where + ": invalid environment variable name in ${ENV}");
      }
      const std::string_view rest = std::string_view(raw).substr(close + 1);
      if (!rest.empty()) {
        if (rest.front() != '/') {
          return PackageError(
              "PKG0001", where + ": ${ENV} sub-path must use '/' separator");
        }
        const std::string_view sub = rest.substr(1);
        if (sub.find('\\') != std::string_view::npos ||
            sub.find(':') != std::string_view::npos) {
          return PackageError(
              "PKG0001",
              where + ": ${ENV} sub-path contains invalid characters");
        }
        const fs::path rel{std::string(sub)};
        for (const auto& seg : rel) {
          if (seg == "..") {
            return PackageError("PKG0001",
                                where + ": ${ENV} sub-path cannot contain "
                                        "'..'");
          }
        }
      }
      return {};
    }
    if (raw.find("${") != std::string::npos) {
      return PackageError(
          "PKG0001",
          where + ": ${ENV} interpolation is only valid at path start");
    }
    if (raw.front() == '/' || raw.front() == '\\' || raw.front() == '-' ||
        raw.find('\\') != std::string::npos ||
        raw.find(':') != std::string::npos) {
      return PackageError("PKG0001",
                          where + " must be a package-relative path");
    }
    for (const auto& seg : fs::path(raw)) {
      if (seg == "..") {
        return PackageError("PKG0001", where + " path cannot contain '..'");
      }
    }
    return {};
  };
  const auto check_header_spec =
      [&](const std::string& raw,
          const std::string& where) -> std::expected<void, Error> {
    if (raw.size() > 512) {
      return PackageError("PKG0001",
                          where + " header specifier exceeds 512 bytes");
    }
    std::string_view inner = raw;
    if (inner.size() >= 2 && inner.front() == '<' && inner.back() == '>') {
      inner = inner.substr(1, inner.size() - 2);
    }
    if (inner.empty() || inner.front() == '/' || inner.front() == '\\' ||
        inner.find('\\') != std::string_view::npos ||
        inner.find(':') != std::string_view::npos ||
        inner.find('<') != std::string_view::npos ||
        inner.find('>') != std::string_view::npos) {
      return PackageError("PKG0001", where + " invalid header specifier");
    }
    for (const auto& seg : fs::path(std::string(inner))) {
      if (seg == "." || seg == "..") {
        return PackageError(
            "PKG0001", where + " header specifier cannot contain '.' or '..'");
      }
    }
    return {};
  };
  const auto stem_alias = [&](const std::string& raw, const std::string& where)
      -> std::expected<std::string, Error> {
    std::string_view inner = raw;
    if (inner.size() >= 2 && inner.front() == '<' && inner.back() == '>') {
      inner = inner.substr(1, inner.size() - 2);
    }
    const std::string stem = fs::path(std::string(inner)).stem().string();
    std::string alias;
    alias.reserve(stem.size());
    for (char c : stem) {
      const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                         (c >= '0' && c <= '9');
      alias.push_back((alnum || c == '_') ? c : '_');
    }
    if (!CImportIdentifier(alias)) {
      return PackageError("PKG0001", where + " derived header alias '" +
                                         ShownKey(alias) +
                                         "' is not a valid Agni identifier");
    }
    return alias;
  };
  const auto canonical_target_key =
      [&](std::string_view raw,
          const std::string& where) -> std::expected<std::string, Error> {
    if (const auto* t = find_target(raw)) {
      return std::string(t->name);
    }
    for (const auto& desc : target_descriptions()) {
      if (desc.llvm_triple == raw) {
        return std::string(desc.name);
      }
    }
    return PackageError("PKG0001",
                        where + " unknown target '" + ShownKey(raw) + "'");
  };
  const auto parse_config_fields =
      [&](const toml::table& tbl, const std::string& where, bool allow_subtables,
          CInteropConfig& out, CInteropSpec* spec_root,
          std::map<std::string, CInteropConfig>* sub_targets)
      -> std::expected<void, Error> {
    for (const auto& [field, value] : tbl) {
      const auto k = field.str();
      if (k == "include_dirs" || k == "include") {
        const auto list =
            list_of(value, where + " " + std::string(k), kMaxCImportIncludes);
        if (!list) {
          return std::unexpected(list.error());
        }
        for (const auto& item : **list) {
          const auto s = text_of(item, where + " " + std::string(k));
          if (!s) {
            return std::unexpected(s.error());
          }
          if (auto ok = check_interop_path(*s, where + " " + std::string(k));
              !ok) {
            return ok;
          }
          out.include_dirs.push_back(*s);
        }
      } else if (k == "system_includes" || k == "system_include") {
        const auto list =
            list_of(value, where + " " + std::string(k), kMaxCImportIncludes);
        if (!list) {
          return std::unexpected(list.error());
        }
        for (const auto& item : **list) {
          const auto s = text_of(item, where + " " + std::string(k));
          if (!s) {
            return std::unexpected(s.error());
          }
          if (auto ok = check_interop_path(*s, where + " " + std::string(k));
              !ok) {
            return ok;
          }
          out.system_includes.push_back(*s);
        }
      } else if (k == "defines" || k == "define") {
        const auto list =
            list_of(value, where + " " + std::string(k), kMaxCImportDefines);
        if (!list) {
          return std::unexpected(list.error());
        }
        for (const auto& item : **list) {
          const auto def = text_of(item, where + " " + std::string(k));
          if (!def) {
            return std::unexpected(def.error());
          }
          const auto eq = def->find('=');
          if (def->size() > kMaxCImportDefineBytes ||
              !ValidCSymbol(std::string_view(*def).substr(0, eq))) {
            return PackageError("PKG0001",
                                where +
                                    " defines must be NAME or NAME=VALUE with "
                                    "valid C identifier");
          }
          out.defines.push_back(*def);
        }
      } else if (k == "libs") {
        const auto list = list_of(value, where + " libs", max_link_libraries);
        if (!list) {
          return std::unexpected(list.error());
        }
        for (const auto& item : **list) {
          const auto lib = text_of(item, where + " libs");
          if (!lib) {
            return std::unexpected(lib.error());
          }
          if (!valid_link_library(*lib) ||
              lib->find("..") != std::string::npos) {
            return PackageError("PKG0001",
                                where + " libs must be bare library names");
          }
          out.libs.push_back(*lib);
        }
      } else if (k == "library_dirs" || k == "library-dirs") {
        const auto list =
            list_of(value, where + " " + std::string(k), kMaxLibraryDirs);
        if (!list) {
          return std::unexpected(list.error());
        }
        for (const auto& item : **list) {
          const auto s = text_of(item, where + " " + std::string(k));
          if (!s) {
            return std::unexpected(s.error());
          }
          if (auto ok = check_interop_path(*s, where + " " + std::string(k));
              !ok) {
            return ok;
          }
          out.library_dirs.push_back(*s);
        }
      } else if (k == "pkg_config" || k == "pkg-config") {
        if (!is_root) {
          return PackageError(
              "PKG0001",
              where + ": pkg_config is restricted to the root package");
        }
        const auto list = list_of(value, where + " " + std::string(k), 64);
        if (!list) {
          return std::unexpected(list.error());
        }
        for (const auto& item : **list) {
          const auto pkg = text_of(item, where + " " + std::string(k));
          if (!pkg) {
            return std::unexpected(pkg.error());
          }
          if (pkg->size() > 256 || pkg->front() == '-') {
            return PackageError(
                "PKG0001", where + " pkg_config entry cannot start with '-'");
          }
          out.pkg_config.push_back(*pkg);
        }
      } else if (k == "overlay") {
        const auto ov = text_of(value, where + " overlay");
        if (!ov) {
          return std::unexpected(ov.error());
        }
        if (auto ok = check_interop_path(*ov, where + " overlay"); !ok) {
          return ok;
        }
        out.overlay = *ov;
      } else if (k == "clang_builtins" || k == "clang-builtins") {
        const auto* flag = value.as_boolean();
        if (!flag) {
          return PackageError("PKG0001",
                              where + " clang_builtins must be true or false");
        }
        out.clang_builtins = flag->get();
      } else if (k == "strip_prefix" || k == "strip-prefix") {
        const auto prefix = text_of(value, where + " strip_prefix");
        if (!prefix) {
          return std::unexpected(prefix.error());
        }
        if (prefix->size() > 255 || !ValidCSymbol(*prefix)) {
          return PackageError(
              "PKG0001",
              where + " strip_prefix must be an ASCII C identifier");
        }
        out.strip_prefix = *prefix;
      } else if (k == "dylib_table" || k == "dylib-table") {
        const auto dylib = text_of(value, where + " dylib_table");
        if (!dylib) {
          return std::unexpected(dylib.error());
        }
        if (dylib->size() > 255 || !CImportIdentifier(*dylib)) {
          return PackageError(
              "PKG0001", where + " dylib_table must be an ASCII identifier");
        }
        out.dylib_table = *dylib;
      } else if (k == "headers") {
        if (const auto* arr = value.as_array()) {
          if (arr->size() > kMaxCImports) {
            return PackageError("PKG0001", where + " headers holds at most " +
                                               std::to_string(kMaxCImports) +
                                               " entries");
          }
          for (const auto& item : *arr) {
            const auto h = text_of(item, where + " headers");
            if (!h) {
              return std::unexpected(h.error());
            }
            if (auto ok = check_header_spec(*h, where + " headers"); !ok) {
              return ok;
            }
            const auto alias = stem_alias(*h, where + " headers");
            if (!alias) {
              return std::unexpected(alias.error());
            }
            if (!out.headers.emplace(*alias, *h).second) {
              std::string msg = where;
              msg += " headers derives duplicate alias '";
              msg += *alias;
              msg += '\'';
              return PackageError("PKG0001", msg);
            }
          }
        } else if (const auto* htbl = value.as_table()) {
          if (htbl->size() > kMaxCImports) {
            return PackageError("PKG0001", where + " headers holds at most " +
                                               std::to_string(kMaxCImports) +
                                               " entries");
          }
          for (const auto& [hk, hv] : *htbl) {
            const std::string alias(hk.str());
            if (!CImportIdentifier(alias)) {
              return PackageError(
                  "PKG0001",
                  where + " headers alias must be an Agni identifier");
            }
            std::string field_where = where;
            field_where += " headers.";
            field_where += alias;
            const auto h = text_of(hv, field_where);
            if (!h) {
              return std::unexpected(h.error());
            }
            if (auto ok = check_header_spec(*h, field_where); !ok) {
              return ok;
            }
            out.headers.emplace(alias, *h);
          }
        } else {
          return PackageError("PKG0001",
                              where + " headers must be an array or table");
        }
      } else if (!allow_subtables && k == "header") {
        const auto h = text_of(value, where + " header");
        if (!h) {
          return std::unexpected(h.error());
        }
        if (auto ok = check_header_spec(*h, where + " header"); !ok) {
          return ok;
        }
        out.header = *h;
      } else if (!allow_subtables && k == "module") {
        const auto mod = text_of(value, where + " module");
        if (!mod) {
          return std::unexpected(mod.error());
        }
        const auto segs = CImportSegments(*mod);
        if (segs.size() < 2 ||
            !std::all_of(segs.begin(), segs.end(), CImportIdentifier)) {
          return PackageError(
              "PKG0001", where + " module must be identifiers joined by ::");
        }
        if (segs.front() == "std" || segs.front() == "crux" ||
            segs.front() == "agni") {
          return PackageError("PKG0001",
                              where + " module must not use reserved root");
        }
        out.module = *mod;
      } else if (k == "target" && (spec_root || sub_targets)) {
        const auto* ttbl = value.as_table();
        if (!ttbl) {
          return PackageError(
              "PKG0001", where + ".target must be a table of target tables");
        }
        (void)ttbl;  // handled in target pass below
      } else if (allow_subtables && value.is_table()) {
        // handled as named sub-table below
      } else {
        return PackageError("PKG0001",
                            where + " unsupported key: " + ShownKey(k));
      }
    }
    return {};
  };
  const auto parse_target_map =
      [&](const toml::table& parent, const std::string& parent_where,
          std::map<std::string, CInteropConfig>& dest)
      -> std::expected<void, Error> {
    if (!parent.contains("target")) {
      return {};
    }
    const auto* ttbl = parent["target"].as_table();
    for (const auto& [tk, tv] : *ttbl) {
      const auto tkey =
          canonical_target_key(tk.str(), parent_where + ".target");
      if (!tkey) {
        return std::unexpected(tkey.error());
      }
      const auto* child = tv.as_table();
      std::string target_where = parent_where;
      target_where += ".target.";
      target_where += *tkey;
      if (!child) {
        return PackageError("PKG0001", target_where + " must be a table");
      }
      CInteropConfig cfg;
      if (auto ok = parse_config_fields(*child, target_where, false, cfg,
                                        nullptr, nullptr);
          !ok) {
        return ok;
      }
      dest.emplace(*tkey, std::move(cfg));
    }
    return {};
  };

  CInteropSpec spec;
  spec.present = true;
  if (auto ok = parse_config_fields(*root_table, "[c-interop]", true, spec.base,
                                    &spec, nullptr);
      !ok) {
    return std::unexpected(ok.error());
  }
  if (auto ok = parse_target_map(*root_table, "[c-interop]", spec.targets);
      !ok) {
    return std::unexpected(ok.error());
  }
  for (const auto& [k, v] : *root_table) {
    if (!v.is_table() || k.str() == "target" || k.str() == "headers") {
      continue;
    }
    const std::string name(k.str());
    if (!CImportIdentifier(name)) {
      return PackageError("PKG0001", "[c-interop." + ShownKey(name) +
                                         "] must be an ASCII identifier");
    }
    if (spec.named.size() >= kMaxCImports) {
      return PackageError("PKG0001", "[c-interop] holds at most " +
                                         std::to_string(kMaxCImports) +
                                         " sub-tables");
    }
    const std::string sub_where = "[c-interop." + name + "]";
    CInteropConfig sub_cfg;
    std::map<std::string, CInteropConfig> sub_tmap;
    if (auto ok = parse_config_fields(*v.as_table(), sub_where, false, sub_cfg,
                                      nullptr, &sub_tmap);
        !ok) {
      return std::unexpected(ok.error());
    }
    if (auto ok = parse_target_map(*v.as_table(), sub_where, sub_tmap); !ok) {
      return std::unexpected(ok.error());
    }
    spec.named.emplace(name, std::move(sub_cfg));
    if (!sub_tmap.empty()) {
      spec.named_targets.emplace(name, std::move(sub_tmap));
    }
  }
  return spec;
}

}  // namespace Agni::project::internal
