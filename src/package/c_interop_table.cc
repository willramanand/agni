#include "package/c_interop_table.h"

#include "project.hpp"
#include "toml_include.hpp"
#include <algorithm>
#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include "package/c_import_table.h"
#include "package/diagnostic.h"
#include "target.hpp"
#include <filesystem>

namespace crux::project::internal {

CInteropSpec CInteropFromToml(const toml::node& node, bool is_root) {
    const auto* root_table = node.as_table();
    if (!root_table) {
        FailPackage("PKG0001", "[c-interop] must be a table");
    }
    size_t total_bytes = 0;
    const auto text_of = [&](const toml::node& value, const std::string& where) {
        const auto* entry = value.as_string();
        if (!entry || entry->get().empty()) {
            FailPackage("PKG0001", where + " must be a non-empty string");
        }
        const auto& s = entry->get();
        if (!std::all_of(s.begin(), s.end(),
                         [](unsigned char c) { return c >= 0x20 && c < 0x7f; })) {
            FailPackage("PKG0001", where + " must contain printable ASCII only");
        }
        total_bytes += s.size();
        if (total_bytes > max_c_import_total_bytes) {
            FailPackage("PKG0001", "[c-interop] strings exceed " +
                                std::to_string(max_c_import_total_bytes) + " bytes together");
        }
        return s;
    };
    const auto list_of = [&](const toml::node& value, const std::string& where, size_t limit) {
        const auto* list = value.as_array();
        if (!list) {
            FailPackage("PKG0001", where + " must be an array of strings");
        }
        if (list->size() > limit) {
            FailPackage("PKG0001", where + " holds at most " + std::to_string(limit) + " entries");
        }
        return list;
    };
    const auto check_interop_path = [&](const std::string& raw, const std::string& where) {
        if (raw.size() > 4096) {
            FailPackage("PKG0001", where + " path exceeds 4096 bytes");
        }
        if (raw.starts_with("${")) {
            if (!is_root) {
                FailPackage("PKG0001", where + ": ${ENV} path roots are restricted to the root package");
            }
            const size_t close = raw.find('}');
            if (close == std::string::npos || close == 2) {
                FailPackage("PKG0001", where + ": malformed ${ENV} path syntax");
            }
            const std::string_view env_name = std::string_view(raw).substr(2, close - 2);
            if (!valid_c_symbol(env_name)) {
                FailPackage("PKG0001", where + ": invalid environment variable name in ${ENV}");
            }
            const std::string_view rest = std::string_view(raw).substr(close + 1);
            if (!rest.empty()) {
                if (rest.front() != '/') {
                    FailPackage("PKG0001", where + ": ${ENV} sub-path must use '/' separator");
                }
                const std::string_view sub = rest.substr(1);
                if (sub.find('\\') != std::string_view::npos ||
                    sub.find(':') != std::string_view::npos) {
                    FailPackage("PKG0001", where + ": ${ENV} sub-path contains invalid characters");
                }
                const fs::path rel{std::string(sub)};
                for (const auto& seg : rel) {
                    if (seg == "..") {
                        FailPackage("PKG0001", where + ": ${ENV} sub-path cannot contain '..'");
                    }
                }
            }
            return;
        }
        if (raw.find("${") != std::string::npos) {
            FailPackage("PKG0001", where + ": ${ENV} interpolation is only valid at path start");
        }
        if (raw.front() == '/' || raw.front() == '\\' || raw.front() == '-' ||
            raw.find('\\') != std::string::npos || raw.find(':') != std::string::npos) {
            FailPackage("PKG0001", where + " must be a package-relative path");
        }
        for (const auto& seg : fs::path(raw)) {
            if (seg == "..") {
                FailPackage("PKG0001", where + " path cannot contain '..'");
            }
        }
    };
    const auto check_header_spec = [&](const std::string& raw, const std::string& where) {
        if (raw.size() > 512) {
            FailPackage("PKG0001", where + " header specifier exceeds 512 bytes");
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
            FailPackage("PKG0001", where + " invalid header specifier");
        }
        for (const auto& seg : fs::path(std::string(inner))) {
            if (seg == "." || seg == "..") {
                FailPackage("PKG0001", where + " header specifier cannot contain '.' or '..'");
            }
        }
    };
    const auto stem_alias = [&](const std::string& raw, const std::string& where) {
        std::string_view inner = raw;
        if (inner.size() >= 2 && inner.front() == '<' && inner.back() == '>') {
            inner = inner.substr(1, inner.size() - 2);
        }
        const std::string stem = fs::path(std::string(inner)).stem().string();
        std::string alias;
        alias.reserve(stem.size());
        for (char c : stem) {
            const bool alnum =
                (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
            alias.push_back((alnum || c == '_') ? c : '_');
        }
        if (!CImportIdentifier(alias)) {
            FailPackage("PKG0001", where + " derived header alias '" + ShownKey(alias) +
                                "' is not a valid Agni identifier");
        }
        return alias;
    };
    const auto canonical_target_key = [&](std::string_view raw, const std::string& where) {
        if (const auto* t = find_target(raw)) {
            return std::string(t->name);
        }
        for (const auto& desc : target_descriptions()) {
            if (desc.llvm_triple == raw) {
                return std::string(desc.name);
            }
        }
        FailPackage("PKG0001", where + " unknown target '" + ShownKey(raw) + "'");
    };
    const auto parse_config_fields = [&](const toml::table& tbl, const std::string& where,
                                         bool allow_subtables, CInteropConfig& out,
                                         CInteropSpec* spec_root,
                                         std::map<std::string, CInteropConfig>* sub_targets) {
        for (const auto& [field, value] : tbl) {
            const auto k = field.str();
            if (k == "include_dirs" || k == "include") {
                const auto* list =
                    list_of(value, where + " " + std::string(k), max_c_import_includes);
                for (const auto& item : *list) {
                    const auto s = text_of(item, where + " " + std::string(k));
                    check_interop_path(s, where + " " + std::string(k));
                    out.include_dirs.push_back(s);
                }
            } else if (k == "system_includes" || k == "system_include") {
                const auto* list =
                    list_of(value, where + " " + std::string(k), max_c_import_includes);
                for (const auto& item : *list) {
                    const auto s = text_of(item, where + " " + std::string(k));
                    check_interop_path(s, where + " " + std::string(k));
                    out.system_includes.push_back(s);
                }
            } else if (k == "defines" || k == "define") {
                const auto* list =
                    list_of(value, where + " " + std::string(k), max_c_import_defines);
                for (const auto& item : *list) {
                    const auto def = text_of(item, where + " " + std::string(k));
                    const auto eq = def.find('=');
                    if (def.size() > max_c_import_define_bytes ||
                        !valid_c_symbol(std::string_view(def).substr(0, eq))) {
                        FailPackage("PKG0001", where + " defines must be NAME or NAME=VALUE with valid "
                                                "C identifier");
                    }
                    out.defines.push_back(def);
                }
            } else if (k == "libs") {
                const auto* list = list_of(value, where + " libs", max_link_libraries);
                for (const auto& item : *list) {
                    const auto lib = text_of(item, where + " libs");
                    if (!valid_link_library(lib) || lib.find("..") != std::string::npos) {
                        FailPackage("PKG0001", where + " libs must be bare library names");
                    }
                    out.libs.push_back(lib);
                }
            } else if (k == "library_dirs" || k == "library-dirs") {
                const auto* list = list_of(value, where + " " + std::string(k), max_library_dirs);
                for (const auto& item : *list) {
                    const auto s = text_of(item, where + " " + std::string(k));
                    check_interop_path(s, where + " " + std::string(k));
                    out.library_dirs.push_back(s);
                }
            } else if (k == "pkg_config" || k == "pkg-config") {
                if (!is_root) {
                    FailPackage("PKG0001", where + ": pkg_config is restricted to the root package");
                }
                const auto* list = list_of(value, where + " " + std::string(k), 64);
                for (const auto& item : *list) {
                    const auto pkg = text_of(item, where + " " + std::string(k));
                    if (pkg.size() > 256 || pkg.front() == '-') {
                        FailPackage("PKG0001", where + " pkg_config entry cannot start with '-'");
                    }
                    out.pkg_config.push_back(pkg);
                }
            } else if (k == "overlay") {
                const auto ov = text_of(value, where + " overlay");
                check_interop_path(ov, where + " overlay");
                out.overlay = ov;
            } else if (k == "clang_builtins" || k == "clang-builtins") {
                const auto* flag = value.as_boolean();
                if (!flag) {
                    FailPackage("PKG0001", where + " clang_builtins must be true or false");
                }
                out.clang_builtins = flag->get();
            } else if (k == "strip_prefix" || k == "strip-prefix") {
                const auto prefix = text_of(value, where + " strip_prefix");
                if (prefix.size() > 255 || !valid_c_symbol(prefix)) {
                    FailPackage("PKG0001", where + " strip_prefix must be an ASCII C identifier");
                }
                out.strip_prefix = prefix;
            } else if (k == "dylib_table" || k == "dylib-table") {
                const auto dylib = text_of(value, where + " dylib_table");
                if (dylib.size() > 255 || !CImportIdentifier(dylib)) {
                    FailPackage("PKG0001", where + " dylib_table must be an ASCII identifier");
                }
                out.dylib_table = dylib;
            } else if (k == "headers") {
                if (const auto* arr = value.as_array()) {
                    if (arr->size() > max_c_imports) {
                        FailPackage("PKG0001", where + " headers holds at most " +
                                            std::to_string(max_c_imports) + " entries");
                    }
                    for (const auto& item : *arr) {
                        const auto h = text_of(item, where + " headers");
                        check_header_spec(h, where + " headers");
                        const auto alias = stem_alias(h, where + " headers");
                        if (!out.headers.emplace(alias, h).second) {
                            std::string msg = where;
                            msg += " headers derives duplicate alias '";
                            msg += alias;
                            msg += '\'';
                            FailPackage("PKG0001", msg);
                        }
                    }
                } else if (const auto* htbl = value.as_table()) {
                    if (htbl->size() > max_c_imports) {
                        FailPackage("PKG0001", where + " headers holds at most " +
                                            std::to_string(max_c_imports) + " entries");
                    }
                    for (const auto& [hk, hv] : *htbl) {
                        const std::string alias(hk.str());
                        if (!CImportIdentifier(alias)) {
                            FailPackage("PKG0001", where + " headers alias must be an Agni identifier");
                        }
                        std::string field_where = where;
                        field_where += " headers.";
                        field_where += alias;
                        const auto h = text_of(hv, field_where);
                        check_header_spec(h, field_where);
                        out.headers.emplace(alias, h);
                    }
                } else {
                    FailPackage("PKG0001", where + " headers must be an array or table");
                }
            } else if (!allow_subtables && k == "header") {
                const auto h = text_of(value, where + " header");
                check_header_spec(h, where + " header");
                out.header = h;
            } else if (!allow_subtables && k == "module") {
                const auto mod = text_of(value, where + " module");
                const auto segs = CImportSegments(mod);
                if (segs.size() < 2 ||
                    !std::all_of(segs.begin(), segs.end(), CImportIdentifier)) {
                    FailPackage("PKG0001", where + " module must be identifiers joined by ::");
                }
                if (segs.front() == "std" || segs.front() == "crux" || segs.front() == "agni") {
                    FailPackage("PKG0001", where + " module must not use reserved root");
                }
                out.module = mod;
            } else if (k == "target" && (spec_root || sub_targets)) {
                const auto* ttbl = value.as_table();
                if (!ttbl) {
                    FailPackage("PKG0001", where + ".target must be a table of target tables");
                }
                (void)ttbl; // handled in target pass below
            } else if (allow_subtables && value.is_table()) {
                // handled as named sub-table below
            } else {
                FailPackage("PKG0001", where + " unsupported key: " + ShownKey(k));
            }
        }
    };
    const auto parse_target_map = [&](const toml::table& parent, const std::string& parent_where,
                                      std::map<std::string, CInteropConfig>& dest) {
        if (!parent.contains("target")) {
            return;
        }
        const auto* ttbl = parent["target"].as_table();
        for (const auto& [tk, tv] : *ttbl) {
            const std::string tkey = canonical_target_key(tk.str(), parent_where + ".target");
            const auto* child = tv.as_table();
            std::string target_where = parent_where;
            target_where += ".target.";
            target_where += tkey;
            if (!child) {
                FailPackage("PKG0001", target_where + " must be a table");
            }
            CInteropConfig cfg;
            parse_config_fields(*child, target_where, false, cfg, nullptr, nullptr);
            dest.emplace(tkey, std::move(cfg));
        }
    };

    CInteropSpec spec;
    spec.present = true;
    parse_config_fields(*root_table, "[c-interop]", true, spec.base, &spec, nullptr);
    parse_target_map(*root_table, "[c-interop]", spec.targets);
    for (const auto& [k, v] : *root_table) {
        if (!v.is_table() || k.str() == "target" || k.str() == "headers") {
            continue;
        }
        const std::string name(k.str());
        if (!CImportIdentifier(name)) {
            FailPackage("PKG0001", "[c-interop." + ShownKey(name) + "] must be an ASCII identifier");
        }
        if (spec.named.size() >= max_c_imports) {
            FailPackage("PKG0001",
                 "[c-interop] holds at most " + std::to_string(max_c_imports) + " sub-tables");
        }
        const std::string sub_where = "[c-interop." + name + "]";
        CInteropConfig sub_cfg;
        std::map<std::string, CInteropConfig> sub_tmap;
        parse_config_fields(*v.as_table(), sub_where, false, sub_cfg, nullptr, &sub_tmap);
        parse_target_map(*v.as_table(), sub_where, sub_tmap);
        spec.named.emplace(name, std::move(sub_cfg));
        if (!sub_tmap.empty()) {
            spec.named_targets.emplace(name, std::move(sub_tmap));
        }
    }
    return spec;
}


} // namespace crux::project::internal
