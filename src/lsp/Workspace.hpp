#pragma once

// The workspace index (history.md#editor-tooling-r3 R3c.3, D245-D249): one
// background Program per package source root under the open folders (plus one
// per standalone module root), each entered by a synthetic module that imports
// every `.agni` file of that root. Its references and declarations serve
// textDocument/references and workspace/symbol. Built on the analysis worker
// from an immutable job; the main thread only reads a finished index.
#include <atomic>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>

#include "lsp/Documents.hpp"

namespace Agni::Lsp
{
// The synthetic entry's file name under each indexed root. It is never read
// from disk; a real file of that name is not indexed (and
// AGNI_INTERNAL_ANALYSIS_STALL may name it to hold a build in tests).
inline constexpr std::string_view k_WorkspaceEntryName = "__agni_workspace__.agni";
// Foreground rename and function references can request a subset of the roots. Such an index
// can only serve the same declaration file and spelling, never general queries.
struct RenameScope
{
    std::string m_TargetKey;
    std::string m_Name;
    std::optional<size_t> m_Cursor = std::nullopt; // direct function query in m_TargetKey
    auto operator==(const RenameScope&) const -> bool = default;
};
// Everything one build reads, copied at submission.
struct WorkspaceJob
{
    std::shared_ptr<const std::atomic<bool>> m_Cancel;
    std::vector<Fs::path> m_Folders;
    std::shared_ptr<Overlays> m_Overlays = std::make_shared<Overlays>();
    const TargetDescription* m_Target = nullptr;
    bool m_TestBuild = true;
    std::optional<LanguageMode> m_LanguageModeOverride;
    uint64_t m_Generation = 0;
    std::optional<RenameScope> m_Rename;
    bool m_Catalog = false;
    // Open documents (path key -> version) whose overlay texts the build reads
    // (D246).
    std::map<std::string, int64_t> m_Versions;
    // The same worker runs document checks and workspace builds serially.
    // A build may read the finished program and resolutions, never UI memos.
    std::unordered_map<std::string, std::shared_ptr<const Analysis>> m_Live;
};
struct WorkspaceIndex
{
    uint64_t m_Generation = 0;
    std::optional<RenameScope> m_Rename;
    bool m_Catalog = false;
    std::map<std::string, int64_t> m_Versions; // as in the job: requests check both (D246)
    // Only present when every spelling was accounted for by import
    // resolution. This result cannot satisfy a general reference query.
    std::string m_CallIdentity;
    struct File
    {
        std::string m_Path, m_Key;
        std::shared_ptr<const std::string> m_Text; // as the build read it
    };
    std::vector<File> m_Files;
    // Files whose load failed (syntax error, misplaced import): no uses of theirs
    // are indexed (D-C111). `text` is null when unreadable.
    struct Degraded
    {
        std::string m_Path, m_Key;
        std::shared_ptr<const std::string> m_Text;
    };
    std::vector<Degraded> m_Degraded;
    // A use or declaration site of one declaration identity (D247).
    struct Site
    {
        uint32_t m_File = 0;
        Span m_Span;
        bool m_Declaration = false; // the declaration's own name
        auto operator<(const Site& other) const -> bool
        {
            return std::tie(m_File, m_Span.m_Start, m_Span.m_End) <
                   std::tie(other.m_File, other.m_Span.m_Start, other.m_Span.m_End);
        }
        auto operator==(const Site& other) const -> bool
        {
            return m_File == other.m_File && m_Span.m_Start == other.m_Span.m_Start &&
                   m_Span.m_End == other.m_Span.m_End;
        }
    };
    // declaration_identity -> sites, sorted by (file, span), no duplicates.
    std::unordered_map<std::string, std::vector<Site>> m_References;
    struct Symbol
    {
        std::string m_Name, m_Container;
        int m_Kind = 0; // LSP SymbolKind
        uint32_t m_File = 0;
        Span m_Span;
        // Top-level declarations: the declaring module's internal name and `pub`
        // (code action imports, D215 / D253); empty / false for members.
        std::string m_Module;
        bool m_PublicSymbol = false;
        bool m_PackageEntry = false; // the module is its package's entry: imported by package name
        Span m_Extent;               // functions and methods: the whole declaration (call
                                     // hierarchy, D254)
    };
    std::vector<Symbol> m_Symbols; // declarations in files under the folders (D248)
    size_t m_Programs = 0;
    size_t m_DiscoveryWorkers = 1;
    size_t m_RootWorkers = 1;
    size_t m_DependenciesReused = 0;
    size_t m_Rebuilt = 0, m_Patched = 0, m_MemoryHits = 0, m_DiskHits = 0, m_Writes = 0;
    std::vector<std::string> m_Notes; // roots or files that could not be indexed, why
    [[nodiscard]]
    auto Sites(const std::string& identity) const -> const std::vector<Site>*
    {
        const auto k_Found = m_References.find(identity);
        return k_Found == m_References.end() ? nullptr : &k_Found->second;
    }
};
// What every reference to one declaration shares (D247): the defining file's
// path key and the declaration name's bytes.
auto DeclarationIdentity(const std::string& targetKey, Span declaration) -> std::string;
// A standalone file's `module a::b` against its path (<root>/a/b.agni): the
// name parts, the module root they imply, and the first part that disagrees
// with the path (the index skips that file; D361 publishes it as a warning).
struct ModulePath
{
    std::vector<Span> m_Names; // empty: no module declaration
    Fs::path m_Root;
    std::optional<Span> m_Mismatch;
};
auto ResolveModulePath(const std::string& text, const Fs::path& file) -> ModulePath;
// True when `file` lies under one of `folders` (all normalized).
auto UnderFolders(const Fs::path& file, const std::vector<Fs::path>& folders) -> bool;
// Runs on the analysis worker: stops via ThreadBailKind::kCancelled when the
// thread's flag is set.
class WorkspaceCache;
auto BuildWorkspace(const WorkspaceJob& job, WorkspaceCache& cache) -> std::shared_ptr<WorkspaceIndex>;
} // namespace Agni::Lsp
