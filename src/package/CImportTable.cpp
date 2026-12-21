#include "package/CImportTable.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "package/CInputs.hpp"
#include "package/Diagnostic.hpp"
#include "package/ManifestPathOptions.hpp"
#include "syntax/Identifier.hpp"
#include "toml_include.hpp"

namespace Agni::project::internal {
namespace fs = std::filesystem;
namespace {

// R6a.9e (D985): `[c-import.<name>]` is untrusted input. Names and module
// segments are ASCII identifiers that are not Agni reserved words; `std`,
// `crux` and `agni` roots are reserved; paths are relative, without `..`, and
// their canonical form (symlinks resolved) stays inside the package root;
// counts and bytes are bounded. Values are never echoed (the table name is,
// once valid). ASCII lower case: cache paths compare case-insensitively on
// Windows / macOS file systems.
std::string CImportFolded(std::string_view text) {
  std::string lower(text);
  std::transform(
      lower.begin(), lower.end(), lower.begin(),
      [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return lower;
}

}  // namespace
}  // namespace Agni::project::internal

namespace Agni::project::internal {

bool CImportIdentifier(std::string_view text) {
  if (text.empty() || text.size() > 255 || ReservedWord(text) ||
      !((text[0] >= 'a' && text[0] <= 'z') ||
        (text[0] >= 'A' && text[0] <= 'Z') || text[0] == '_')) {
    return false;
  }
  if (!std::all_of(text.begin(), text.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_';
      })) {
    return false;
  }
  // Segments become cache file names: a Windows device name (`nul.agni`,
  // `com1.agni`) would write to the device, not a file.
  static const std::set<std::string> kDevices = {
      "con",  "prn",  "aux",  "nul",  "com1", "com2", "com3", "com4",
      "com5", "com6", "com7", "com8", "com9", "lpt1", "lpt2", "lpt3",
      "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"};
  return !kDevices.contains(CImportFolded(text));
}

std::vector<std::string> CImportSegments(std::string_view path) {
  std::vector<std::string> segments;
  size_t start = 0;
  while (true) {
    const size_t end = path.find("::", start);
    segments.emplace_back(
        path.substr(start, end == std::string_view::npos ? end : end - start));
    if (end == std::string_view::npos) {
      return segments;
    }
    start = end + 2;
  }
}

}  // namespace Agni::project::internal

namespace Agni::project::internal {
namespace {

std::expected<fs::path, Error> CImportPath(const fs::path& root,
                                            const std::string& relative,
                                            const std::string& where,
                                            bool directory) {
  return ResolveRelativeManifestPath(root, relative, where, true, directory);
}

std::expected<fs::path, Error> CImportEnvRoot(const std::string& text,
                                               const std::string& where,
                                               fs::path& base_out) {
  return ResolveEnvManifestPath(text, where, base_out, true);
}

// `env_bases` collects the canonical `${NAME}` value of each env-rooted entry:
// bind-c confines the generation to it (not to the entry, which it would
// canonicalize to the same place).
std::expected<fs::path, Error> CImportRoot(const fs::path& root,
                                            const std::string& text,
                                            const std::string& where,
                                            std::vector<fs::path>& env_bases) {
  if (!text.starts_with("${")) {
    return CImportPath(root, text, where, true);
  }
  fs::path base;
  auto path = CImportEnvRoot(text, where, base);
  if (!path) {
    return path;
  }
  if (std::find(env_bases.begin(), env_bases.end(), base) == env_bases.end()) {
    env_bases.push_back(std::move(base));
  }
  return path;
}

}  // namespace
}  // namespace Agni::project::internal

namespace Agni::project::internal {

std::expected<std::map<std::string, CImport>, Error> CImports(
    const toml::node& node, const fs::path& root) {
  const auto* tables = node.as_table();
  if (!tables) {
    return PackageError(
        "PKG0001", "[c-import] must be a table of [c-import.<name>] tables");
  }
  if (tables->size() > kMaxCImports) {
    return PackageError("PKG0001", "[c-import] holds at most " +
                                       std::to_string(kMaxCImports) +
                                       " tables");
  }
  size_t total = 0;
  const auto text_of = [&](const toml::node& value, const std::string& where)
      -> std::expected<std::string, Error> {
    const auto* entry = value.as_string();
    if (!entry || entry->get().empty()) {
      return PackageError("PKG0001", where + " must be a non-empty string");
    }
    total += entry->get().size();
    if (total > kMaxCImportTotalBytes) {
      return PackageError("PKG0001", "[c-import] strings exceed " +
                                         std::to_string(kMaxCImportTotalBytes) +
                                         " bytes together");
    }
    return entry->get();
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
  std::map<std::string, CImport> result;
  std::set<std::string> modules;
  for (const auto& [key, value] : *tables) {
    const std::string name(key.str());
    if (!CImportIdentifier(name)) {
      return PackageError("PKG0001",
                          "[c-import.*] names are ASCII identifiers that are "
                          "not Agni reserved words or device names");
    }
    const std::string where = "[c-import." + name + "]";
    const auto* table = value.as_table();
    if (!table) {
      return PackageError("PKG0001", where + " must be a table");
    }
    CImport import;
    import.name = name;
    import.module = "c::" + name;
    bool has_header = false;
    for (const auto& [field, entry] : *table) {
      if (field.str() == "header") {
        auto text = text_of(entry, where + " header");
        if (!text) {
          return std::unexpected(text.error());
        }
        auto path = CImportPath(root, *text, where, false);
        if (!path) {
          return std::unexpected(path.error());
        }
        import.header = std::move(*path);
        has_header = true;
      } else if (field.str() == "include") {
        const auto list =
            list_of(entry, where + " include", kMaxCImportIncludes);
        if (!list) {
          return std::unexpected(list.error());
        }
        for (const auto& item : **list) {
          auto text = text_of(item, where + " include");
          if (!text) {
            return std::unexpected(text.error());
          }
          auto path = CImportRoot(root, *text, where, import.env_bases);
          if (!path) {
            return std::unexpected(path.error());
          }
          import.includes.push_back(std::move(*path));
        }
      } else if (field.str() == "system_include") {
        const auto list =
            list_of(entry, where + " system_include", kMaxCImportIncludes);
        if (!list) {
          return std::unexpected(list.error());
        }
        for (const auto& item : **list) {
          auto text = text_of(item, where + " system_include");
          if (!text) {
            return std::unexpected(text.error());
          }
          auto path = CImportRoot(root, *text, where, import.env_bases);
          if (!path) {
            return std::unexpected(path.error());
          }
          import.system_includes.push_back(std::move(*path));
        }
      } else if (field.str() == "clang_builtins") {
        const auto* flag = entry.as_boolean();
        if (!flag) {
          return PackageError("PKG0001",
                              where + " clang_builtins must be true or false");
        }
        import.clang_builtins = flag->get();
      } else if (field.str() == "define") {
        const auto list = list_of(entry, where + " define", kMaxCImportDefines);
        if (!list) {
          return std::unexpected(list.error());
        }
        for (const auto& item : **list) {
          const auto define = text_of(item, where + " define");
          if (!define) {
            return std::unexpected(define.error());
          }
          const auto equals = define->find('=');
          const auto printable =
              std::all_of(define->begin(), define->end(),
                          [](char c) { return c >= ' ' && c <= '~'; });
          const std::string_view macro =
              std::string_view(*define).substr(0, equals);
          if (define->size() > kMaxCImportDefineBytes || !printable ||
              macro.empty() || (macro[0] >= '0' && macro[0] <= '9') ||
              !std::all_of(macro.begin(), macro.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '_';
              })) {
            return PackageError(
                "PKG0001",
                where +
                    " define entries are NAME or NAME=VALUE: an "
                    "ASCII C identifier, printable ASCII, at most " +
                    std::to_string(kMaxCImportDefineBytes) + " bytes");
          }
          import.defines.push_back(*define);
        }
      } else if (field.str() == "module") {
        auto mod = text_of(entry, where + " module");
        if (!mod) {
          return std::unexpected(mod.error());
        }
        import.module = std::move(*mod);
        const auto segments = CImportSegments(import.module);
        if (segments.size() < 2 ||
            !std::all_of(segments.begin(), segments.end(), CImportIdentifier)) {
          return PackageError(
              "PKG0001",
              where +
                  " module must be at least two identifiers joined "
                  "by :: (like vk::raw)");
        }
        if (segments.front() == "std" || segments.front() == "crux" ||
            segments.front() == "agni") {
          return PackageError(
              "PKG0001",
              where + " module must not start with the reserved root " +
                  segments.front());
        }
      } else if (field.str() == "dylib_table") {
        // CI.3 (D-CI3-1): bind-c `--dylib-table` (it rejects Agni reserved
        // names).
        auto dylib = text_of(entry, where + " dylib_table");
        if (!dylib) {
          return std::unexpected(dylib.error());
        }
        import.dylib_table = std::move(*dylib);
        if (import.dylib_table.size() > 255 ||
            !CImportIdentifier(import.dylib_table)) {
          return PackageError("PKG0001",
                              where +
                                  " dylib_table must be an ASCII identifier of "
                                  "at most 255 bytes");
        }
      } else {
        return PackageError(
            "PKG0001", where +
                           " supports only the header, include, "
                           "system_include, clang_builtins, define, module and "
                           "dylib_table keys");
      }
    }
    if (!has_header) {
      return PackageError("PKG0001", where + " requires a header");
    }
    // Case-folded: `c::Demo` and `c::demo` would share one cache file on
    // Windows.
    if (!modules.insert(CImportFolded(import.module)).second) {
      return PackageError(
          "PKG0001", where +
                         " module is already used by another [c-import.*] "
                         "table (module paths compare ignoring ASCII case)");
    }
    result.emplace(name, std::move(import));
  }
  return result;
}

}  // namespace Agni::project::internal
