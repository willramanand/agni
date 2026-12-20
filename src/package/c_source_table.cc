#include "package/c_source_table.h"

#include "project.hpp"
#include "git_source.hpp"
#include "toml_include.hpp"
#include <algorithm>
#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include "package/c_import_table.h"
#include "package/diagnostic.h"
#include "target.hpp"
#include <filesystem>

namespace crux::project::internal {

std::map<std::string, CSource> CSourcesFromToml(const toml::node& node) {
    const auto* tables = node.as_table();
    if (!tables) {
        FailPackage("PKG0001", "[c-source] must be a table of [c-source.<name>] tables");
    }
    if (tables->size() > max_c_sources) {
        FailPackage("PKG0001", "[c-source] holds at most " + std::to_string(max_c_sources) + " tables");
    }
    size_t total = 0;
    const auto text_of = [&](const toml::node& value, const std::string& where) {
        const auto* entry = value.as_string();
        if (!entry || entry->get().empty()) {
            FailPackage("PKG0001", where + " must be a non-empty string");
        }
        const auto& s = entry->get();
        if (s.find('\0') != std::string::npos || s.find('\n') != std::string::npos ||
            s.find('\r') != std::string::npos) {
            FailPackage("PKG0001", where + " must not contain control characters");
        }
        total += s.size();
        if (total > max_c_source_total_bytes) {
            FailPackage("PKG0001", "[c-source] strings exceed " +
                                std::to_string(max_c_source_total_bytes) + " bytes together");
        }
        return s;
    };
    const auto rel_path = [&](const std::string& raw, const std::string& where) {
        if (raw.front() == '-') {
            FailPackage("PKG0001", where + " path must not start with '-'");
        }
        const fs::path p(raw);
        if (p.is_absolute() || p.has_root_name() || p.has_root_directory()) {
            FailPackage("PKG0001", where + " must be a relative path");
        }
        for (const auto& seg : p) {
            if (seg == "..") {
                FailPackage("PKG0001", where + " must not contain '..'");
            }
        }
        return p;
    };
    std::map<std::string, CSource> result;
    for (const auto& [key, value] : *tables) {
        const std::string name(key.str());
        if (name.size() > 64 || !CImportIdentifier(name)) {
            FailPackage("PKG0001", "[c-source.*] names must be ASCII identifiers (<= 64 bytes)");
        }
        const std::string where = "[c-source." + name + "]";
        const auto* table = value.as_table();
        if (!table) {
            FailPackage("PKG0001", where + " must be a table");
        }
        CSource cs;
        cs.name = name;
        for (const auto& [field, entry] : *table) {
            const auto k = field.str();
            if (k == "lang") {
                cs.lang = text_of(entry, where + " lang");
                if (cs.lang != "c" && cs.lang != "c++") {
                    FailPackage("PKG0001", where + " lang must be \"c\" or \"c++\"");
                }
            } else if (k == "std") {
                cs.std_ver = text_of(entry, where + " std");
            } else if (k == "git") {
                cs.git = text_of(entry, where + " git");
                if (!valid_git_url(cs.git)) {
                    FailPackage("PKG0001",
                         where + " git must be a valid https://, ssh://, or file:// URL");
                }
            } else if (k == "rev") {
                cs.rev = text_of(entry, where + " rev");
                if (!valid_git_rev(cs.rev)) {
                    FailPackage("PKG0001", where + " rev must be a full 40- or 64-digit commit hash");
                }
            } else if (k == "path") {
                cs.path = rel_path(text_of(entry, where + " path"), where + " path");
            } else if (k == "subdir") {
                cs.subdir = rel_path(text_of(entry, where + " subdir"), where + " subdir");
            } else if (k == "files") {
                const auto* list = entry.as_array();
                if (!list || list->size() > max_c_source_files) {
                    FailPackage("PKG0001", where + " files must be an array of at most " +
                                        std::to_string(max_c_source_files) + " paths");
                }
                for (const auto& item : *list) {
                    cs.files.push_back(rel_path(text_of(item, where + " files"), where + " files"));
                }
            } else if (k == "includes") {
                const auto* list = entry.as_array();
                if (!list || list->size() > max_c_source_includes) {
                    FailPackage("PKG0001", where + " includes holds at most " +
                                        std::to_string(max_c_source_includes) + " dirs");
                }
                for (const auto& item : *list) {
                    cs.includes.push_back(
                        rel_path(text_of(item, where + " includes"), where + " includes"));
                }
            } else if (k == "headers") {
                const auto* list = entry.as_array();
                if (!list || list->size() > max_c_source_includes) {
                    FailPackage("PKG0001", where + " headers holds at most " +
                                        std::to_string(max_c_source_includes) + " headers");
                }
                for (const auto& item : *list) {
                    cs.headers.push_back(
                        rel_path(text_of(item, where + " headers"), where + " headers"));
                }
            } else if (k == "defines") {
                const auto* defs = entry.as_table();
                if (!defs || defs->size() > max_c_source_defines) {
                    FailPackage("PKG0001", where + " defines must be a table of at most " +
                                        std::to_string(max_c_source_defines) + " entries");
                }
                for (const auto& [dk, dv] : *defs) {
                    if (!valid_c_symbol(dk.str())) {
                        FailPackage("PKG0001", where + " define key must be a valid C identifier");
                    }
                    const auto val = text_of(dv, where + " defines." + std::string(dk.str()));
                    const bool printable = std::all_of(val.begin(), val.end(),
                                                       [](char c) { return c >= ' ' && c <= '~'; });
                    if (val.size() > max_c_source_define_bytes || !printable) {
                        FailPackage("PKG0001", where + " define value must be printable ASCII (<= " +
                                            std::to_string(max_c_source_define_bytes) + " bytes)");
                    }
                    cs.defines.emplace(std::string(dk.str()), val);
                }
            } else if (k == "module") {
                cs.module = text_of(entry, where + " module");
                const auto segs = CImportSegments(cs.module);
                if (segs.empty() || !std::all_of(segs.begin(), segs.end(), CImportIdentifier) ||
                    segs.front() == "std" || segs.front() == "crux" || segs.front() == "agni") {
                    FailPackage("PKG0001", where + " module must be valid Agni identifier segments");
                }
            } else if (k == "license") {
                cs.license = text_of(entry, where + " license");
                if (cs.license.size() > 128) {
                    FailPackage("PKG0001", where + " license exceeds 128 bytes");
                }
            } else if (k == "notice") {
                cs.notice = rel_path(text_of(entry, where + " notice"), where + " notice");
            } else if (k == "links") {
                const auto* ltbl = entry.as_table();
                if (!ltbl) {
                    FailPackage("PKG0001",
                         where + " links must be a table by OS (windows/linux/macos/all)");
                }
                for (const auto& [os_key, os_val] : *ltbl) {
                    const auto os = os_key.str();
                    if (os != "windows" && os != "linux" && os != "macos" && os != "all") {
                        FailPackage("PKG0001",
                             where + " links keys may only be windows, linux, macos, all");
                    }
                    const auto* list = os_val.as_array();
                    if (!list || list->size() > max_link_libraries) {
                        FailPackage("PKG0001", where + " links." + std::string(os) +
                                            " must be an array of library names");
                    }
                    auto& libs = cs.links[std::string(os)];
                    for (const auto& lib_item : *list) {
                        const auto lib = text_of(lib_item, where + " links");
                        if (!valid_link_library(lib)) {
                            FailPackage("PKG0001", where + " link library name is invalid");
                        }
                        libs.push_back(lib);
                    }
                }
            } else if (k == "feature") {
                cs.feature = text_of(entry, where + " feature");
                if (!crux::valid_build_name(cs.feature)) {
                    FailPackage("PKG0001", where + " feature must be a valid feature identifier");
                }
            } else if (k == "symbol_prefix") {
                cs.symbol_prefix = text_of(entry, where + " symbol_prefix");
                if (cs.symbol_prefix.size() > 64 || !valid_c_symbol(cs.symbol_prefix)) {
                    FailPackage("PKG0001", where + " symbol_prefix must be a valid C identifier (<= 64)");
                }
            } else {
                FailPackage("PKG0001",
                     where + " supports only typed fields (raw compiler flags and unknown key '" +
                         ShownKey(k) + "' are forbidden)");
            }
        }
        if (cs.git.empty() != cs.rev.empty()) {
            FailPackage("PKG0001", where + " git and rev must be specified together");
        }
        if (!cs.git.empty() && !cs.path.empty()) {
            FailPackage("PKG0001", where + " cannot specify both git and path");
        }
        if (cs.git.empty() && !cs.subdir.empty()) {
            FailPackage("PKG0001", where + " subdir is only valid with git");
        }
        if (cs.files.empty()) {
            FailPackage("PKG0001", where + " requires at least one entry in files");
        }
        if (!cs.std_ver.empty()) {
            if (cs.lang == "c" && cs.std_ver != "c99" && cs.std_ver != "c11" &&
                cs.std_ver != "c17" && cs.std_ver != "c23") {
                FailPackage("PKG0001", where + " std for C must be one of c99, c11, c17, c23");
            }
            if (cs.lang == "c++" && cs.std_ver != "c++17" && cs.std_ver != "c++20") {
                FailPackage("PKG0001", where + " std for C++ must be one of c++17, c++20");
            }
        }
        if (!cs.module.empty() && cs.headers.empty()) {
            FailPackage("PKG0001", where + " module requires at least one header in headers");
        }
        result.emplace(name, std::move(cs));
    }
    return result;
}


} // namespace crux::project::internal
