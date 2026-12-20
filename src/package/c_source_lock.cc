#include "project.hpp"
#include "git_source.hpp"
#include "support/tool_name.h"
#include "toml_include.hpp"
#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>
#include "package/c_import_table.h"
#include "package/diagnostic.h"
#include "package/document.h"
#include "package/lock_format.h"
#include "package/workspace.h"
#include <filesystem>

namespace crux::project {

std::vector<CSourceLock> read_c_source_lock(const fs::path& root) {
    const auto lock = lock_path(internal::FindLockScope(root).root);
    std::vector<CSourceLock> rows;
    if (!fs::is_regular_file(lock)) {
        return rows;
    }
    const auto data = internal::ReadDocument(lock);
    const auto* node = data.get("c_source");
    if (!node) {
        return rows;
    }
    const auto* list = node->as_array();
    if (!list || list->size() > max_c_source_lock_entries) {
        internal::FailPackage("PKG0007", "lockfile c_source must be a bounded array of tables");
    }
    for (size_t i = 0; i < list->size(); ++i) {
        const auto* row = list->get(i)->as_table();
        if (!row) {
            internal::FailPackage("PKG0007", "lockfile c_source entry must be a table");
        }
        const auto str_field = [&](const char* k, bool required_nonempty) -> std::string {
            const auto* v = row->get(k);
            if (!v) {
                if (required_nonempty) {
                    internal::FailPackage("PKG0007", "lockfile c_source missing required field");
                }
                return {};
            }
            const auto* s = v->as_string();
            if (!s || s->get().size() > 2048 || (required_nonempty && s->get().empty())) {
                internal::FailPackage("PKG0007", "lockfile c_source field must be a bounded string");
            }
            return s->get();
        };
        CSourceLock entry;
        entry.name = str_field("name", true);
        entry.source = str_field("source", true);
        entry.git = str_field("git", false);
        entry.rev = str_field("rev", false);
        entry.checksum = str_field("checksum", false);
        entry.license = str_field("license", false);
        entry.notice = str_field("notice", false);
        if (!internal::CImportIdentifier(entry.name) || (entry.source != "git" && entry.source != "path")) {
            internal::FailPackage("PKG0007", "lockfile c_source entry has invalid name or source");
        }
        if (entry.source == "git" && (!internal::LowerHex64(entry.checksum) || !valid_git_url(entry.git) ||
                                      !valid_git_rev(entry.rev))) {
            internal::FailPackage("PKG0007", "lockfile c_source git entry has invalid checksum, url, or rev");
        }
        rows.push_back(std::move(entry));
    }
    return rows;
}


void record_c_source_lock(const fs::path& root, const std::vector<CSourceLock>& current,
                          bool locked) {
    const auto lock = lock_path(internal::FindLockScope(root).root);
    if (!fs::is_regular_file(lock)) {
        if (locked && !current.empty()) {
            internal::FailPackage("PKG0007", "missing " + lock.filename().string() + "; run " +
                                std::string(tool_name) + " fetch before using --locked");
        }
        return;
    }
    const auto old = read_c_source_lock(root);
    if (locked) {
        for (const auto& row : current) {
            const auto found = std::find_if(
                old.begin(), old.end(), [&](const CSourceLock& o) { return o.name == row.name; });
            if (found == old.end() || found->source != row.source || found->git != row.git ||
                found->rev != row.rev || found->checksum != row.checksum) {
                internal::FailPackage("PKG0007", "[c-source." + row.name + "] drifted from " +
                                    lock.filename().string() + "; run without --locked to update");
            }
        }
        return;
    }
    auto data = internal::ReadDocument(lock);
    data.erase("c_source");
    if (!current.empty()) {
        toml::array list;
        for (const auto& row : current) {
            toml::table t{{"name", row.name}, {"source", row.source}};
            if (!row.git.empty()) {
                t.insert("git", row.git);
                t.insert("rev", row.rev);
                t.insert("checksum", row.checksum);
            }
            if (!row.license.empty()) {
                t.insert("license", row.license);
            }
            if (!row.notice.empty()) {
                t.insert("notice", row.notice);
            }
            list.push_back(std::move(t));
        }
        data.insert("c_source", std::move(list));
    }
    internal::WriteMetadata(lock, internal::FormatDocument(data));
}


} // namespace crux::project
