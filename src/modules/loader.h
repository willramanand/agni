#ifndef AGNI_SRC_MODULES_LOADER_H_
#define AGNI_SRC_MODULES_LOADER_H_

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

#include "base/file_metadata.h"
#include "base/string_hash.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/module.h"
#include "model/program.h"
#include "model/unit.h"
#include "modules/candidate.h"
#include "modules/discovery.h"
#include "modules/load_observer.h"
#include "modules/snapshot_provider.h"
#include "modules/source_provider.h"
#include "platform/files.h"
#include "source/body_skips.h"
#include "source/filesystem_probe.h"
#include "source/input_probe.h"
#include "source/package_plan.h"
#include "source/shipped_std.h"
#include "source/source_file.h"
#include "source/source_origin.h"
#include "source/span.h"
#include "target.hpp"

namespace crux::modules_internal {
namespace fs = std::filesystem;
// One request owns its walk state and filesystem answers. Only fetches of
// independent candidates run in parallel. Keep, admission, and publication
// execute on the caller in import order.
class ModuleLoader final {
  static std::string ImportSpelling(const std::string& path);
  Source& entry_;
  fs::path root_;
  Program program_;
  const SourcePlan* source_plan_;
  std::map<std::string, size_t> names_;
  std::set<size_t> active_, complete_;
  const ModuleReuse& reuse_;
  LoadObserver& observer_;
  const SourceProvider* sources_ = nullptr;
  // P2 b4 slice 2: bodies an import's module summary lets the loader leave
  // unlexed.
  const BodySkips* body_skips_ = nullptr;
  SnapshotProvider& snapshots_;
  std::string root_pkg_label_override_;
  bool decl_only_std_ = false;
  // Lexes + parses an imported file, its summarized bodies left lazy when it
  // can; any surprise there (a diagnostic, an unconsumed skip) falls back to
  // the full parse. Touches only `source` and `module` (and body_skips' locked
  // key cache): the prefetch workers run it in parallel.
  void LexAndParse(Source& source, Module& module,
                   std::vector<Span>* used_skips = nullptr,
                   bool decl_only = false) const;
  // LoadProgramPartial (D245): an import that stops in the module it loads (a
  // syntax error there, an error reported in that unit) is dropped like any
  // failed import, not fatal.
  bool partial_ = false;
  // P2 b3 (D-P2.40): parallel load. Before the import walk, waves of frontend
  // worker threads read, validate, lex and parse every file the imports may
  // name (paths guessed without probing or logging), and answer the walk's
  // filesystem probes for those paths. The walk stays serial and unchanged:
  // where it resolved a path a worker already answered it takes that answer (or
  // that parse) instead of asking the filesystem (or parsing) itself, so the
  // diagnostics, the inputs log and the unit order are exactly the serial
  // load's. A guess the walk never resolves is dropped unused. Overlays (LSP)
  // and partial loads stay serial.
  struct Fetched {
    ModuleCandidate candidate;
    std::error_code exists_error, regular_error, canonical_error, weak_error;
    bool exists = false, regular = false, parsed = false, stopped = false;
    bool answered =
        false;  // Fetch() returned: a task that threw or never ran stays false
    fs::path canonical, weak;
    std::optional<bool>
        entry_equivalent;  // canonical vs the package's entry file
    std::optional<FileStatMeta> read_stat;
    std::unique_ptr<Source> source;
    Module module;
    bool from_snapshot = false;
    bool snapshot_stale = false;
    std::vector<Span> inactive_spans;
    ModuleLinks fixups;
  };
  template <typename T>
  struct Answer {
    T value{};
    std::error_code error;
  };
  std::map<fs::path, Answer<bool>> exists_memo_, regular_memo_;
  std::map<fs::path, Answer<fs::path>> canonical_memo_, weak_memo_;
  std::map<std::pair<fs::path, fs::path>, bool> equivalent_memo_;
  struct Parsed {
    std::unique_ptr<Source> source;
    Module module;
    std::optional<FileStatMeta> read_stat;
    bool stopped =
        false;  // validate / lex / parse threw Stop (diagnostics in source)
    bool from_snapshot = false;
    std::vector<Span> inactive_spans;
    ModuleLinks fixups;
    bool target_selected = false;
    std::string selected_package;
  };
  // NOLINTNEXTLINE(bugprone-exception-escape): map move allocates on MSVC
  struct ExportSummary {
    bool usable = false;
    std::string package_id;
    std::string module_name;
    fs::path canonical_path;
    std::string hop_source_bytes;
    ModuleExportHop hop_meta;
    bool has_hop_meta = false;
    std::unordered_set<std::string> own_decls;
    std::unordered_set<std::string> pkg_only_decls;
    std::unordered_map<std::string, std::string> pub_reexports;
    std::unordered_set<std::string> non_pub_imports;
  };
  std::map<std::string, Parsed>
      prefetched_;  // by canonical path, until the walk takes it
  StringUnorderedMap<ExportSummary> export_summary_cache_;
  DiscoveredRoutes discovered_export_routes_;
  std::map<std::string, FileIdentity>
      entry_identities_;  // package id -> its entry file's
  std::map<std::string, FileStatMeta>
      entry_stats_;  // package id -> its entry file's stat
  // The paths ResolveRequest() + LoadUnit() may resolve `name` to from a unit
  // of `package` (local file, dependency file or entry, std file); extra
  // guesses only cost a probe.
  void GuessCandidates(const std::string& package, const std::string& name,
                       std::vector<ModuleCandidate>& out) const;
  void GuessImports(const Module& module, const std::string& package,
                    std::vector<ModuleCandidate>& out) const;
  // One guess, on a worker: only `fetched` and the file's own Source / Module
  // are written. The filesystem calls serialize on Windows (4 threads ran a 1M
  // wave as fast as 32), so each answer costs one call where it can: one status
  // for exists + regular, the canonical path's weakly_canonical is itself
  // (canonical is idempotent), the entry's identity is read once.
  void Fetch(Fetched& fetched) const;
  // Main thread, after a wave: the answers into the memos, the parses into
  // `prefetched`.
  void KeepFetched(Fetched& fetched);
  void ReleaseSource(const Source& source) const {
    if (body_skips_) {
      body_skips_->ForgetSource(source);
    }
  }
  void Prefetch();
  std::optional<Parsed> TakePrefetched(const fs::path& path) {
    const auto found = prefetched_.find(path.string());
    if (found == prefetched_.end()) {
      return std::nullopt;
    }
    Parsed parsed = std::move(found->second);
    prefetched_.erase(found);
    return parsed;
  }
  // The walk's filesystem questions, answered from the memos the prefetch
  // filled.
  bool ExistsOf(const fs::path& path, std::error_code& error) {
    if (const auto found = exists_memo_.find(path);
        found != exists_memo_.end()) {
      error = found->second.error;
      return found->second.value;
    }
    return fs::exists(path, error);
  }
  bool RegularOf(const fs::path& path, std::error_code& error) {
    if (const auto found = regular_memo_.find(path);
        found != regular_memo_.end()) {
      error = found->second.error;
      return found->second.value;
    }
    return fs::is_regular_file(path, error);
  }
  bool EquivalentOf(const fs::path& a, const fs::path& b) {
    if (const auto found = equivalent_memo_.find({a, b});
        found != equivalent_memo_.end()) {
      return found->second;
    }
    return fs::equivalent(a, b);  // throws, like before, on failure
  }
  fs::path CanonicalOf(const fs::path& path, std::error_code& error) {
    if (const auto found = canonical_memo_.find(path);
        found != canonical_memo_.end()) {
      error = found->second.error;
      return found->second.value;
    }
    return fs::canonical(path, error);
  }

 public:
  ~ModuleLoader();
  ModuleLoader(const ModuleLoader&) = delete;
  ModuleLoader& operator=(const ModuleLoader&) = delete;
  ModuleLoader(ModuleLoader&&) = delete;
  ModuleLoader& operator=(ModuleLoader&&) = delete;

 private:
  // Open editor documents take precedence over disk; without a provider only
  // disk is used.
  const std::string* Overlay(const fs::path& path) const {
    return sources_ ? sources_->Text(path) : nullptr;
  }
  // L4 (D642, D-C231): the root a unit's `@build::embed` paths must stay
  // inside: its package's root in a project build, the shipped std root for
  // std, else the module root.
  fs::path EmbedRoot(const Unit& unit) const;
  // A Windows device name (`CON`, `nul.txt`, `COM1`, `LPT¹`, `CONIN$`): opens
  // the device, not a file, in any directory. Refused on every host so a
  // package means the same everywhere.
  static bool DeviceName(std::string_view component);
  // L4: reads every `@build::embed` file of `unit` into its literal (each
  // failure is its own diagnostic). Trust boundary: the written path is
  // untrusted package input. It must be a relative `/` path of plain components
  // (no root, drive, stream or device name); `..` is allowed (`../assets/x`
  // from src/) because the canonical form (every `..`, symlink, junction and
  // reparse point resolved) must lie inside embed_root, which catches every
  // escape; it must be a regular file within embed_size_limit; embed_text
  // checks UTF-8.
  void ResolveEmbeds(Unit& unit);
  static void ValidateEmbedPath(Source& source, const std::string& spelled,
                                const std::string& written, Span span);
  void EmbedFile(Unit& unit, Expr& e);
  void EmbedDir(Unit& unit, Expr& e);
  struct Request {
    std::string package_id, logical_name, key;
    fs::path module_root, path, allowed_root;
    bool package_entry = false;
    bool shipped_std = false;
  };
  Request ResolveRequest(Unit& unit, const Import& import,
                         const std::string& name);
  // A shipped std file checked as the root unit (`agni check stdlib/std/...`,
  // an editor open on stdlib/) has the std privileges its imported copy has
  // (D556 primitive retypes). The canonical path decides, so a user file that
  // only declares `module std.x` gets none; canonicalizing resolves symlinks
  // and, on Windows, the real case of every existing component. The logged
  // probe puts the answer in the inputs log, so a retargeted link or junction
  // invalidates a reused analysis instead of keeping a stale privilege
  // decision.
  bool ShippedStdEntry(const std::string& name);
  static const fs::path& StdRoot() { return shipped_std_root(); }
  // Logged is_regular_file / equivalent (they throw on failure, like the
  // unlogged calls did). An open editor document counts as a regular file even
  // before it is saved.
  bool EntryFile(const fs::path& path);
  bool EquivalentFiles(const fs::path& a, const fs::path& b);
  // Filesystem probes on import-derived paths never throw: a name the host
  // cannot represent (too long, invalid) is a diagnosis at the import, not an
  // internal compiler error.
  [[noreturn]] static void Unusable(Unit& unit, const Import& import,
                                    const std::error_code& error);
  // P1c 15 (D42): every filesystem answer the program depends on goes to
  // Program::inputs_log, negative ones included, so the no-op fast path can
  // replay it.
  void RecordProbe(InputProbe::Kind kind, const fs::path& path,
                   std::string result, const fs::path& other = {}) {
    program_.inputs_log.push_back(
        {kind, ProbePathBytes(path),
         other.empty() ? std::string() : ProbePathBytes(other),
         std::move(result)});
  }
  void RecordProbe(InputProbe::Kind kind, const fs::path& path, bool result,
                   const fs::path& other = {}) {
    RecordProbe(kind, path, std::string(result ? "1" : "0"), other);
  }
  static std::optional<SourceOrigin::DiskStamp> DiskStamp(const fs::path& path);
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
  struct Listing {
    std::set<fs::path> names;
    bool failed = false;
  };
  std::map<fs::path, Listing> listings_;
  bool ExactCase(const fs::path& path);
  // Exists + exact case; an unusable path leaves `error` set (nothing logged
  // then).
  bool ProbePath(const fs::path& path, std::error_code& error);
  bool Probe(Unit& unit, const Import& import, const fs::path& path);
  bool Available(Unit& unit, const Import& import, const Request& requested);
  // ModuleLoader::LoadUnit's file part (shared with the Agni load walk's host, D-P3.60):
  // `path` must be a regular file whose canonical form (written back to `path`)
  // lies within `allowed_root`; it is read within the source size limit,
  // validated, lexed, parsed and target-selected into a new unit
  // (`dependency`). Anything else is the failure it reports (Unusable leaves
  // `error` set). A diagnostic in the loaded file is a Stop; a read failure
  // other than the size or file kind throws runtime_error.
  enum class Opened {
    kOk,
    kMissing,
    kUnusable,
    kOutside,
    kTooLarge,
    kNotRegular
  };
  Opened OpenUnit(fs::path& path, const fs::path& allowed_root,
                  bool shipped_std, const std::string& package_id,
                  size_t& dependency, std::error_code& error);
  size_t LoadUnit(Unit& unit, const Import& import, const Request& requested);
  Unit::ImportedSymbol ResolveSymbol(Unit& unit, const Import& import,
                                     size_t dependency,
                                     const std::string& name);
  // One module being visited: the names it introduced so far and its next
  // import. The map is boxed so moving a frame (stack growth) cannot throw.
  using Introduced = std::map<std::string, std::pair<Span, std::string>>;
  struct Frame {
    size_t index;
    std::unique_ptr<Introduced> introduced;
    size_t next = 0;
  };
  Frame EnterUnit(size_t index);
  bool BuildRequestIfValid(const std::string& pkg_id, const std::string& name,
                           Request& result);

  const ExportSummary* PeekExportSummary(const Request& req);

  void RecordBypassedHop(Unit& importer, const fs::path& canon_path,
                         std::string source_bytes) const;

  bool ResolveExportRoute(Unit& importer, const Request& start_req,
                          const std::string& start_sym, Request& out_req,
                          std::string& out_sym);

  // Depth-first over the import graph with an explicit stack, not native
  // recursion: an import chain may be as long as the program, so its length is
  // not limited. One import of `unit`: resolve, load and record it, then queue
  // the dependency's visit. Returns true when the import must be retried once
  // the dependency's visit completes (a symbol the dependency only re-exports
  // through `pub import`, R5.3d).
  bool Follow(Unit& unit, const Import& import, Introduced& introduced,
              std::vector<Frame>& stack);
  // A failed import leaves only its diagnostic (D201): the unit it loaded and
  // the names resolving to it go, so later imports of that module load it
  // afresh. An import that failed on a conflicting name never set it: the
  // earlier import keeps it (D223 first stays).
  void Forget(Unit& unit, const Import& import, size_t loaded,
              bool alias_taken);
  void VisitImports(size_t root_index);

 public:
  void SkipBodies(const BodySkips* skips) { body_skips_ = skips; }
  void SetDeclOnlyStd(bool enabled) { decl_only_std_ = enabled; }
  void PrepareSnapshots(std::string_view label_override) {
    snapshots_.Start();
    root_pkg_label_override_ = std::string(label_override);
  }
  ModuleLoader(Source& entry, Module module, const fs::path& root,
               const SourcePlan* plan, const BuildConfig& build,
               const ModuleReuse& callbacks, LoadObserver& reports,
               SnapshotProvider& session, const SourceProvider* provider);

 private:
  // The path panics print for `unit`: relative to its module root with `/`
  // separators, so a binary does not embed the build machine's directories.
  // Units of another package are
  // `<package label>/<path>` (name, name@version or identity). A source outside
  // its root (a package entry file) keeps its name.
  fs::path WeaklyCanonicalPath(const fs::path& path, std::error_code& error);
  std::string RuntimePath(const Unit& unit);
  // Every unit's diagnostics, once, in report order (D202). Loaded units start
  // empty.
  void MergeDiagnostics(size_t entry_start);
  // D779 hint: an open file of an unloaded sealed-method module answers before
  // the disk file (no load). Captured on every exit, a partial load (Stop)
  // included.
  void CaptureStdOverlays();

 public:
  // `partial`: return what loaded even after errors (LoadProgramPartial).
  Program Run(bool keep_partial = false);
};

}  // namespace crux::modules_internal

#endif  // AGNI_SRC_MODULES_LOADER_H_
