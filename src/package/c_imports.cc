#include "project.hpp"
#include "support/tool_name.h"
#include "toml_include.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <tuple>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "package/c_import_table.h"
#include "package/diagnostic.h"
#include "package/document.h"
#include "package/lock_format.h"
#include "package/workspace.h"
#include <filesystem>
#include <system_error>

namespace crux::project {

fs::path c_import_output(const fs::path& root, const CImport& import) {
    auto path = root / std::string(".agni") / "c-import";
    const auto segments = internal::CImportSegments(import.module);
    for (const auto& segment : segments) {
        path /= segment;
    }
    if (segments.size() == 1) {
        path /= "lib";
    }
    path += ".agni";
    return path;
}


std::string c_import_module_declaration(const CImport& import) {
    const auto pos = import.module.find("::");
    return pos == std::string::npos ? import.module : import.module.substr(pos + 2);
}


fs::path c_import_vendored(const fs::path& root, const CImport& import) {
    auto path = root / "vendor" / "c-import";
    for (const auto& segment : internal::CImportSegments(import.module)) {
        path /= segment;
    }
    path += ".agni";
    return path;
}


bool c_import_is_vendored(const fs::path& root, const CImport& import) {
    std::error_code error;
    return fs::is_directory(root / "vendor" / "c-import" / internal::CImportSegments(import.module).front(),
                            error);
}


} // namespace crux::project

namespace crux::project::internal {
namespace {

constexpr std::string_view kCImportLockKey = "c_import";


// D791 trust boundary: agni.lock is checked in and may be hand edited or hostile.
std::vector<CImportLock> CImportRows(const toml::table& data) {
    std::vector<CImportLock> rows;
    const auto* node = data.get(kCImportLockKey);
    if (!node) {
        return rows;
    }
    const auto* list = node->as_array();
    if (!list) {
        FailPackage("PKG0007", "lockfile c_import must be an array of tables");
    }
    if (list->size() > max_c_import_lock_entries) {
        FailPackage("PKG0007", "lockfile holds at most " + std::to_string(max_c_import_lock_entries) +
                            " c_import rows");
    }
    std::set<std::pair<std::string, std::string>> seen;
    for (size_t i = 0; i < list->size(); ++i) {
        const auto bad = [&](const char* what) {
            std::string message = "lockfile c_import row ";
            message += std::to_string(i + 1);
            message += ": ";
            message += what;
            FailPackage("PKG0007", message);
        };
        const auto* row = list->get(i)->as_table();
        if (!row || row->size() != 5) {
            bad("must be a table of name, target, generator, headers and output");
        }
        CImportLock entry;
        const auto text = [&](const char* key) {
            const auto* value = row->get(key);
            const auto* string = value ? value->as_string() : nullptr;
            if (!string) {
                bad("name, target, headers and output must be strings");
            }
            return string->get();
        };
        entry.name = text("name");
        entry.target = text("target");
        entry.headers = text("headers");
        entry.output = text("output");
        const auto* generator = row->get("generator");
        if (!generator || !generator->as_integer() || generator->as_integer()->get() < 1 ||
            generator->as_integer()->get() > (int64_t{1} << 31)) {
            bad("generator must be a positive integer");
        }
        entry.generator = generator->as_integer()->get();
        if (!CImportIdentifier(entry.name)) {
            bad("name must be a c-import table name");
        }
        if (entry.target.empty() || entry.target.size() > max_c_import_target_bytes ||
            !std::all_of(entry.target.begin(), entry.target.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
            })) {
            bad("target must be a target name");
        }
        if (!LowerHex64(entry.headers) || !LowerHex64(entry.output)) {
            bad("headers and output must be 64 lower-case hex digits");
        }
        if (!seen.emplace(entry.name, entry.target).second) {
            bad("repeats a name and target");
        }
        rows.push_back(std::move(entry));
    }
    return rows;
}


} // namespace
} // namespace crux::project::internal

namespace crux::project {

std::vector<CImportLock> read_c_import_lock(const fs::path& root) {
    const auto lock = lock_path(internal::FindLockScope(root).root); // D-B20: the workspace lock
    if (!fs::is_regular_file(lock)) {
        return {};
    }
    return internal::CImportRows(internal::ReadDocument(lock));
}


void record_c_import_lock(const fs::path& root, const Package& package, const std::string& target,
                          const std::vector<CImportLock>& current, bool locked,
                          const std::set<std::string>& extra_known_names) {
    const auto lock = lock_path(internal::FindLockScope(root).root); // D-B20: the workspace lock
    if (!fs::is_regular_file(lock)) {
        if (locked) {
            internal::FailPackage("PKG0007", "missing " + lock.filename().string() + "; run " +
                                std::string(tool_name) + " fetch before using --locked");
        }
        return; // resolve writes the lock first; nothing to record into
    }
    auto data = internal::ReadDocument(lock);
    const auto old = internal::CImportRows(data);
    if (locked) {
        for (const auto& row : current) {
            const auto found = std::find_if(old.begin(), old.end(), [&](const CImportLock& o) {
                return o.name == row.name && o.target == row.target;
            });
            std::string message = "[c-import.";
            message += row.name;
            if (found == old.end()) {
                message += "] has no " + lock.filename().string() + " row for target ";
                message += target;
            } else if (!row.stale.empty() && !row.vendored) {
                // CI.1: a cache table whose `[c-import]` config changed since the last build
                // (`check --locked` reads the cached output and never runs bind-c).
                message += "] drifted from " + lock.filename().string() + " (" + row.stale +
                           "): its [c-import] options changed since the last build; run " +
                           std::string(tool_name) + " build";
                internal::FailPackage("PKG0007", message);
            } else if (!row.stale.empty()) {
                // CI.1: the vendored output was bound from other header bytes or other
                // options; only re-vendoring makes the output, its manifest and the lock agree.
                message += "] drifted from " + lock.filename().string() + " (" + row.stale +
                           (row.stale == "options"
                                ? "): its [c-import] options changed since it was vendored"
                                : "): a header changed since it was vendored") +
                           "; run " + std::string(tool_name) + " bind-c --vendor";
                internal::FailPackage("PKG0007", message);
            } else if (found->generator != row.generator || found->headers != row.headers ||
                       found->output != row.output) {
                message += "] drifted from " + lock.filename().string() + " (";
                message += found->generator != row.generator ? "generator"
                           : found->headers != row.headers   ? "headers"
                                                             : "output";
                message += ')';
            } else {
                continue;
            }
            message +=
                "; run " + std::string(tool_name) + " build without --locked to update the lock";
            internal::FailPackage("PKG0007", message);
        }
        return;
    }
    std::vector<CImportLock> rows;
    for (const auto& row : old) {
        if (row.target != target &&
            (package.c_imports.contains(row.name) || extra_known_names.contains(row.name))) {
            rows.push_back(row);
        }
    }
    rows.insert(rows.end(), current.begin(), current.end());
    std::sort(rows.begin(), rows.end(), [](const CImportLock& a, const CImportLock& b) {
        return std::tie(a.name, a.target) < std::tie(b.name, b.target);
    });
    data.erase(internal::kCImportLockKey);
    if (!rows.empty()) {
        toml::array list;
        for (const auto& row : rows) {
            list.push_back(toml::table{{"name", row.name},
                                       {"target", row.target},
                                       {"generator", row.generator},
                                       {"headers", row.headers},
                                       {"output", row.output}});
        }
        data.insert(internal::kCImportLockKey, std::move(list));
    }
    internal::WriteMetadata(lock, internal::FormatDocument(data));
}


void attach_c_imports(Graph& graph, const std::vector<CImport>& extra,
                      const std::map<std::string, std::vector<CImport>>& per_pkg_extra) {
    auto& entry = graph.packages.at(graph.entry);
    const auto attach_for_pkg = [&](Package& owner, const std::vector<const CImport*>& list,
                                    const fs::path& dep_subdir) {
        for (const auto* import_ptr : list) {
            const auto& import = *import_ptr;
            const auto& name = import.name;
            const auto segments = internal::CImportSegments(import.module);
            const auto& alias = segments.front();
            const std::string pkg_prefix =
                dep_subdir.empty() ? std::string("c_import_")
                                   : ("c_import_" + dep_subdir.filename().string() + "_");
            const auto id = pkg_prefix + alias;
            if (const auto found = owner.dependencies.find(alias);
                found != owner.dependencies.end() && found->second != id) {
                std::string message = "[c-import.";
                message += name;
                message += "] module root '";
                message += alias;
                message += "' is also the alias of [dependencies] ";
                message += alias;
                internal::FailPackage("PKG0001", message);
            }
            const bool vendored = dep_subdir.empty() && c_import_is_vendored(owner.root, import);
            fs::path output;
            if (!dep_subdir.empty()) {
                output = entry.root / std::string(".agni") / "c-import" / dep_subdir;
                for (const auto& seg : segments) {
                    output /= seg;
                }
                if (segments.size() == 1) {
                    output /= "lib";
                }
                output += ".agni";
            } else {
                output = vendored ? c_import_vendored(owner.root, import)
                                  : c_import_output(owner.root, import);
            }
            std::error_code error;
            if (!fs::is_regular_file(output, error)) {
                internal::FailPackage("PKG0002", "[c-import." + name +
                                    (vendored ? "] is not vendored; run " + std::string(tool_name) +
                                                    " bind-c --vendor"
                                              : "] is not generated yet; run " +
                                                    std::string(tool_name) + " build"));
            }
            if (!graph.packages.contains(id)) {
                Package synthetic;
                synthetic.id = id;
                synthetic.name = alias;
                synthetic.version = "0.0.0";
                const auto state_dir = std::string(".agni");
                fs::path mod_root =
                    dep_subdir.empty()
                        ? (owner.root / (vendored ? std::string("vendor") : state_dir) /
                           "c-import" / alias)
                        : (entry.root / state_dir / "c-import" / dep_subdir / alias);
                synthetic.root = fs::canonical(mod_root);
                synthetic.logical_root = synthetic.root;
                synthetic.source_root = synthetic.root;
                if (segments.size() == 1) {
                    synthetic.entry = fs::canonical(output);
                }
                graph.packages.emplace(id, std::move(synthetic));
            } else if (segments.size() == 1) {
                graph.packages.at(id).entry = fs::canonical(output);
            }
            owner.dependencies.emplace(alias, id);
        }
    };
    std::vector<const CImport*> entry_all;
    for (const auto& [unused_name, import] : entry.c_imports) {
        (void)unused_name;
        entry_all.push_back(&import);
    }
    for (const auto& import : extra) {
        entry_all.push_back(&import);
    }
    attach_for_pkg(entry, entry_all, {});
    for (const auto& [pkg_id, dep_imports] : per_pkg_extra) {
        if (pkg_id == graph.entry || dep_imports.empty() || !graph.packages.contains(pkg_id)) {
            continue;
        }
        std::vector<const CImport*> ptrs;
        ptrs.reserve(dep_imports.size());
        for (const auto& item : dep_imports) {
            ptrs.push_back(&item);
        }
        std::string safe_id;
        safe_id.reserve(pkg_id.size());
        for (char c : pkg_id) {
            safe_id.push_back(((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                               (c >= '0' && c <= '9') || c == '_' || c == '-')
                                  ? c
                                  : '_');
        }
        attach_for_pkg(graph.packages.at(pkg_id), ptrs, fs::path("deps") / safe_id);
    }
}


} // namespace crux::project
