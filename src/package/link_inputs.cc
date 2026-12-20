#include "project.hpp"
#include "platform/files.h"
#include "support/tool_name.h"
#include "cache/stat_index.h"
#include "hash.hpp"
#include "toml_include.hpp"
#include <algorithm>
#include <cstddef>
#include <tuple>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "package/coff_runtime.h"
#include "package/diagnostic.h"
#include "package/document.h"
#include "package/lock_format.h"
#include "package/lock_writer.h"
#include "package/workspace.h"
#include "target.hpp"
#include <exception>
#include <filesystem>
#include <system_error>

namespace crux::project::internal {
namespace {

// CI.2: `path` lies at or below `root` component-wise (both canonical: same spelling, links,
// junctions and 8.3 short names already resolved by the OS final-path query).
bool InsideRoot(const fs::path& root, const fs::path& path) {
    auto at = path.begin();
    for (const auto& part : root) {
        if (at == path.end() || *at++ != part) {
            return false;
        }
    }
    return true;
}


// CI.2 review (no-op cost): the dynamic-CRT scan result per library digest, so an unchanged
// library (digest from the stat index) is never re-read. Lines `<64 hex> <0|1>`, newest first,
// at most 256. Advisory only (it picks a warning, never a link input or a lock row): a damaged
// or unreadable file is ignored, a failed write is not an error.
constexpr size_t kMaxLinkCrtEntries = 256;


constexpr std::string_view kLinkCrtHeader = "crux-link-crt-2\n";


std::vector<std::pair<std::string, bool>> ReadLinkCrt(const fs::path& file) {
    std::vector<std::pair<std::string, bool>> rows;
    const auto read = ReadBounded(file, kLinkCrtHeader.size() + kMaxLinkCrtEntries * 67);
    if (read.status != BoundedRead::kOk || !read.text.starts_with(kLinkCrtHeader)) {
        return rows;
    }
    std::string_view rest = std::string_view(read.text).substr(kLinkCrtHeader.size());
    while (!rest.empty() && rows.size() < kMaxLinkCrtEntries) {
        if (rest.size() < 67 || rest[64] != ' ' || (rest[65] != '0' && rest[65] != '1') ||
            rest[66] != '\n' || !LowerHex64(rest.substr(0, 64))) {
            return {};
        }
        rows.emplace_back(std::string(rest.substr(0, 64)), rest[65] == '1');
        rest.remove_prefix(67);
    }
    return rows;
}


void WriteLinkCrt(const fs::path& file, const std::vector<std::pair<std::string, bool>>& rows) {
    std::string text(kLinkCrtHeader);
    for (size_t i = 0; i < rows.size() && i < kMaxLinkCrtEntries; ++i) {
        text += rows[i].first + (rows[i].second ? " 1\n" : " 0\n");
    }
    try {
        ReplaceFileContents(file, text);
    } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): advisory cache
    }
}


constexpr std::string_view kLinkLibraryLockKey = "link_library";


// D-CI2-7: one row per (target, owning package, name).
struct LinkLibraryLock {
    std::string target, package, name, digest;
};


// Untrusted lock rows: bounded count, exactly four keys, validated spellings, `package` one of
// the lock's own package ids; PKG0007 names the row index, never its bytes.
std::vector<LinkLibraryLock> LinkLibraryRows(const toml::table& data) {
    std::vector<LinkLibraryLock> rows;
    const auto* node = data.get(kLinkLibraryLockKey);
    if (!node) {
        return rows;
    }
    const auto* list = node->as_array();
    if (!list || list->size() > max_link_library_lock_entries) {
        FailPackage("PKG0007", "lockfile link_library must be an array of at most " +
                            std::to_string(max_link_library_lock_entries) + " tables");
    }
    const auto packages = LockPackageIds(data);
    std::set<std::tuple<std::string, std::string, std::string>> seen;
    for (size_t i = 0; i < list->size(); ++i) {
        const auto bad = [&](const char* what) {
            FailPackage("PKG0007", "lockfile link_library row " + std::to_string(i + 1) + ": " + what);
        };
        const auto* row = list->get(i)->as_table();
        if (!row || row->size() != 4) {
            bad("must be a table of target, package, name and digest");
        }
        const auto text = [&](const char* key) {
            const auto* value = row->get(key);
            const auto* string = value ? value->as_string() : nullptr;
            if (!string) {
                bad("target, package, name and digest must be strings");
            }
            return string->get();
        };
        LinkLibraryLock entry{text("target"), text("package"), text("name"), text("digest")};
        if (!find_target(entry.target)) {
            bad("target must be a known target name");
        }
        // Package ids are `p_` + hex (lock_fingerprint); the bound comes before the lookup.
        if (entry.package.size() > 64 || !packages.contains(entry.package)) {
            bad("package must be the id of a package in the lock");
        }
        if (!valid_link_library(entry.name)) {
            bad("name must be a bare library name");
        }
        if (!LowerHex64(entry.digest)) {
            bad("digest must be 64 lower-case hex digits");
        }
        if (!seen.emplace(entry.target, entry.package, entry.name).second) {
            bad("repeats a target, package and name");
        }
        rows.push_back(std::move(entry));
    }
    return rows;
}


} // namespace
} // namespace crux::project::internal

namespace crux::project {

LinkInputs resolve_link_inputs(const Graph& graph, const TargetDescription& target,
                               const fs::path& cache_root) {
    LinkInputs out;
    const bool windows = std::string_view(target.os) == "windows";
    const std::string target_name(target.name);
    // CI.2 review (no-op cost): with a cache root, an unchanged library's digest comes from a
    // MAC'd stat index (device, file id, size, mtime, ctime; 2 s racily-clean guard; bypassed
    // by --verify-incremental / AGNI_INTERNAL_NO_STAT_CACHE, like Agni's own) and its CRT scan
    // from link-libraries-crt.v2 keyed by that digest: a no-op build reads no library bytes.
    std::optional<StatIndex> index;
    std::vector<std::pair<std::string, bool>> crt_rows;
    bool crt_dirty = false;
    const auto crt_file = cache_root / "link-libraries-crt.v2";
    if (!cache_root.empty()) {
        index.emplace(cache_secret(), cache_root / "link-libraries.stat-index.v1");
        if (windows) {
            crt_rows = internal::ReadLinkCrt(crt_file);
        }
    }
    const auto digest_of = [&](const fs::path& file, bool& dynamic_crt) {
        if (!index) {
            return internal::BoundedFileDigest(file, max_project_library_bytes,
                                       windows ? &dynamic_crt : nullptr);
        }
        auto digest = index->raw_fingerprint_of(file, max_project_library_bytes);
        if (!digest || !windows) {
            return digest;
        }
        const auto known = std::find_if(crt_rows.begin(), crt_rows.end(),
                                        [&](const auto& row) { return row.first == *digest; });
        if (known != crt_rows.end()) {
            dynamic_crt = known->second;
            return digest;
        }
        // A new digest: scan once (the scan's own digest wins if the file changed meanwhile).
        digest = internal::BoundedFileDigest(file, max_project_library_bytes, &dynamic_crt);
        if (digest) {
            crt_rows.insert(crt_rows.begin(), {*digest, dynamic_crt});
            crt_rows.resize(std::min(crt_rows.size(), internal::kMaxLinkCrtEntries));
            crt_dirty = true;
        }
        return digest;
    };
    // A library-dirs candidate: false when absent; an error other than "not found" (EACCES, a
    // dangling parent) is PKG0001, never a silent fall back to a system library.
    const auto present = [](const fs::path& candidate, const std::string& at) {
        std::error_code error;
        const auto status = fs::symlink_status(candidate, error);
        if (error && status.type() != fs::file_type::not_found) {
            internal::FailPackage("PKG0001", at + " cannot be resolved (a library-dirs entry cannot be queried)");
        }
        return fs::exists(status);
    };
    // A name used by several packages must resolve the same way in each (one system library, or
    // one canonical file): the linker sees one `name` per link.
    // A conflict is refused, naming both uses by package and index, never the value.
    struct Use {
        std::string at;
        std::optional<fs::path> file; // nullopt: a system library
    };
    std::map<std::string, Use> uses;
    // True: `name` already resolved the same way (skip); fails on a different resolution.
    const auto seen = [&](const std::string& name, const std::string& at,
                          const std::optional<fs::path>& file) {
        const auto found = uses.find(name);
        if (found == uses.end()) {
            uses.emplace(name, Use{at, file});
            return false;
        }
        if (found->second.file != file) {
            internal::FailPackage("PKG0001", at + " and " + found->second.at +
                                " name the same library but resolve it differently (" +
                                (file && found->second.file ? "two different files"
                                                            : "a library-dirs file and a system "
                                                              "library") +
                                "); rename one of them");
        }
        return true;
    };
    for (const auto& [id, package] : graph.packages) {
        (void)id;
        const auto names = package.libraries.find(target_name);
        if (names == package.libraries.end()) {
            continue;
        }
        const std::string where = "package " + package.name + " [target." + target_name + "]";
        // Confined directories, in manifest order (none: every name is a system library).
        std::vector<fs::path> dirs;
        if (const auto listed = package.library_dirs.find(target_name);
            listed != package.library_dirs.end()) {
            std::error_code error;
            const auto root = fs::canonical(package.root, error);
            if (error) {
                internal::FailPackage("PKG0001", where + " package root cannot be resolved");
            }
            for (size_t i = 0; i < listed->second.size(); ++i) {
                const std::string at = where + " library-dirs[" + std::to_string(i) + "]";
                const auto& relative = listed->second[i];
                if (!internal::ValidLibraryDir(relative)) { // re-checked: the parse is the only producer
                    internal::FailPackage("PKG0001", at + " is not a package-relative directory");
                }
                const auto dir = fs::canonical(root / fs::path(relative), error);
                if (error || !fs::is_directory(dir, error)) {
                    internal::FailPackage("PKG0001", at + " is not an existing directory (build the library "
                                         "first, or fix the path)");
                }
                if (!internal::InsideRoot(root, dir)) {
                    internal::FailPackage("PKG0001", at + " resolves outside the package root (a link or "
                                         "junction leaves it)");
                }
                dirs.push_back(dir);
            }
            for (size_t n = 0; n < names->second.size(); ++n) {
                const auto& name = names->second[n];
                const std::string at = where + " libraries[" + std::to_string(n) + "]";
                std::optional<fs::path> found;
                for (const auto& dir : dirs) {
                    const auto candidate = dir / (windows ? name + ".lib" : "lib" + name + ".a");
                    if (present(candidate, at)) {
                        found = candidate;
                        break;
                    }
                    if (!windows) {
                        // D-CI2-2: a shared library linked by path records that path as its
                        // run-time name; only static archives come from library-dirs here.
                        for (const char* suffix : {".so", ".dylib"}) {
                            if (present(dir / ("lib" + name + suffix), at)) {
                                internal::FailPackage("PKG0001", at + " finds only a shared library in "
                                                     "library-dirs; link a static archive "
                                                     "(lib<name>.a) or load it with std::dylib");
                            }
                        }
                    }
                }
                if (!found) {
                    if (!seen(name, at, std::nullopt)) {
                        out.system.push_back(name);
                    }
                    continue;
                }
                const auto file = fs::canonical(*found, error);
                if (error) {
                    internal::FailPackage("PKG0001", at + " cannot be resolved (a dangling link or unreadable "
                                         "path)");
                }
                if (!internal::InsideRoot(root, file)) {
                    internal::FailPackage("PKG0001", at + " resolves outside the package root (a link or "
                                         "junction leaves it)");
                }
                if (seen(name, at, file)) {
                    continue; // the same file, already digested
                }
                const auto status = fs::status(file, error);
                if (error || !fs::is_regular_file(status)) {
                    internal::FailPackage("PKG0001", at + " is not a regular file");
                }
                const auto size = fs::file_size(file, error);
                if (error || size > max_project_library_bytes) {
                    internal::FailPackage("PKG0001", at + " exceeds " +
                                        std::to_string(max_project_library_bytes >> 20) +
                                        " MiB or cannot be read");
                }
                bool dynamic_crt = false;
                const auto digest = digest_of(file, dynamic_crt);
                if (!digest) {
                    internal::FailPackage("PKG0001", at + " exceeds " +
                                        std::to_string(max_project_library_bytes >> 20) +
                                        " MiB or cannot be read");
                }
                out.files.push_back({name, file, *digest, dynamic_crt});
            }
            continue;
        }
        for (size_t n = 0; n < names->second.size(); ++n) {
            const auto& name = names->second[n];
            if (!seen(name, where + " libraries[" + std::to_string(n) + "]", std::nullopt)) {
                out.system.push_back(name);
            }
        }
    }
    if (out.system.size() + out.files.size() > max_link_libraries) {
        internal::FailPackage("PKG0001", "the package graph names more than " + std::to_string(max_link_libraries) +
                            " libraries for target " + target_name);
    }
    if (index) {
        index->save(); // best effort
    }
    if (crt_dirty) {
        internal::WriteLinkCrt(crt_file, crt_rows);
    }
    return out;
}


void record_link_library_lock(const fs::path& root, const Graph& graph, const std::string& target,
                              const std::vector<ProjectLibrary>& current, bool locked) {
    const auto scope = internal::FindLockScope(root);
    const auto lock = lock_path(scope.root); // D-B20: the workspace lock
    if (!fs::is_regular_file(lock)) {
        if (locked && !current.empty()) {
            internal::FailPackage("PKG0007", "missing " + lock.filename().string() + "; run " +
                                std::string(tool_name) + " fetch before using --locked");
        }
        return;
    }
    auto data = internal::ReadDocument(lock);
    const auto old = internal::LinkLibraryRows(data);
    // D-CI2-7: rows are keyed by owning package. `package` of the graph names `name` in
    // `[target.<t>] libraries`.
    const auto names = [&](const std::string& package, const std::string& t,
                           const std::string& name) {
        const auto entry = graph.packages.find(package);
        if (entry == graph.packages.end()) {
            return false;
        }
        const auto& libs = entry->second.libraries;
        const auto found = libs.find(t);
        return found != libs.end() &&
               std::find(found->second.begin(), found->second.end(), name) != found->second.end();
    };
    const auto resolved_to_file = [&](const internal::LinkLibraryLock& row) {
        return std::any_of(current.begin(), current.end(),
                           [&](const ProjectLibrary& file) { return file.name == row.name; });
    };
    // This build's rows: one per graph package naming a resolved file (resolve_link_inputs
    // already refused a name two packages resolve differently, so each owner links this file).
    std::vector<internal::LinkLibraryLock> fresh;
    for (const auto& file : current) {
        for (const auto& [id, package] : graph.packages) {
            (void)package;
            if (names(id, target, file.name)) {
                fresh.push_back({target, id, file.name, file.digest});
            }
        }
    }
    if (locked) {
        // A row of this target a graph package still names but no library-dirs holds now: the
        // file vanished and the name would silently link a system library (or fail at the
        // linker). An unlocked build drops such a row (the package now links a system library).
        for (const auto& row : old) {
            if (row.target == target && names(row.package, target, row.name) &&
                !resolved_to_file(row)) {
                internal::FailPackage("PKG0007",
                     "[target." + target + "] libraries " + row.name +
                         " is locked to a library-dirs file (" + lock.filename().string() +
                         ") but no library-dirs holds it now; build the library, or "
                         "run " +
                         std::string(tool_name) + " build without --locked to update the lock");
            }
        }
        for (const auto& row : fresh) {
            const auto found = std::find_if(old.begin(), old.end(), [&](const internal::LinkLibraryLock& o) {
                return o.target == target && o.package == row.package && o.name == row.name;
            });
            if (found == old.end() || found->digest != row.digest) {
                internal::FailPackage("PKG0007",
                     "[target." + target + "] libraries " + row.name +
                         (found == old.end() ? " has no " + lock.filename().string() + " row"
                                             : " drifted from " + lock.filename().string() +
                                                   " (digest): the library file changed") +
                         "; run " + std::string(tool_name) +
                         " build without --locked to update the lock");
            }
        }
        return;
    }
    // The build owns exactly the rows of its graph's packages: those of this target are replaced
    // by `fresh`; those of other targets stay while the package still names the library there.
    // Rows of packages outside the graph (another workspace member's, D-B20; the reader already
    // refused ids the lock does not hold, and a lock rewrite prunes them) stay untouched.
    std::vector<internal::LinkLibraryLock> rows;
    for (const auto& row : old) {
        if (!graph.packages.contains(row.package) ||
            (row.target != target && names(row.package, row.target, row.name))) {
            rows.push_back(row);
        }
    }
    rows.insert(rows.end(), fresh.begin(), fresh.end());
    std::sort(rows.begin(), rows.end(), [](const internal::LinkLibraryLock& a, const internal::LinkLibraryLock& b) {
        return std::tie(a.target, a.package, a.name) < std::tie(b.target, b.package, b.name);
    });
    if (rows.size() > max_link_library_lock_entries) {
        internal::FailPackage("PKG0001", "more than " + std::to_string(max_link_library_lock_entries) +
                            " project libraries to lock");
    }
    toml::array list;
    for (const auto& row : rows) {
        list.push_back(toml::table{{"target", row.target},
                                   {"package", row.package},
                                   {"name", row.name},
                                   {"digest", row.digest}});
    }
    auto updated = data;
    updated.erase(internal::kLinkLibraryLockKey);
    if (!list.empty()) {
        updated.insert(internal::kLinkLibraryLockKey, std::move(list));
    }
    if (updated != data) {
        internal::WriteMetadata(lock, internal::FormatDocument(updated)); // unchanged rows: the lock file is not rewritten
    }
}


} // namespace crux::project
