#include "package/LinkInputs.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "cache/KeyFile.hpp"
#include "cache/StatIndex.hpp"
#include "package/CoffRuntime.hpp"
#include "package/Diagnostic.hpp"
#include "package/Discovery.hpp"
#include "package/Document.hpp"
#include "package/LockFormat.hpp"
#include "package/LockWriter.hpp"
#include "package/PackageGraph.hpp"
#include "package/Workspace.hpp"
#include "platform/Files.hpp"
#include "support/ToolName.hpp"
#include "Target.hpp"
#include "TomlInclude.hpp"

namespace Agni::Project
{
namespace Fs = std::filesystem;
} // namespace Agni::Project

namespace Agni::Project::Internal
{
namespace
{

// CI.2: `path` lies at or below `root` component-wise (both canonical: same
// spelling, links, junctions and 8.3 short names already resolved by the OS
// final-path query).
auto InsideRoot(const Fs::path& root, const Fs::path& path) -> bool
{
    auto at = path.begin();
    for (const auto& part : root)
    {
        if (at == path.end() || *at++ != part)
        {
            return false;
        }
    }
    return true;
}

// CI.2 review (no-op cost): the dynamic-CRT scan result per library digest, so
// an unchanged library (digest from the stat index) is never re-read. Lines
// `<64 hex> <0|1>`, newest first, at most 256. Advisory only (it picks a
// warning, never a link input or a lock row): a damaged or unreadable file is
// ignored, a failed write is not an error.
constexpr size_t k_MaxLinkCrtEntries = 256;

constexpr std::string_view k_LinkCrtHeader = "agni-link-crt-2\n";

auto ReadLinkCrt(const Fs::path& file) -> std::vector<std::pair<std::string, bool>>
{
    std::vector<std::pair<std::string, bool>> rows;
    const auto k_Read = ReadBounded(file, k_LinkCrtHeader.size() + k_MaxLinkCrtEntries * 67);
    if (k_Read.m_Status != BoundedRead::Status::Ok || !k_Read.m_Text.starts_with(k_LinkCrtHeader))
    {
        return rows;
    }
    std::string_view rest = std::string_view(k_Read.m_Text).substr(k_LinkCrtHeader.size());
    while (!rest.empty() && rows.size() < k_MaxLinkCrtEntries)
    {
        if (rest.size() < 67 || rest[64] != ' ' || (rest[65] != '0' && rest[65] != '1') || rest[66] != '\n' ||
            !LowerHex64(rest.substr(0, 64)))
        {
            return {};
        }
        rows.emplace_back(std::string(rest.substr(0, 64)), rest[65] == '1');
        rest.remove_prefix(67);
    }
    return rows;
}

void WriteLinkCrt(const Fs::path& file, const std::vector<std::pair<std::string, bool>>& rows)
{
    std::string text(k_LinkCrtHeader);
    for (size_t i = 0; i < rows.size() && i < k_MaxLinkCrtEntries; ++i)
    {
        text += rows[i].first + (rows[i].second ? " 1\n" : " 0\n");
    }
    if (const auto k_Wrote = TryReplaceFileContents(file, text); !k_Wrote)
    {
        return; // advisory cache
    }
}

constexpr std::string_view k_LinkLibraryLockKey = "link_library";

// D-CI2-7: one row per (target, owning package, name).
struct LinkLibraryLock
{
    std::string m_Target, m_Package, m_Name, m_Digest;
};

// Untrusted lock rows: bounded count, exactly four keys, validated spellings,
// `package` one of the lock's own package ids; PKG0007 names the row index,
// never its bytes.
auto LinkLibraryRows(const toml::table& data) -> std::expected<std::vector<LinkLibraryLock>, Error>
{
    std::vector<LinkLibraryLock> rows;
    const auto* node = data.get(k_LinkLibraryLockKey);
    if (!node)
    {
        return rows;
    }
    const auto* list = node->as_array();
    if (!list || list->size() > k_MaxLinkLibraryLockEntries)
    {
        return PackageError("PKG0007", "lockfile link_library must be an array of at most " +
                                           std::to_string(k_MaxLinkLibraryLockEntries) + " tables");
    }
    const auto k_Packages = LockPackageIds(data);
    std::set<std::tuple<std::string, std::string, std::string>> seen;
    for (size_t i = 0; i < list->size(); ++i)
    {
        const auto k_Bad = [&](const char* what)
        {
            return PackageError("PKG0007", "lockfile link_library row " + std::to_string(i + 1) + ": " + what);
        };
        const auto* row = list->get(i)->as_table();
        if (!row || row->size() != 4)
        {
            return k_Bad("must be a table of target, package, name and digest");
        }
        const auto k_Text = [&](const char* key) -> std::expected<std::string, Error>
        {
            const auto* value = row->get(key);
            const auto* string = value ? value->as_string() : nullptr;
            if (!string)
            {
                return k_Bad("target, package, name and digest must be strings");
            }
            return string->get();
        };
        auto tTarget = k_Text("target");
        if (!tTarget)
        {
            return std::unexpected(tTarget.error());
        }
        auto tPackage = k_Text("package");
        if (!tPackage)
        {
            return std::unexpected(tPackage.error());
        }
        auto tName = k_Text("name");
        if (!tName)
        {
            return std::unexpected(tName.error());
        }
        auto tDigest = k_Text("digest");
        if (!tDigest)
        {
            return std::unexpected(tDigest.error());
        }
        LinkLibraryLock entry{std::move(*tTarget), std::move(*tPackage), std::move(*tName), std::move(*tDigest)};
        if (!FindTarget(entry.m_Target))
        {
            return k_Bad("target must be a known target name");
        }
        // Package ids are `p_` + hex (lock_fingerprint); the bound comes before the
        // lookup.
        if (entry.m_Package.size() > 64 || !k_Packages.contains(entry.m_Package))
        {
            return k_Bad("package must be the id of a package in the lock");
        }
        if (!ValidLinkLibrary(entry.m_Name))
        {
            return k_Bad("name must be a bare library name");
        }
        if (!LowerHex64(entry.m_Digest))
        {
            return k_Bad("digest must be 64 lower-case hex digits");
        }
        if (!seen.emplace(entry.m_Target, entry.m_Package, entry.m_Name).second)
        {
            return k_Bad("repeats a target, package and name");
        }
        rows.push_back(std::move(entry));
    }
    return rows;
}

} // namespace
} // namespace Agni::Project::Internal

namespace Agni::Project
{

auto IsAndroidPlatformStubStem(std::string_view name) -> bool
{
    static constexpr std::string_view k_Stubs[] = {
        "android",        "log",         "c",      "m",          "dl",
        "vulkan",         "jnigraphics", "EGL",    "GLESv1_CM",  "GLESv2",
        "GLESv3",         "OpenSLES",    "aaudio", "camera2ndk", "mediandk",
        "neuralnetworks", "z",           "amidi",  "binder_ndk", "nativewindow",
        "nativehelper",   "sync",
    };
    for (const auto k_Stub : k_Stubs)
    {
        if (name == k_Stub)
        {
            return true;
        }
    }
    return false;
}

auto TryResolveLinkInputs(const Graph& graph, const TargetDescription& target, const Fs::path& cacheRoot)
    -> std::expected<LinkInputs, Error>
{
    LinkInputs out;
    const bool k_Windows = std::string_view(target.m_Os) == "windows";
    const bool k_Android = std::string_view(target.m_Os) == "android";
    const std::string k_TargetName(target.m_Name);
    // CI.2 review (no-op cost): with a cache root, an unchanged library's digest
    // comes from a MAC'd stat index (device, file id, size, mtime, ctime; 2 s
    // racily-clean guard; bypassed by --verify-incremental /
    // AGNI_INTERNAL_NO_STAT_CACHE, like Agni's own) and its CRT scan from
    // link-libraries-crt.v2 keyed by that digest: a no-op build reads no library
    // bytes.
    std::optional<StatIndex> index;
    std::vector<std::pair<std::string, bool>> crtRows;
    bool crtDirty = false;
    const auto k_CrtFile = cacheRoot / "link-libraries-crt.v2";
    if (!cacheRoot.empty())
    {
        auto loadedSecret = LoadOrCreateCacheSecret();
        if (!loadedSecret)
        {
            return Internal::PackageError("", loadedSecret.error());
        }
        index.emplace(*loadedSecret, cacheRoot / "link-libraries.stat-index.v1");
        if (k_Windows)
        {
            crtRows = Internal::ReadLinkCrt(k_CrtFile);
        }
    }
    const auto k_DigestOf = [&](const Fs::path& file, bool& dynamicCrt)
    {
        if (!index)
        {
            return Internal::BoundedFileDigest(file, k_MaxProjectLibraryBytes, k_Windows ? &dynamicCrt : nullptr);
        }
        auto digest = index->RawFingerprintOf(file, k_MaxProjectLibraryBytes);
        if (!digest || !k_Windows)
        {
            return digest;
        }
        const auto k_Known = std::find_if(crtRows.begin(), crtRows.end(),
                                          [&](const auto& row)
                                          {
                                              return row.first == *digest;
                                          });
        if (k_Known != crtRows.end())
        {
            dynamicCrt = k_Known->second;
            return digest;
        }
        // A new digest: scan once (the scan's own digest wins if the file changed
        // meanwhile).
        digest = Internal::BoundedFileDigest(file, k_MaxProjectLibraryBytes, &dynamicCrt);
        if (digest)
        {
            crtRows.insert(crtRows.begin(), {*digest, dynamicCrt});
            crtRows.resize(std::min(crtRows.size(), Internal::k_MaxLinkCrtEntries));
            crtDirty = true;
        }
        return digest;
    };
    // A library-dirs candidate: false when absent; an error other than "not
    // found" (EACCES, a dangling parent) is PKG0001, never a silent fall back to
    // a system library.
    const auto k_Present = [](const Fs::path& candidate, const std::string& at) -> std::expected<bool, Error>
    {
        std::error_code error;
        const auto k_Status = Fs::symlink_status(candidate, error);
        if (error && k_Status.type() != Fs::file_type::not_found)
        {
            return Internal::PackageError("PKG0001",
                                          at + " cannot be resolved (a library-dirs entry cannot be queried)");
        }
        return Fs::exists(k_Status);
    };
    // A name used by several packages must resolve the same way in each (one
    // system library, or one canonical file): the linker sees one `name` per
    // link. A conflict is refused, naming both uses by package and index, never
    // the value.
    struct Use
    {
        std::string m_At;
        std::optional<Fs::path> m_File; // nullopt: a system library
    };
    std::map<std::string, Use> uses;
    // True: `name` already resolved the same way (skip); fails on a different
    // resolution.
    const auto k_Seen = [&](const std::string& name, const std::string& at,
                            const std::optional<Fs::path>& file) -> std::expected<bool, Error>
    {
        const auto k_Found = uses.find(name);
        if (k_Found == uses.end())
        {
            uses.emplace(name, Use{at, file});
            return false;
        }
        if (k_Found->second.m_File != file)
        {
            return Internal::PackageError(
                "PKG0001", at + " and " + k_Found->second.m_At + " name the same library but resolve it differently (" +
                               (file && k_Found->second.m_File ? "two different files"
                                                               : "a library-dirs file and a system "
                                                                 "library") +
                               "); rename one of them");
        }
        return true;
    };
    for (const auto& [k_Id, k_Package] : graph.m_Packages)
    {
        (void)k_Id;
        const auto k_Names = k_Package.m_Libraries.find(k_TargetName);
        if (k_Names == k_Package.m_Libraries.end())
        {
            continue;
        }
        const std::string k_Where = "package " + k_Package.m_Name + " [target." + k_TargetName + "]";
        // Confined directories, in manifest order (none: every name is a system
        // library).
        std::vector<Fs::path> dirs;
        if (const auto k_Listed = k_Package.m_LibraryDirs.find(k_TargetName); k_Listed != k_Package.m_LibraryDirs.end())
        {
            std::error_code error;
            const auto k_Root = Fs::canonical(k_Package.m_Root, error);
            if (error)
            {
                return Internal::PackageError("PKG0001", k_Where + " package root cannot be resolved");
            }
            for (size_t i = 0; i < k_Listed->second.size(); ++i)
            {
                const std::string k_At = k_Where + " library-dirs[" + std::to_string(i) + "]";
                const auto& relative = k_Listed->second[i];
                if (!Internal::ValidLibraryDir(relative))
                { // re-checked: the parse is the only producer
                    return Internal::PackageError("PKG0001", k_At + " is not a package-relative directory");
                }
                const auto k_Dir = Fs::canonical(k_Root / Fs::path(relative), error);
                if (error || !Fs::is_directory(k_Dir, error))
                {
                    return Internal::PackageError("PKG0001", k_At + " is not an existing directory (build the library "
                                                                    "first, or fix the path)");
                }
                if (!Internal::InsideRoot(k_Root, k_Dir))
                {
                    return Internal::PackageError("PKG0001", k_At + " resolves outside the package root (a link or "
                                                                    "junction leaves it)");
                }
                dirs.push_back(k_Dir);
            }
            for (size_t n = 0; n < k_Names->second.size(); ++n)
            {
                const auto& name = k_Names->second[n];
                const std::string k_At = k_Where + " libraries[" + std::to_string(n) + "]";
                std::optional<Fs::path> found;
                for (const auto& dir : dirs)
                {
                    const auto k_Candidate = dir / (k_Windows ? name + ".lib" : "lib" + name + ".a");
                    const auto k_Exists = k_Present(k_Candidate, k_At);
                    if (!k_Exists)
                    {
                        return std::unexpected(k_Exists.error());
                    }
                    if (*k_Exists)
                    {
                        if (k_Android && IsAndroidPlatformStubStem(name))
                        {
                            std::string msg = k_At;
                            msg += " attempts to override Android NDK platform stub '";
                            msg += name;
                            msg += "' with a local archive in library-dirs; link platform stubs from "
                                   "the NDK sysroot instead";
                            return Internal::PackageError("PKG0001", msg);
                        }
                        found = k_Candidate;
                        break;
                    }
                    if (!k_Windows)
                    {
                        // D-CI2-2: a shared library linked by path records that path as its
                        // run-time name; only static archives come from library-dirs here.
                        for (const char* suffix : {".so", ".dylib"})
                        {
                            const auto k_Sh = k_Present(dir / ("lib" + name + suffix), k_At);
                            if (!k_Sh)
                            {
                                return std::unexpected(k_Sh.error());
                            }
                            if (*k_Sh)
                            {
                                return Internal::PackageError("PKG0001",
                                                              k_At + " finds only a shared library in "
                                                                     "library-dirs; link a static archive "
                                                                     "(lib<name>.a) or load it with std::dylib");
                            }
                        }
                    }
                }
                if (!found)
                {
                    const auto k_Dup = k_Seen(name, k_At, std::nullopt);
                    if (!k_Dup)
                    {
                        return std::unexpected(k_Dup.error());
                    }
                    if (!*k_Dup)
                    {
                        out.m_System.push_back(name);
                    }
                    continue;
                }
                const auto k_File = Fs::canonical(*found, error);
                if (error)
                {
                    return Internal::PackageError("PKG0001", k_At +
                                                                 " cannot be resolved (a dangling link or unreadable "
                                                                 "path)");
                }
                if (!Internal::InsideRoot(k_Root, k_File))
                {
                    return Internal::PackageError("PKG0001", k_At + " resolves outside the package root (a link or "
                                                                    "junction leaves it)");
                }
                const auto k_Dup = k_Seen(name, k_At, k_File);
                if (!k_Dup)
                {
                    return std::unexpected(k_Dup.error());
                }
                if (*k_Dup)
                {
                    continue; // the same file, already digested
                }
                const auto k_Status = Fs::status(k_File, error);
                if (error || !Fs::is_regular_file(k_Status))
                {
                    return Internal::PackageError("PKG0001", k_At + " is not a regular file");
                }
                const auto k_Size = Fs::file_size(k_File, error);
                if (error || k_Size > k_MaxProjectLibraryBytes)
                {
                    return Internal::PackageError("PKG0001", k_At + " exceeds " +
                                                                 std::to_string(k_MaxProjectLibraryBytes >> 20U) +
                                                                 " MiB or cannot be read");
                }
                bool dynamicCrt = false;
                const auto k_Digest = k_DigestOf(k_File, dynamicCrt);
                if (!k_Digest)
                {
                    return Internal::PackageError("PKG0001", k_At + " exceeds " +
                                                                 std::to_string(k_MaxProjectLibraryBytes >> 20U) +
                                                                 " MiB or cannot be read");
                }
                out.m_Files.push_back({name, k_File, *k_Digest, dynamicCrt});
            }
            continue;
        }
        for (size_t n = 0; n < k_Names->second.size(); ++n)
        {
            const auto& name = k_Names->second[n];
            const auto k_Dup = k_Seen(name, k_Where + " libraries[" + std::to_string(n) + "]", std::nullopt);
            if (!k_Dup)
            {
                return std::unexpected(k_Dup.error());
            }
            if (!*k_Dup)
            {
                out.m_System.push_back(name);
            }
        }
    }
    if (out.m_System.size() + out.m_Files.size() > k_MaxLinkLibraries)
    {
        return Internal::PackageError("PKG0001", "the package graph names more than " +
                                                     std::to_string(k_MaxLinkLibraries) + " libraries for target " +
                                                     k_TargetName);
    }
    if (index)
    {
        index->Save(); // best effort
    }
    if (crtDirty)
    {
        Internal::WriteLinkCrt(k_CrtFile, crtRows);
    }
    return out;
}

auto TryRecordLinkLibraryLock(const Fs::path& root, const Graph& graph, const std::string& target,
                              const std::vector<ProjectLibrary>& current, bool locked) -> std::expected<void, Error>
{
    const auto k_Scope = Internal::FindLockScope(root);
    if (!k_Scope)
    {
        return std::unexpected(k_Scope.error());
    }
    const auto k_Lock = LockPath(k_Scope->m_Root); // D-B20: the workspace lock
    std::error_code ec;
    if (!Fs::is_regular_file(k_Lock, ec) || ec)
    {
        if (locked && !current.empty())
        {
            return Internal::PackageError("PKG0007", "missing " + k_Lock.filename().string() + "; run " +
                                                         std::string(k_ToolName) + " fetch before using --locked");
        }
        return {};
    }
    auto data = Internal::ReadDocument(k_Lock);
    if (!data)
    {
        return std::unexpected(data.error());
    }
    const auto k_Old = Internal::LinkLibraryRows(*data);
    if (!k_Old)
    {
        return std::unexpected(k_Old.error());
    }
    // D-CI2-7: rows are keyed by owning package. `package` of the graph names
    // `name` in
    // `[target.<t>] libraries`.
    const auto k_Names = [&](const std::string& package, const std::string& t, const std::string& name)
    {
        const auto k_Entry = graph.m_Packages.find(package);
        if (k_Entry == graph.m_Packages.end())
        {
            return false;
        }
        const auto& libs = k_Entry->second.m_Libraries;
        const auto k_Found = libs.find(t);
        return k_Found != libs.end() &&
               std::find(k_Found->second.begin(), k_Found->second.end(), name) != k_Found->second.end();
    };
    // When preserving rows belonging to OTHER targets during an unlocked build,
    // also honor `[c-interop.target.<profile>]` and base `[c-interop]` libs so
    // switching targets never drops target-qualified metadata declared there.
    const auto k_NamedInOtherTarget = [&](const std::string& package, const std::string& t, const std::string& name)
    {
        if (k_Names(package, t, name))
        {
            return true;
        }
        const auto k_Entry = graph.m_Packages.find(package);
        if (k_Entry == graph.m_Packages.end())
        {
            return false;
        }
        const auto& ci = k_Entry->second.m_CInterop;
        if (const auto k_CiTarget = ci.m_Targets.find(t); k_CiTarget != ci.m_Targets.end())
        {
            if (std::find(k_CiTarget->second.m_Libs.begin(), k_CiTarget->second.m_Libs.end(), name) !=
                k_CiTarget->second.m_Libs.end())
            {
                return true;
            }
        }
        return std::find(ci.m_Base.m_Libs.begin(), ci.m_Base.m_Libs.end(), name) != ci.m_Base.m_Libs.end();
    };
    const auto k_ResolvedToFile = [&](const Internal::LinkLibraryLock& row)
    {
        return std::any_of(current.begin(), current.end(),
                           [&](const ProjectLibrary& file)
                           {
                               return file.m_Name == row.m_Name;
                           });
    };
    // This build's rows: one per graph package naming a resolved file
    // (resolve_link_inputs already refused a name two packages resolve
    // differently, so each owner links this file).
    std::vector<Internal::LinkLibraryLock> fresh;
    for (const auto& file : current)
    {
        for (const auto& [k_Id, k_Package] : graph.m_Packages)
        {
            (void)k_Package;
            if (k_Names(k_Id, target, file.m_Name))
            {
                fresh.push_back({target, k_Id, file.m_Name, file.m_Digest});
            }
        }
    }
    if (locked)
    {
        // A row of this target a graph package still names but no library-dirs
        // holds now: the file vanished and the name would silently link a system
        // library (or fail at the linker). An unlocked build drops such a row (the
        // package now links a system library).
        for (const auto& row : *k_Old)
        {
            if (row.m_Target == target && k_Names(row.m_Package, target, row.m_Name) && !k_ResolvedToFile(row))
            {
                return Internal::PackageError(
                    "PKG0007", "[target." + target + "] libraries " + row.m_Name +
                                   " is locked to a library-dirs file (" + k_Lock.filename().string() +
                                   ") but no library-dirs holds it now; build the library, or "
                                   "run " +
                                   std::string(k_ToolName) + " build without --locked to update the lock");
            }
        }
        for (const auto& row : fresh)
        {
            const auto k_Found =
                std::find_if(k_Old->begin(), k_Old->end(),
                             [&](const Internal::LinkLibraryLock& o)
                             {
                                 return o.m_Target == target && o.m_Package == row.m_Package && o.m_Name == row.m_Name;
                             });
            if (k_Found == k_Old->end() || k_Found->m_Digest != row.m_Digest)
            {
                return Internal::PackageError(
                    "PKG0007", "[target." + target + "] libraries " + row.m_Name +
                                   (k_Found == k_Old->end() ? " has no " + k_Lock.filename().string() + " row"
                                                            : " drifted from " + k_Lock.filename().string() +
                                                                  " (digest): the library file changed") +
                                   "; run " + std::string(k_ToolName) + " build without --locked to update the lock");
            }
        }
        return {};
    }
    // The build owns exactly the rows of its graph's packages: those of this
    // target are replaced by `fresh`; those of other targets stay while the
    // package still names the library there. Rows of packages outside the graph
    // (another workspace member's, D-B20; the reader already refused ids the lock
    // does not hold, and a lock rewrite prunes them) stay untouched.
    std::vector<Internal::LinkLibraryLock> rows;
    for (const auto& row : *k_Old)
    {
        if (!graph.m_Packages.contains(row.m_Package) ||
            (row.m_Target != target && k_NamedInOtherTarget(row.m_Package, row.m_Target, row.m_Name)))
        {
            rows.push_back(row);
        }
    }
    rows.insert(rows.end(), fresh.begin(), fresh.end());
    std::sort(rows.begin(), rows.end(),
              [](const Internal::LinkLibraryLock& a, const Internal::LinkLibraryLock& b)
              {
                  return std::tie(a.m_Target, a.m_Package, a.m_Name) < std::tie(b.m_Target, b.m_Package, b.m_Name);
              });
    if (rows.size() > k_MaxLinkLibraryLockEntries)
    {
        return Internal::PackageError("PKG0001", "more than " + std::to_string(k_MaxLinkLibraryLockEntries) +
                                                     " project libraries to lock");
    }
    toml::array list;
    for (const auto& row : rows)
    {
        list.push_back(toml::table{
            {"target", row.m_Target}, {"package", row.m_Package}, {"name", row.m_Name}, {"digest", row.m_Digest}});
    }
    auto updated = *data;
    updated.erase(Internal::k_LinkLibraryLockKey);
    if (!list.empty())
    {
        updated.insert(Internal::k_LinkLibraryLockKey, std::move(list));
    }
    if (updated != *data)
    {
        return Internal::WriteMetadata(
            k_Lock, Internal::FormatDocument(updated)); // unchanged rows: the lock file is not rewritten
    }
    return {};
}

} // namespace Agni::Project
