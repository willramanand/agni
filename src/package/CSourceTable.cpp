#include "package/CSourceTable.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <utility>

#include "git_source.hpp"
#include "package/CImportTable.hpp"
#include "package/CInputs.hpp"
#include "package/Diagnostic.hpp"
#include "package/PanicPolicy.hpp"
#include "target.hpp"
#include "toml_include.hpp"

namespace Agni::project::internal {
namespace fs = std::filesystem;

std::expected<std::map<std::string, CSource>, Error> CSourcesFromToml(
    const toml::node& node) {
  const auto* tables = node.as_table();
  if (!tables) {
    return PackageError(
        "PKG0001", "[c-source] must be a table of [c-source.<name>] tables");
  }
  if (tables->size() > kMaxCSources) {
    return PackageError("PKG0001", "[c-source] holds at most " +
                                       std::to_string(kMaxCSources) +
                                       " tables");
  }
  size_t total = 0;
  const auto text_of = [&](const toml::node& value, const std::string& where)
      -> std::expected<std::string, Error> {
    const auto* entry = value.as_string();
    if (!entry || entry->get().empty()) {
      return PackageError("PKG0001", where + " must be a non-empty string");
    }
    const auto& s = entry->get();
    if (s.find('\0') != std::string::npos ||
        s.find('\n') != std::string::npos ||
        s.find('\r') != std::string::npos) {
      return PackageError("PKG0001",
                          where + " must not contain control characters");
    }
    total += s.size();
    if (total > kMaxCSourceTotalBytes) {
      return PackageError("PKG0001", "[c-source] strings exceed " +
                                         std::to_string(kMaxCSourceTotalBytes) +
                                         " bytes together");
    }
    return s;
  };
  const auto rel_path = [&](const std::string& raw, const std::string& where)
      -> std::expected<fs::path, Error> {
    if (raw.front() == '-') {
      return PackageError("PKG0001", where + " path must not start with '-'");
    }
    const fs::path p(raw);
    if (p.is_absolute() || p.has_root_name() || p.has_root_directory()) {
      return PackageError("PKG0001", where + " must be a relative path");
    }
    for (const auto& seg : p) {
      if (seg == "..") {
        return PackageError("PKG0001", where + " must not contain '..'");
      }
    }
    return p;
  };
  std::map<std::string, CSource> result;
  for (const auto& [key, value] : *tables) {
    const std::string name(key.str());
    if (name.size() > 64 || !CImportIdentifier(name)) {
      return PackageError(
          "PKG0001",
          "[c-source.*] names must be ASCII identifiers (<= 64 bytes)");
    }
    const std::string where = "[c-source." + name + "]";
    const auto* table = value.as_table();
    if (!table) {
      return PackageError("PKG0001", where + " must be a table");
    }
    CSource cs;
    cs.name = name;
    for (const auto& [field, entry] : *table) {
      const auto k = field.str();
      if (k == "lang") {
        auto s = text_of(entry, where + " lang");
        if (!s) return std::unexpected(s.error());
        cs.lang = std::move(*s);
        if (cs.lang != "c" && cs.lang != "c++") {
          return PackageError("PKG0001",
                              where + " lang must be \"c\" or \"c++\"");
        }
      } else if (k == "std") {
        auto s = text_of(entry, where + " std");
        if (!s) return std::unexpected(s.error());
        cs.std_ver = std::move(*s);
      } else if (k == "git") {
        auto s = text_of(entry, where + " git");
        if (!s) return std::unexpected(s.error());
        cs.git = std::move(*s);
        if (!valid_git_url(cs.git)) {
          return PackageError(
              "PKG0001",
              where + " git must be a valid https://, ssh://, or file:// URL");
        }
      } else if (k == "rev") {
        auto s = text_of(entry, where + " rev");
        if (!s) return std::unexpected(s.error());
        cs.rev = std::move(*s);
        if (!valid_git_rev(cs.rev)) {
          return PackageError(
              "PKG0001",
              where + " rev must be a full 40- or 64-digit commit hash");
        }
      } else if (k == "path") {
        auto s = text_of(entry, where + " path");
        if (!s) return std::unexpected(s.error());
        auto p = rel_path(*s, where + " path");
        if (!p) return std::unexpected(p.error());
        cs.path = std::move(*p);
      } else if (k == "subdir") {
        auto s = text_of(entry, where + " subdir");
        if (!s) return std::unexpected(s.error());
        auto p = rel_path(*s, where + " subdir");
        if (!p) return std::unexpected(p.error());
        cs.subdir = std::move(*p);
      } else if (k == "files") {
        const auto* list = entry.as_array();
        if (!list || list->size() > kMaxCSourceFiles) {
          return PackageError("PKG0001",
                              where + " files must be an array of at most " +
                                  std::to_string(kMaxCSourceFiles) + " paths");
        }
        for (const auto& item : *list) {
          auto s = text_of(item, where + " files");
          if (!s) return std::unexpected(s.error());
          auto p = rel_path(*s, where + " files");
          if (!p) return std::unexpected(p.error());
          cs.files.push_back(std::move(*p));
        }
      } else if (k == "includes") {
        const auto* list = entry.as_array();
        if (!list || list->size() > kMaxCSourceIncludes) {
          return PackageError("PKG0001", where + " includes holds at most " +
                                             std::to_string(kMaxCSourceIncludes) +
                                             " dirs");
        }
        for (const auto& item : *list) {
          auto s = text_of(item, where + " includes");
          if (!s) return std::unexpected(s.error());
          auto p = rel_path(*s, where + " includes");
          if (!p) return std::unexpected(p.error());
          cs.includes.push_back(std::move(*p));
        }
      } else if (k == "headers") {
        const auto* list = entry.as_array();
        if (!list || list->size() > kMaxCSourceIncludes) {
          return PackageError("PKG0001", where + " headers holds at most " +
                                             std::to_string(kMaxCSourceIncludes) +
                                             " headers");
        }
        for (const auto& item : *list) {
          auto s = text_of(item, where + " headers");
          if (!s) return std::unexpected(s.error());
          auto p = rel_path(*s, where + " headers");
          if (!p) return std::unexpected(p.error());
          cs.headers.push_back(std::move(*p));
        }
      } else if (k == "defines") {
        const auto* defs = entry.as_table();
        if (!defs || defs->size() > kMaxCSourceDefines) {
          return PackageError(
              "PKG0001", where + " defines must be a table of at most " +
                             std::to_string(kMaxCSourceDefines) + " entries");
        }
        for (const auto& [dk, dv] : *defs) {
          if (!ValidCSymbol(dk.str())) {
            return PackageError(
                "PKG0001", where + " define key must be a valid C identifier");
          }
          const auto val =
              text_of(dv, where + " defines." + std::string(dk.str()));
          if (!val) return std::unexpected(val.error());
          const bool printable =
              std::all_of(val->begin(), val->end(),
                          [](char c) { return c >= ' ' && c <= '~'; });
          if (val->size() > kMaxCSourceDefineBytes || !printable) {
            return PackageError(
                "PKG0001", where +
                               " define value must be printable ASCII (<= " +
                               std::to_string(kMaxCSourceDefineBytes) +
                               " bytes)");
          }
          cs.defines.emplace(std::string(dk.str()), *val);
        }
      } else if (k == "module") {
        auto s = text_of(entry, where + " module");
        if (!s) return std::unexpected(s.error());
        cs.module = std::move(*s);
        const auto segs = CImportSegments(cs.module);
        if (segs.empty() ||
            !std::all_of(segs.begin(), segs.end(), CImportIdentifier) ||
            segs.front() == "std" || segs.front() == "crux" ||
            segs.front() == "agni") {
          return PackageError(
              "PKG0001",
              where + " module must be valid Agni identifier segments");
        }
      } else if (k == "license") {
        auto s = text_of(entry, where + " license");
        if (!s) return std::unexpected(s.error());
        cs.license = std::move(*s);
        if (cs.license.size() > 128) {
          return PackageError("PKG0001", where + " license exceeds 128 bytes");
        }
      } else if (k == "notice") {
        auto s = text_of(entry, where + " notice");
        if (!s) return std::unexpected(s.error());
        auto p = rel_path(*s, where + " notice");
        if (!p) return std::unexpected(p.error());
        cs.notice = std::move(*p);
      } else if (k == "links") {
        const auto* ltbl = entry.as_table();
        if (!ltbl) {
          return PackageError(
              "PKG0001", where +
                             " links must be a table by OS "
                             "(windows/linux/macos/all)");
        }
        for (const auto& [os_key, os_val] : *ltbl) {
          const auto os = os_key.str();
          if (os != "windows" && os != "linux" && os != "macos" &&
              os != "all") {
            return PackageError(
                "PKG0001",
                where + " links keys may only be windows, linux, macos, all");
          }
          const auto* list = os_val.as_array();
          if (!list || list->size() > max_link_libraries) {
            return PackageError("PKG0001",
                                where + " links." + std::string(os) +
                                    " must be an array of library names");
          }
          auto& libs = cs.links[std::string(os)];
          for (const auto& lib_item : *list) {
            const auto lib = text_of(lib_item, where + " links");
            if (!lib) return std::unexpected(lib.error());
            if (!valid_link_library(*lib)) {
              return PackageError("PKG0001",
                                  where + " link library name is invalid");
            }
            libs.push_back(*lib);
          }
        }
      } else if (k == "feature") {
        auto s = text_of(entry, where + " feature");
        if (!s) return std::unexpected(s.error());
        cs.feature = std::move(*s);
        if (!Agni::valid_build_name(cs.feature)) {
          return PackageError(
              "PKG0001",
              where + " feature must be a valid feature identifier");
        }
      } else if (k == "symbol_prefix") {
        auto s = text_of(entry, where + " symbol_prefix");
        if (!s) return std::unexpected(s.error());
        cs.symbol_prefix = std::move(*s);
        if (cs.symbol_prefix.size() > 64 || !ValidCSymbol(cs.symbol_prefix)) {
          return PackageError(
              "PKG0001",
              where + " symbol_prefix must be a valid C identifier (<= 64)");
        }
      } else {
        return PackageError(
            "PKG0001", where +
                           " supports only typed fields (raw compiler "
                           "flags and unknown key '" +
                           ShownKey(k) + "' are forbidden)");
      }
    }
    if (cs.git.empty() != cs.rev.empty()) {
      return PackageError(
          "PKG0001", where + " git and rev must be specified together");
    }
    if (!cs.git.empty() && !cs.path.empty()) {
      return PackageError("PKG0001", where + " cannot specify both git and path");
    }
    if (cs.git.empty() && !cs.subdir.empty()) {
      return PackageError("PKG0001", where + " subdir is only valid with git");
    }
    if (cs.files.empty()) {
      return PackageError("PKG0001",
                          where + " requires at least one entry in files");
    }
    if (!cs.std_ver.empty()) {
      if (cs.lang == "c" && cs.std_ver != "c99" && cs.std_ver != "c11" &&
          cs.std_ver != "c17" && cs.std_ver != "c23") {
        return PackageError(
            "PKG0001", where + " std for C must be one of c99, c11, c17, c23");
      }
      if (cs.lang == "c++" && cs.std_ver != "c++17" && cs.std_ver != "c++20") {
        return PackageError(
            "PKG0001", where + " std for C++ must be one of c++17, c++20");
      }
    }
    if (!cs.module.empty() && cs.headers.empty()) {
      return PackageError(
          "PKG0001", where + " module requires at least one header in headers");
    }
    result.emplace(name, std::move(cs));
  }
  return result;
}

}  // namespace Agni::project::internal
