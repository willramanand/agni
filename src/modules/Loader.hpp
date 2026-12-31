#pragma once

#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/FileMetadata.hpp"
#include "base/StringHash.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "modules/Candidate.hpp"
#include "modules/Discovery.hpp"
#include "modules/LoadObserver.hpp"
#include "modules/SnapshotProvider.hpp"
#include "modules/SourceProvider.hpp"
#include "platform/Files.hpp"
#include "source/BodySkips.hpp"
#include "source/PackagePlan.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceOrigin.hpp"
#include "source/Span.hpp"
#include "Target.hpp"

namespace Agni::ModulesInternal
{
namespace Fs = std::filesystem;

inline void FailAndStop(Source& source, std::string code, std::string message, Span span)
{
    RecordFailure(source, Diagnostic{std::move(code), std::move(message), span, source.Locate(span)});
}

[[nodiscard]]
auto TryValidateSource(Source& source) -> bool;
[[nodiscard]]
auto TryRefuseStdOnly(const Unit& unit) -> bool;

// One request owns its walk state and filesystem answers. Only fetches of
// independent candidates run in parallel. Keep, admission, and publication
// execute on the caller in import order.
class ModuleLoader final
{
    static auto ImportSpelling(const std::string& path) -> std::string;
    Source& m_Entry;
    Fs::path m_RootRaw;
    Fs::path m_Root;
    Program m_Program;
    const SourcePlan* m_SourcePlan;
    std::map<std::string, size_t> m_Names;
    std::set<size_t> m_Active, m_Complete;
    const ModuleReuse& m_Reuse;
    LoadObserver& m_Observer;
    const SourceProvider* const k_Sources;
    // P2 b4 slice 2: bodies an import's module summary lets the loader leave
    // unlexed.
    const BodySkips* const k_BodySkips;
    SnapshotProvider& m_Snapshots;
    std::string m_RootPkgLabelOverride;
    const bool k_DeclOnlyStd;
    const LanguageMode k_LanguageMode;
    // Lexes + parses an imported file, its summarized bodies left lazy when it
    // can; any surprise there (a diagnostic, an unconsumed skip) falls back to
    // the full parse. Touches only `source` and `module` (and body_skips' locked
    // key cache): the prefetch workers run it in parallel.
    [[nodiscard]]
    auto UnitLanguageMode(bool shippedStd, const std::string& packageId) const -> LanguageMode
    {
        if (shippedStd)
        {
            return LanguageMode::Beta2026;
        }
        if (m_SourcePlan && !packageId.empty())
        {
            if (const auto k_It = m_SourcePlan->m_Packages.find(packageId);
                k_It != m_SourcePlan->m_Packages.end() && !k_It->second.m_Language.empty())
            {
                if (const auto k_Mode = ParseLanguageMode(k_It->second.m_Language))
                {
                    return *k_Mode;
                }
            }
        }
        return k_LanguageMode;
    }
    [[nodiscard]]
    auto LexAndParse(Source& source, Module& module, std::vector<Span>* usedSkips = nullptr, bool declOnly = false,
                     LanguageMode languageMode = k_DefaultLanguageMode) const -> bool;
    // LoadProgramPartial (D245): an import that stops in the module it loads (a
    // syntax error there, an error reported in that unit) is dropped like any
    // failed import, not fatal.
    const bool k_Partial;
    // P2 b3 (D-P2.40): parallel load. Before the import walk, waves of frontend
    // worker threads read, validate, lex and parse every file the imports may
    // name (paths guessed without probing or logging), and answer the walk's
    // filesystem probes for those paths. The walk stays serial and unchanged:
    // where it resolved a path a worker already answered it takes that answer (or
    // that parse) instead of asking the filesystem (or parsing) itself, so the
    // diagnostics, the inputs log and the unit order are exactly the serial
    // load's. A guess the walk never resolves is dropped unused. Overlays (LSP)
    // and partial loads stay serial.
    struct Fetched
    {
        ModuleCandidate m_Candidate;
        std::error_code m_ExistsError, m_RegularError, m_CanonicalError, m_WeakError;
        bool m_Exists = false, m_Regular = false, m_Parsed = false, m_Stopped = false;
        bool m_Answered = false; // Fetch() succeeded: a faulted or unrun task stays false
        Fs::path m_Canonical, m_Weak;
        std::optional<bool> m_EntryEquivalent; // canonical vs the package's entry file
        std::optional<FileStatMeta> m_ReadStat;
        std::unique_ptr<Source> m_Source;
        Module m_Module;
        bool m_FromSnapshot = false;
        bool m_SnapshotStale = false;
        std::vector<Span> m_InactiveSpans;
        ModuleLinks m_Fixups;
    };
    template <typename T>
    struct Answer
    {
        T m_Value{};
        std::error_code m_Error;
    };
    std::map<Fs::path, Answer<bool>> m_ExistsMemo, m_RegularMemo;
    std::map<Fs::path, Answer<Fs::path>> m_CanonicalMemo, m_WeakMemo;
    std::map<std::pair<Fs::path, Fs::path>, bool> m_EquivalentMemo;
    struct Parsed
    {
        std::unique_ptr<Source> m_Source;
        Module m_Module;
        std::optional<FileStatMeta> m_ReadStat;
        bool m_Stopped = false; // validate / lex / parse threw Stop (diagnostics in source)
        bool m_FromSnapshot = false;
        std::vector<Span> m_InactiveSpans;
        ModuleLinks m_Fixups;
        bool m_TargetSelected = false;
        std::string m_SelectedPackage;
    };
    // NOLINTNEXTLINE(bugprone-exception-escape): map move allocates on MSVC
    struct ExportSummary
    {
        bool m_Usable = false;
        std::string m_PackageId;
        std::string m_ModuleName;
        Fs::path m_CanonicalPath;
        std::string m_HopSourceBytes;
        ModuleExportHop m_HopMeta;
        bool m_HasHopMeta = false;
        std::unordered_set<std::string> m_OwnDecls;
        std::unordered_set<std::string> m_PubOwnDecls;
        std::unordered_set<std::string> m_PkgOnlyDecls;
        std::unordered_map<std::string, std::string> m_PubReexports;
        std::unordered_set<std::string> m_NonPubImports;
    };
    std::map<std::string, Parsed> m_Prefetched; // by canonical path, until the walk takes it
    StringUnorderedMap<ExportSummary> m_ExportSummaryCache;
    DiscoveredRoutes m_DiscoveredExportRoutes;
    std::map<std::string, FileIdentity> m_EntryIdentities; // package id -> its entry file's
    std::map<std::string, FileStatMeta> m_EntryStats;      // package id -> its entry file's stat
    // One guess, on a worker: only `fetched` and the file's own Source / Module
    // are written. The filesystem calls serialize on Windows (4 threads ran a 1M
    // wave as fast as 32), so each answer costs one call where it can: one status
    // for exists + regular, the canonical path's weakly_canonical is itself
    // (canonical is idempotent), the entry's identity is read once.
    auto Fetch(Fetched& fetched) const -> bool;
    // Main thread, after a wave: the answers into the memos, the parses into
    // `prefetched`.
    void KeepFetched(Fetched& fetched);
    void ReleaseSource(const Source& source) const
    {
        if (k_BodySkips)
        {
            k_BodySkips->ForgetSource(source);
        }
    }
    [[nodiscard]]
    auto Prefetch() -> LoadOutcome;
    auto TakePrefetched(const Fs::path& path) -> std::optional<Parsed>
    {
        const auto k_Found = m_Prefetched.find(path.string());
        if (k_Found == m_Prefetched.end())
        {
            return std::nullopt;
        }
        Parsed parsed = std::move(k_Found->second);
        m_Prefetched.erase(k_Found);
        return parsed;
    }
    // The walk's filesystem questions, answered from the memos the prefetch
    // filled. Editor jobs run serially without prefetch, so populate these
    // on demand for the lifetime of this discovery.
    auto ExistsOf(const Fs::path& path, std::error_code& error) -> bool
    {
        if (const auto k_Found = m_ExistsMemo.find(path); k_Found != m_ExistsMemo.end())
        {
            error = k_Found->second.m_Error;
            return k_Found->second.m_Value;
        }
        const auto k_Value = Fs::exists(path, error);
        if (k_Sources && m_ExistsMemo.size() < 16384)
        {
            m_ExistsMemo.emplace(path, Answer<bool>{k_Value, error});
        }
        return k_Value;
    }
    auto RegularOf(const Fs::path& path, std::error_code& error) -> bool
    {
        if (const auto k_Found = m_RegularMemo.find(path); k_Found != m_RegularMemo.end())
        {
            error = k_Found->second.m_Error;
            return k_Found->second.m_Value;
        }
        const auto k_Value = Fs::is_regular_file(path, error);
        if (k_Sources && m_RegularMemo.size() < 16384)
        {
            m_RegularMemo.emplace(path, Answer<bool>{k_Value, error});
        }
        return k_Value;
    }
    auto EquivalentOf(const Fs::path& a, const Fs::path& b) -> bool
    {
        if (const auto k_Found = m_EquivalentMemo.find({a, b}); k_Found != m_EquivalentMemo.end())
        {
            return k_Found->second;
        }
        std::error_code error;
        const bool k_Equal = Fs::equivalent(a, b, error) && !error;
        if (k_Sources && m_EquivalentMemo.size() < 16384)
        {
            m_EquivalentMemo.emplace(std::pair{a, b}, k_Equal);
        }
        return k_Equal;
    }
    auto CanonicalOf(const Fs::path& path, std::error_code& error) -> Fs::path
    {
        if (const auto k_Found = m_CanonicalMemo.find(path); k_Found != m_CanonicalMemo.end())
        {
            error = k_Found->second.m_Error;
            return k_Found->second.m_Value;
        }
        const auto k_Value = Fs::canonical(path, error);
        if (k_Sources && m_CanonicalMemo.size() < 16384)
        {
            m_CanonicalMemo.emplace(path, Answer<Fs::path>{k_Value, error});
        }
        return k_Value;
    }

public:
    ~ModuleLoader();
    ModuleLoader(const ModuleLoader&) = delete;
    auto operator=(const ModuleLoader&) -> ModuleLoader& = delete;
    ModuleLoader(ModuleLoader&&) = delete;
    auto operator=(ModuleLoader&&) -> ModuleLoader& = delete;

private:
    // Open editor documents take precedence over disk; without a provider only
    // disk is used.
    auto Overlay(const Fs::path& path) const -> const std::string*
    {
        return k_Sources ? k_Sources->Text(path) : nullptr;
    }
    struct Request
    {
        std::string m_PackageId, m_LogicalName, m_Key;
        Fs::path m_ModuleRoot, m_Path, m_AllowedRoot;
        bool m_PackageEntry = false;
        bool m_ShippedStd = false;
    };
    [[nodiscard]]
    auto ResolveRequest(Unit& unit, const Import& import, const std::string& name, Request& result) -> bool;
    // A shipped std file checked as the root unit (`agni check stdlib/std/...`,
    // an editor open on stdlib/) has the std privileges its imported copy has
    // (D556 primitive retypes). The canonical path decides, so a user file that
    // only declares `module std.x` gets none; canonicalizing resolves symlinks
    // and, on Windows, the real case of every existing component. The logged
    // probe puts the answer in the inputs log, so a retargeted link or junction
    // invalidates a reused analysis instead of keeping a stale privilege
    // decision.
    auto ShippedStdEntry(const std::string& name) -> bool;
    static auto StdRoot() -> const Fs::path&
    {
        return ShippedStdRoot();
    }
    // Logged is_regular_file / equivalent (they throw on failure, like the
    // unlogged calls did). An open editor document counts as a regular file even
    // before it is saved.
    auto EntryFile(const Fs::path& path) -> bool;
    auto EquivalentFiles(const Fs::path& a, const Fs::path& b) -> bool;
    // Filesystem probes on import-derived paths never throw: a name the host
    // cannot represent (too long, invalid) is a diagnosis at the import, not an
    // internal compiler error.
    static void RecordUnusable(Unit& unit, const Import& import, const std::error_code& error);
    static auto DiskStamp(const Fs::path& path) -> std::optional<SourceOrigin::DiskStamp>;
    // SO.1 (D-B3): on case-insensitive systems (Windows, macOS by default)
    // `std/time/Duration.agni` exists when `std/time/duration.agni` does, so the
    // symbol import `std::time::Duration` would pick the leaf module file. A
    // module file counts only when its name matches exactly. PF1.d (P-010): every
    // OS runs the check; Linux mounts can fold case too (WSL DrvFs `/mnt/c`, ext4
    // casefold, FAT / exFAT, SMB). It runs only after a probe hit, so misses cost
    // nothing. A parent the process can traverse but not list (Linux `--x` dir)
    // keeps the probe hit: the case check needs the listing, and refusing a file
    // the OS just opened by name would break imports that worked before the check
    // ran on every OS. P2 b2: one listing per directory per load (a package
    // directory of n modules was listed n times); the tree is read once per
    // build, like every other probe here.
    struct Listing
    {
        std::set<Fs::path> m_Names;
        bool m_Failed = false;
    };
    std::map<Fs::path, Listing> m_Listings;
    auto ExactCase(const Fs::path& path) -> bool;
    // Exists + exact case; an unusable path leaves `error` set (nothing logged
    // then).
    auto ProbePath(const Fs::path& path, std::error_code& error) -> bool;
    [[nodiscard]]
    auto Probe(Unit& unit, const Import& import, const Fs::path& path, bool& found) -> bool;
    [[nodiscard]]
    auto Available(Unit& unit, const Import& import, const Request& requested, bool& available) -> bool;
    // ModuleLoader::LoadUnit's file part (shared with the Agni load walk's host, D-P3.60):
    // `path` must be a regular file whose canonical form (written back to `path`)
    // lies within `allowed_root`; it is read within the source size limit,
    // validated, lexed, parsed and target-selected into a new unit
    // (`dependency`). Anything else is the failure it reports (Unusable leaves
    // `error` set). A diagnostic in the loaded file returns kStopped.
    enum class Opened
    {
        Ok,
        Missing,
        Unusable,
        Outside,
        TooLarge,
        NotRegular,
        Unreadable,
        Stopped
    };
    auto OpenUnit(Fs::path& path, const Fs::path& allowedRoot, bool shippedStd, const std::string& packageId,
                  size_t& dependency, std::error_code& error) -> Opened;
    [[nodiscard]]
    auto LoadUnit(Unit& unit, const Import& import, const Request& requested, size_t& dependency) -> bool;
    [[nodiscard]]
    auto ResolveSymbol(Unit& unit, const Import& import, size_t dependency, const std::string& name,
                       Unit::ImportedSymbol& out) -> bool;
    // One module being visited: the names it introduced so far and its next
    // import. The map is boxed so moving a frame (stack growth) cannot throw.
    using Introduced = std::map<std::string, std::pair<Span, std::string>>;
    struct Frame
    {
        size_t m_Index;
        std::unique_ptr<Introduced> m_Introduced;
        size_t m_Next = 0;
    };
    auto EnterUnit(size_t index) -> Frame;
    auto BuildRequestIfValid(const std::string& pkgId, const std::string& name, Request& result) -> bool;

    auto PeekExportSummary(const Request& req, bool allowPackageEntry = false) -> const ExportSummary*;

    void RecordBypassedHop(Unit& importer, const Fs::path& canonPath, std::string sourceBytes) const;

    auto ResolveExportRoute(Unit& importer, const Request& startReq, const std::string& startSym, Request& outReq,
                            std::string& outSym) -> bool;

    // Depth-first over the import graph with an explicit stack, not native
    // recursion: an import chain may be as long as the program, so its length is
    // not limited. One import of `unit`: resolve, load and record it, then queue
    // the dependency's visit. Returns true when the import must be retried once
    // the dependency's visit completes (a symbol the dependency only re-exports
    // through `pub import`, R5.3d).
    [[nodiscard]]
    auto Follow(Unit& unit, const Import& import, Introduced& introduced, std::vector<Frame>& stack, bool& deferred)
        -> bool;
    // A failed import leaves only its diagnostic (D201): the unit it loaded and
    // the names resolving to it go, so later imports of that module load it
    // afresh. An import that failed on a conflicting name never set it: the
    // earlier import keeps it (D223 first stays).
    void Forget(Unit& unit, const Import& import, size_t loaded, bool aliasTaken);
    [[nodiscard]]
    auto VisitImports(size_t rootIndex) -> LoadOutcome;

public:
    ModuleLoader(Source& entry, const Fs::path& root, const SourcePlan* plan, const BuildConfig& build,
                 const ModuleReuse& callbacks, LoadObserver& reports, SnapshotProvider& session,
                 const DiscoveryInputs& inputs);
    [[nodiscard]]
    auto Init(Module module, std::string_view labelOverride) -> bool;

private:
    // The path panics print for `unit`: relative to its module root with `/`
    // separators, so a binary does not embed the build machine's directories.
    // Units of another package are
    // `<package label>/<path>` (name, name@version or identity). A source outside
    // its root (a package entry file) keeps its name.
    auto WeaklyCanonicalPath(const Fs::path& path, std::error_code& error) -> Fs::path;
    auto RuntimePath(const Unit& unit) -> std::string;
    // Every unit's diagnostics, once, in report order (D202). Loaded units start
    // empty.
    void MergeDiagnostics(size_t entryStart);
    // D779 hint: an open file of an unloaded sealed-method module answers before
    // the disk file (no load). Captured on every exit, a partial load (Stop)
    // included.
    void CaptureStdOverlays();

public:
    // `partial`: return what loaded even after errors (LoadProgramPartial).
    [[nodiscard]]
    auto TryRun(Program& out) -> LoadOutcome;
};

} // namespace Agni::ModulesInternal
