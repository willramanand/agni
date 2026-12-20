// Documents and analysis: the store, overlays, project context and
// the document-sync notifications.
#include "lsp/documents.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "analysis/module_admission.h"
#include "analysis/recheck.h"
#include "analysis/resolution.h"
#include "analysis/resolution_index.h"
#include "analysis_session.hpp"
#include "async_checks.hpp"
#include "base/cancellation.h"
#include "borrow/check.h"
#include "diagnostics/diagnostic.h"
#include "diagnostics/stop.h"
#include "doc/check.h"
#include "lint/lint.h"
#include "lint_policy.hpp"
#include "lsp/bounds.h"
#include "lsp/internal/project_context.h"
#include "lsp/positions.h"
#include "lsp/project_navigation.h"
#include "lsp/protocol.h"
#include "lsp/server.h"
#include "lsp/transport.h"
#include "lsp/worker.h"
#include "model/display.h"
#include "model/type.h"
#include "modules/load.h"
#include "platform/environment.h"
#include "protocol/json.h"
#include "sema/check_program.h"
#include "source/package_spelling.h"
#include "source/span.h"
#include "support/generated_source_tree.h"
#include "support/tool_name.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "syntax/selection.h"
#include "target.hpp"

namespace crux::lsp {
namespace {
// Test-only hold (history.md#lsp): AGNI_INTERNAL_ANALYSIS_STALL="<file
// name>:<ms>[:<poll>]" keeps the analysis of that document running for at least
// <ms> (it still stops at once on cancellation), so the cancellation tests need
// no build-speed-dependent fixture. Without <poll> the hold is at the start of
// every analysis; with it, once per process at the <poll>th cancellation poll
// of the first root recheck after the new root is installed (1 = its first
// declaration), which puts a cancel inside a recheck. AGNI_INTERNAL_PROBE_STALL
// uses the same forms for probes, including prewarms. Its optional poll applies
// only to the first probe recheck. Unset in normal use.
struct StallSpec {
  long millis = 0;
  long poll = 0;  // 0: at the start
};
std::optional<StallSpec> ReadStallSpec(const fs::path& path, bool probing) {
  static const std::string kAnalysis =
      EnvironmentValue("AGNI_INTERNAL_ANALYSIS_STALL").value_or(std::string());
  static const std::string kProbe =
      EnvironmentValue("AGNI_INTERNAL_PROBE_STALL").value_or(std::string());
  const std::string& spec = probing ? kProbe : kAnalysis;
  const auto first = spec.find(':');
  const auto last = spec.rfind(':');
  if (last == std::string::npos ||
      spec.substr(0, first) != path.filename().string()) {
    return std::nullopt;
  }
  StallSpec found;
  found.millis = std::clamp(std::strtol(spec.c_str() + first + 1, nullptr, 10),
                            0L, 60000L);
  if (last != first) {
    found.poll =
        std::max(1L, std::strtol(spec.c_str() + last + 1, nullptr, 10));
  }
  return found;
}
std::atomic<int64_t> holds_begun{0};
void HoldFor(long millis) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(millis);
  while (std::chrono::steady_clock::now() < deadline) {
    PollCancellation();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}
// The plan of `graph` with `owner` as the entry package whose entry is `entry`.
}  // namespace
void StallForTests(const fs::path& path, bool probing) {
  if (const auto spec = ReadStallSpec(path, probing); spec && spec->poll == 0) {
    HoldFor(spec->millis);
  }
}
namespace {
// The hold inside a recheck: installs the poll observer that holds once (see
// above).
std::function<void()> RecheckHold(const fs::path& path, bool probing) {
  static std::atomic<bool> used{false}, probe_used{false};
  const auto spec = ReadStallSpec(path, probing);
  if (!spec || spec->poll == 0 ||
      (probing ? probe_used : used).exchange(true)) {
    return nullptr;
  }
  return [millis = spec->millis, at = spec->poll, seen = 0L]() mutable {
    if (++seen == at) {
      holds_begun.fetch_add(1, std::memory_order_relaxed);
      HoldFor(millis);
    }
  };
}
}  // namespace
int64_t AnalysisHolds() { return holds_begun.load(std::memory_order_relaxed); }
namespace {
std::vector<std::string> OverlayKeys(const Overlays& overlays) {
  std::vector<std::string> keys;
  keys.reserve(overlays.texts_.size());
  for (const auto& [key, text] : overlays.texts_) {
    (void)text;
    keys.push_back(key);
  }
  return keys;
}
std::string PathBytes(const fs::path& path) {
  const auto text = path.generic_u8string();
  return {text.begin(), text.end()};
}
// What the loader reads from a project context besides the files (D241): the
// module root and every plan field. Length-prefixed, so no two contexts
// serialize alike.
std::string ProjectIdentity(const ProjectContext& context) {
  std::string out;
  const auto add = [&](const std::string& field) {
    out += std::to_string(field.size());
    out += ':';
    out += field;
  };
  add(PathBytes(context.root));
  if (const auto* plan = context.plan.get()) {
    add(plan->entry_package);
    add(plan->identity);
    for (const auto& [id, package] : plan->packages) {
      add(id);
      add(PathBytes(package.root));
      add(PathBytes(package.source_root));
      add(PathBytes(package.entry));
      add(package.name);
      add(package.version);
      add(package.label);
      for (const auto& [name, dependency] : package.dependencies) {
        add(name);
        add(dependency);
      }
      add("");
    }
  }
  return out;
}
enum class Recheck { kRefused, kRerun, kComplete, kStopped };
// The root recheck (D241): when the rules allow, `base`'s program takes the new
// root `module` in place of its units[0] and checks only that unit. Refused:
// nothing changed, the full analysis runs on (reason in result.fallback).
// Rerun: the program changed but the result may differ from a full analysis's,
// which must run from scratch (reason in `rerun`).
Recheck Recheck(Analysis& result, Analysis& base, Module& module,
                const ProjectContext& context, const BuildConfig& build,
                const SourceProvider& overlays, bool syntax_failed,
                bool trust_disk, std::string& rerun) {
  const auto& target = *build.target;
  auto& source = *result.source;
  const auto refuse = [&](std::string reason) {
    result.fallback = std::move(reason);
    return Recheck::kRefused;
  };
  if (!base.reusable || !base.program || base.program->units.empty()) {
    return refuse("not reusable");
  }
  auto& program = *base.program;
  if (base.target != target.name || program.target != &target ||
      program.build.test_build != build.test_build) {
    return refuse("target");
  }
  // L4: only the loader reads `@build::embed` files (package-root check, input
  // record).
  if (!module.embeds.empty()) {
    return refuse("embed");
  }
  if (base.project != result.project) {
    return refuse("project");
  }
  if (auto why = base_blocker(program, base.origins, overlays, trust_disk);
      !why.empty()) {
    return refuse(std::move(why));
  }
  if (auto why =
          root_blocker(program, module, context.plan.get(), source.text.size());
      !why.empty()) {
    return refuse(std::move(why));
  }
  // Committed: the base's program changes from here. A cancelled recheck leaves
  // it reusable (forget_root_checking runs again first); anything else retires
  // it. Until the program is taken, its root points back at the base's own text
  // and index. A probe's references moved from the base go back with it (the
  // next recheck reads only the other units' ones).
  struct Hold {
    Analysis& base;
    Analysis& result;
    bool taken = false, moved = false;
    std::vector<SymbolReference>
        root_references{};  // the root's, erased from the base's list
    ~Hold() {
      if (!taken) {
        try {
          Restore();
        } catch (...) {
          base.reusable =
              false;  // allocation failed mid-restore: the base list is partial
        }
      }
    }
    void Restore() {
      base.program->units[0]->source = base.source.get();
      base.program->resolutions = &base.index;
      if (moved) {
        // The other units' links move back with the root's own: the base stays
        // reusable, so its list must be complete again (index.references
        // invariant).
        const std::string root = result.source->path;
        base.index.references = std::move(result.index.references);
        std::erase_if(base.index.references,
                      [&](const SymbolReference& reference) {
                        return reference.file == root;
                      });
        base.index.references.insert(
            base.index.references.end(),
            std::make_move_iterator(root_references.begin()),
            std::make_move_iterator(root_references.end()));
      }
    }
  } hold{base, result};
  base.reusable = false;
  const auto again = [&](std::string reason) {
    rerun = std::move(reason);
    return Recheck::kRerun;
  };
  bool stopped = false, needs_full = false;
  try {
    forget_root_checking(program);
    std::vector<Span> inactive;
    prepare_root(source, module, context.plan.get(), build, inactive);
    install_root(program, source, std::move(module), std::move(inactive));
    RefuseStdOnly(*program.units[0]);
    program.resolutions = &result.index;
    // The other units' links. A probe's base is the probe's alone (job_for), so
    // its references are moved, not copied (D272).
    if (result.index.probing) {
      hold.moved = true;
      result.index.references = std::move(base.index.references);
      const auto split = std::stable_partition(
          result.index.references.begin(), result.index.references.end(),
          [&](const SymbolReference& reference) {
            return reference.file != source.path;
          });
      hold.root_references.assign(
          std::make_move_iterator(split),
          std::make_move_iterator(result.index.references.end()));
      result.index.references.erase(split, result.index.references.end());
    } else {
      for (const auto& reference : base.index.references) {
        if (reference.file != source.path) {
          result.index.references.push_back(reference);
        }
      }
    }
    std::optional<PollObserver> hold_observer;  // test hold inside the recheck
    if (auto observer = RecheckHold(source.path, result.index.probing)) {
      hold_observer.emplace(std::move(observer));
    }
    try {
      recheck_root(program, false, needs_full);
      if (syntax_failed) {
        throw Stop{};  // an incomplete file is never borrow-checked (D227)
      }
      if (!result.index.probing) {  // probes skip the borrow check (D259)
        uint64_t borrow_work = 0;
        check_borrows(program, borrow_work, true, &result.facts);
        check_editor_suspensions(program);
      }
    } catch (const Stop&) {
      stopped = true;
    }
  } catch (const AnalysisCancelled&) {
    base.reusable = true;
    throw;
  } catch (const Stop&) {
    return again("stopped");
  } catch (const std::exception& error) {
    // One counter key for every exception (agni/stats `fallbacks`); the text
    // goes to the log.
    const auto cli = tool_name;
    std::fprintf(stderr, "%.*s lsp: root recheck threw, rerunning full: %s\n",
                 static_cast<int>(cli.size()), cli.data(), error.what());
    return again("error");
  }
  if (needs_full) {
    return again("shape");  // D242
  }
  for (size_t i = 1; i < program.units.size(); ++i) {
    if (!program.units[i]->source->diagnostics.empty()) {
      return again("import diagnostics");
    }
  }
  // D243: a budget the recheck hit may be one the full check would not have.
  if (std::any_of(source.diagnostics.begin(), source.diagnostics.end(),
                  [](const Diagnostic& diagnostic) {
                    return diagnostic.code == "E0002";
                  })) {
    return again("budget");
  }
  hold.taken = true;
  result.program = std::move(base.program);
  base.program.reset();
  result.inputs = base.inputs;
  result.depends_on_everything = false;
  result.origins = std::move(base.origins);
  result.incremental = true;
  result.units_checked = 1;
  return stopped ? Recheck::kStopped : Recheck::kComplete;
}
std::shared_ptr<Analysis> AnalyzeOnce(
    const fs::path& path, const std::string& text, int64_t version,
    const SourceProvider& overlays, const TargetDescription& target,
    bool probing, Analysis* base, std::optional<size_t> focus, bool trust_disk,
    bool test_build, std::string& rerun) {
  BuildConfig build{&target};
  build.test_build = test_build;
  auto result = std::make_shared<Analysis>();
  result->version = version;
  result->target = target.name;
  result->index.probing =
      probing;  // a probe recheck records into this index too (D256)
  try {
    result->source = std::make_unique<Source>(Source{path.string(), text, {}});
  } catch (const std::exception& error) {
    // The narrow path form can be unrepresentable (Windows code page); report,
    // never crash.
    result->source = std::make_unique<Source>(Source{"<document>", text, {}});
    result->source->diagnostics.push_back(
        {"E9000",
         std::string("cannot analyze this document path: ") + error.what(),
         {0, 0},
         std::nullopt});
    return result;
  }
  auto& source = *result->source;
  std::optional<PackageSpellingScope>
      spelling;  // bound for the checker's detail strings
  try {
    source.validate();
    auto tokens = Lex(source);
    auto module = Parse(source, tokens, {.layout = &result->layout});
    for (const auto& import : module.imports) {
      result->imports.emplace_back(import.path, import.span);
      result->import_aliases[import.alias] = import.path;
    }
    // Recovered syntax errors: what parsed still loads and type-checks, so
    // hover and definition keep working while one function is mid-edit (D227).
    const bool syntax_failed = !source.diagnostics.empty();
    result->syntax_failed = syntax_failed;
    auto context = ResolveProjectContext(path);
    result->context_note = std::move(context.note);
    result->outside_roots = context.outside_roots;
    result->project = ProjectIdentity(context);
    result->navigation = std::move(context.navigation);
    if (context.plan) {
      result->spellings = BuildPackageSpellings(*context.plan);
    }
    spelling.emplace(result->spellings);
    // Selecting here keeps inactive ranges even when loading later stops.
    SelectTarget(source, module, build, result->inactive);
    // D270: a probe recheck checks only the root body holding the cursor; a
    // full probe checks every body (it is the reference a recheck must match).
    // Tests turn the body scope off to compare a scoped recheck with an
    // unscoped one.
    static const bool kAllBodies =
        EnvironmentValue("AGNI_INTERNAL_PROBE_ALL_BODIES").value_or("") == "1";
    if (base && probing && !kAllBodies) {
      result->index.probe_focus = focus;
    }
    const auto outcome =
        base ? Recheck(*result, *base, module, context, build, overlays,
                       syntax_failed, trust_disk, rerun)
             : Recheck::kRefused;
    if (outcome == Recheck::kRerun) {
      return nullptr;
    }
    if (outcome != Recheck::kRefused) {
      result->complete = outcome == Recheck::kComplete;
    } else {
      result->index.probe_focus.reset();
      result->index.probe_bodies_skipped = 0;
      result->program.emplace(load_program(source, std::move(module),
                                           context.root, context.plan.get(),
                                           build, overlays));
      auto& program = *result->program;
      result->depends_on_everything = false;
      for (const auto& unit : program.units) {
        result->inputs.insert(PathKey(unit->source->path));
      }
      result->units_checked = program.units.size();
      result->origins =
          unit_origins(program, overlays);  // right after the reads
      program.resolutions = &result->index;
      check(program, false);
      if (syntax_failed) {
        throw Stop{};  // an incomplete file is never borrow-checked (D227)
      }
      if (!probing) {              // probes skip the borrow check (D259)
        uint64_t borrow_work = 0;  // the editor reports no timings
        check_borrows(program, borrow_work, false, &result->facts);
        check_editor_suspensions(program);
      }
      result->complete = true;
    }
    // D347: the open file's doc checks (`agni check --doc-check`) as warnings,
    // once the program checked clean; W0700 (missing docs) stays a CI lint, not
    // an as-you-type one.
    if (!probing && result->complete && source.diagnostics.empty() &&
        result->program) {
      // D-C219: lints of the open file (W0920 counting `for`, with a quick
      // fix).
      try {
        for (auto& d : lint_with_policy(*result->program, &source, false,
                                        context.plan.get(),
                                        project::kGeneratedSourceTree)) {
          source.warnings.push_back(std::move(d));
        }
      } catch (const std::runtime_error& error) {
        result->complete = false;
        source.diagnostics.push_back(
            {"E0005",
             "lint policy unavailable, results incomplete: " +
                 std::string(error.what()),
             {0, 0},
             std::nullopt});
      }
      for (auto& d : doc::CheckDocs(*result->program, {}, &source)) {
        if (d.code != "W0700") {
          source.warnings.push_back(std::move(d));
        }
      }
    }
  } catch (const Stop&) {
    result->complete =
        false;  // first error already recorded in source.diagnostics
  } catch (const AnalysisCancelled&) {
    throw;  // superseded (D212): the worker drops it
  } catch (const std::exception& error) {
    source.diagnostics.push_back({"E9000", error.what(), {0, 0}, std::nullopt});
  }
  if (!probing && result->program && !result->program->units.empty() &&
      result->program->structures) {
    index_declarations(*result->program, 0, result->index);
  }
  // D241: a base needs every phase run over every unit (root errors allowed:
  // checking went on past them) and its imports' origins. A probe's serves only
  // the next probe (D256).
  result->reusable =
      result->program && !result->program->units.empty() &&
      result->program->phases_complete &&
      result->origins.size() + 1 == result->program->units.size();
  return result;
}
}  // namespace
std::shared_ptr<Analysis> Analyze(const fs::path& path, const std::string& text,
                                  int64_t version,
                                  const SourceProvider& overlays,
                                  const TargetDescription& target, bool probing,
                                  const std::shared_ptr<Analysis>& base,
                                  std::optional<size_t> focus, bool trust_disk,
                                  bool test_build) {
  PollCancellation();  // superseded before it started
  StallForTests(path, probing);
  std::string rerun;
  auto result = AnalyzeOnce(path, text, version, overlays, target, probing,
                            base.get(), focus, trust_disk, test_build, rerun);
  if (!result) {
    result = AnalyzeOnce(path, text, version, overlays, target, probing,
                         nullptr, focus, false, test_build, rerun);
    result->fallback = rerun;
  }
  result->interned_type_name_bytes = interned_type_name_bytes();
  return result;
}
Document* Server::find(const Json* params) {
  const auto* document = params ? params->Get("textDocument") : nullptr;
  const auto* uri = document ? document->StringAt("uri") : nullptr;
  if (!uri) {
    return nullptr;
  }
  auto path = UriPath(*uri);
  if (!path) {
    return nullptr;
  }
  auto found = documents_.find(PathKey(*path));
  return found == documents_.end() ? nullptr : &found->second;
}
size_t Server::OpenBytes() const {
  size_t total = 0;
  for (const auto& [key, document] : documents_) {
    (void)key;
    total += document.text.size();
  }
  return total;
}
// A stale document is analyzed again; any job still running for it is
// superseded and stops at its next declaration boundary (D212). An own change
// also preempts a background job of another document, as a request does
// (make_room): that document stays stale and runs again after this one.
void Server::Invalidate(Document& document, bool own_change) {
  WorkspaceChanged();
  document.stale = true;
  document.generation = ++generations_;
  const auto now = std::chrono::steady_clock::now();
  if (own_change) {
    document.urgent = true;
    document.ready_at = now;
  } else if (!document.urgent) {
    document.ready_at = now + kDependentDebounce;
  }
  if (own_change) {
    active_key_ = document.key;
    document.active_tick = ++activity_;
  }
  if (in_flight_ && in_flight_->prewarm) {
    in_flight_->cancel->store(
        true);  // D341: any invalidation outranks a prewarm
    return;
  }
  if (!in_flight_ || in_flight_->probing) {
    return;
  }
  if (in_flight_->key == document.key) {
    in_flight_->cancel->store(true);
  } else if (own_change && in_flight_->background) {
    if (auto found = documents_.find(in_flight_->key);
        found != documents_.end()) {
      found->second.stale = true;
    }
    in_flight_->cancel->store(true);
  }
}
void Server::MarkDependentsStale(const std::string& key, bool disk) {
  if (disk) {
    disk_event_ticket_ = tickets_;
    WorkspaceChanged();  // the file may be indexed without any document
                         // reading it
  }
  for (auto& [other, document] : documents_) {
    if (other == key) {
      continue;
    }
    if (!document.analysis || document.analysis->depends_on_everything ||
        document.analysis->inputs.contains(key)) {
      Invalidate(document, false);
      if (disk) {
        // D241: a same-size write within the stamp's tick (or during the read)
        // is invisible to the base's stamps; the event is not.
        document.base.reset();
        document.probe_base.reset();
      }
    }
  }
}
void Server::ForgetBases() {
  disk_event_ticket_ = tickets_;
  WorkspaceChanged();
  for (auto& [key, document] : documents_) {
    (void)key;
    document.base.reset();
    document.probe_base.reset();
  }
}
void Server::MarkAllStale() {
  WorkspaceChanged();
  for (auto& [key, document] : documents_) {
    (void)key;
    Invalidate(document, false);
  }
}
void Server::Refuse(Document& document, const std::string& reason) {
  document.refused = reason;
  document.text.clear();
  document.TextChanged();
  document.analysis.reset();
  document.base.reset();
  document.probe_base.reset();
  document.symbols.reset();
  Invalidate(document, true);
  ShowMessage(1, document.uri + ": " + reason);
}
// A refused document still shadows its disk file: importers see an empty module
// and the resulting diagnostic is rewritten to name the refusal; open files are
// never read from disk.
void Server::CollectOverlays(Overlays& result) const {
  static const auto kWithheld = std::make_shared<const std::string>();
  for (const auto& [key, document] : documents_) {
    result.texts_.emplace(
        key, document.refused.empty() ? document.SharedText() : kWithheld);
  }
}
const std::string* Server::Refusal(const std::string& file) const {
  auto found = documents_.find(PathKey(file));
  return found == documents_.end() || found->second.refused.empty()
             ? nullptr
             : &found->second.refused;
}
std::optional<Json> Server::ProjectRequest(Document& document,
                                           const Json& params,
                                           NavigationKind kind) {
  auto* analysis = Current(document);
  if (!analysis || !analysis->navigation) {
    return std::nullopt;
  }
  const auto& navigation = *analysis->navigation;
  const NavigationQuery query{
      kind,
      params,
      document.path,
      document.key,
      document.text,
      utf8_,
      document_changes_,
      [&](const std::string& key) -> std::optional<OpenSnapshot> {
        auto open = documents_.find(key);
        if (open == documents_.end()) {
          return std::nullopt;
        }
        const auto& doc = open->second;
        return OpenSnapshot{doc.uri, doc.text, doc.version};
      },
      [&](const std::string& key) { return Editable(key); },
      [&](std::string reason) {
        failure_.emplace(kRequestFailed, std::move(reason));
      }};
  return navigation.request(navigation.index, query);
}
// The document's analysis for its current version, waiting for the worker when
// needed (D212): a request never answers from another version's positions. Null
// for a refused document, or when the analysis failed.
Analysis* Server::Current(Document& document) {
  if (!document.refused.empty()) {
    return nullptr;
  }
  const auto needed = [&] {
    return document.stale || !document.analysis ||
           document.analysis->version != document.version ||
           document.analysis->generation != document.generation;
  };
  if (needed()) {
    if (!RunningFor(document)) {
      MakeRoom(document);
      if (needed()) {
        Submit(document);
      }
    }
    if (in_flight_) {
      Await(in_flight_->ticket);
    }
  }
  if (!document.analysis || document.analysis->version != document.version ||
      document.analysis->generation != document.generation) {
    return nullptr;
  }
  SetPackageSpellings(
      document.analysis->spellings);  // D237: spelled by its own plan
  return document.analysis.get();
}
AnalysisJob Server::JobFor(const Document& document,
                           std::shared_ptr<const std::string> text,
                           bool probing) {
  AnalysisJob job;
  job.ticket = ++tickets_;
  job.path = document.path;
  job.text = std::move(text);
  job.version = document.version;
  CollectOverlays(*job.overlays);
  job.target = target_;
  job.test_build = test_build_;
  job.probing = probing;
  // D241: only an older version's analysis, which no request reads again.
  if (!probing && document.base && document.base->version < document.version) {
    job.base = document.base;
  }
  // D256: probes recheck the previous probe's program, never the edits' base;
  // one a request still holds (an earlier miss kept by completion) is not taken
  // from under it.
  if (probing && document.probe_base && document.probe_base.use_count() == 1) {
    job.base = document.probe_base;
    // D272: no disk event since the base's disk view was checked and the same
    // documents open -> its file-system probes and stamps answer as then. Edits
    // never trust: an external write without a watch event is seen by the next
    // edit's analysis.
    job.trust_disk = job.base->disk_checked > disk_event_ticket_ &&
                     job.base->overlay_keys == OverlayKeys(*job.overlays);
  }
  return job;
}
// Hands the document's current text to the idle worker.
void Server::Submit(Document& document) {
  const bool background = !document.urgent;
  document.stale = false;
  document.urgent = false;
  if (!document.refused.empty()) {
    PublishRefused(document);
    return;
  }
  auto job = JobFor(document, document.SharedText(), false);
  in_flight_ = InFlight{job.ticket, document.key, document.generation,
                        false,      background,   job.cancel};
  ++stats_.analyses_started;
  worker_.Submit(std::move(job));
}
bool Server::RunningFor(const Document& document) const {
  return in_flight_ && !in_flight_->probing &&
         in_flight_->key == document.key &&
         in_flight_->generation == document.generation;
}
// Takes the worker's finished job, if any. A document analysis whose document
// did not change meanwhile is installed and published; superseded and cancelled
// ones are dropped (their documents are stale and run again).
std::optional<AnalysisDone> Server::Collect() {
  auto done = worker_.Take();
  if (!done) {
    return done;
  }
  const auto flight = std::exchange(in_flight_, std::nullopt);
  if (flight && flight->workspace) {
    if (done->cancelled) {
      ++stats_.cancelled_workspace_builds;
    } else if (done->workspace) {
      ++stats_.workspace_builds;
      workspace_backoff_ = std::chrono::milliseconds{0};
      stats_.workspace_programs =
          static_cast<int64_t>(done->workspace->programs);
      stats_.workspace_files =
          static_cast<int64_t>(done->workspace->files.size());
      if (flight->generation == workspace_generation_) {
        workspace_ = done->workspace;
      }
    } else {
      Log("workspace index failed: " + done->error);
      workspace_failed_ = flight->generation;
    }
    return done;
  }
  if (flight && flight->prewarm) {
    // D341: kept as the probe base only for a document that has none yet (a
    // request's probe may have installed one meanwhile) and that no disk event
    // since may have changed.
    auto found = documents_.find(flight->key);
    const auto& analysis = done->analysis;
    if (done->cancelled) {
      ++stats_.prewarms_cancelled;
      if (found != documents_.end()) {
        found->second.prewarmed_version = -1;  // try again when idle
      }
    } else if (analysis && found != documents_.end() &&
               !found->second.probe_base && analysis->reusable &&
               done->ticket > disk_event_ticket_) {
      // D272: its disk view is as of its submission, like a request's probe.
      analysis->disk_checked = done->ticket;
      analysis->overlay_keys = std::move(prewarm_keys_);
      found->second.probe_base = analysis;
      prewarmed_ = analysis;
      prewarm_backoff_ = std::chrono::milliseconds{0};
      ++stats_.prewarms_kept;
    }
    return done;
  }
  if (done->cancelled) {
    ++stats_.cancelled_analyses;
    return done;
  }
  if (!done->error.empty()) {
    Log("analysis failed: " + done->error);
  }
  if (!flight || flight->probing) {
    return done;
  }
  auto found = documents_.find(flight->key);
  // The next edit's base (D241), even from a superseded job; an analysis that
  // cannot serve (no program: the text did not parse) keeps the earlier base.
  // No job runs now, so reading `reusable` here races with nothing. A job
  // submitted before the latest disk event may have read a file the event
  // reports as changed: never a base.
  if (found != documents_.end() && done->analysis &&
      done->ticket > disk_event_ticket_) {
    auto& base = found->second.base;
    if (!base || !base->reusable ||
        (done->analysis->reusable &&
         base->version <= done->analysis->version)) {
      base = done->analysis;
    }
  }
  if (found == documents_.end() ||
      found->second.generation != flight->generation) {
    ++stats_.superseded_analyses;
    return done;
  }
  ++stats_.finished_analyses;
  if (const auto& analysis = done->analysis) {
    analysis->generation = flight->generation;
    stats_.interned_type_name_bytes =
        static_cast<int64_t>(analysis->interned_type_name_bytes);
    if (analysis->incremental) {
      ++stats_.incremental_analyses;
      stats_.units_rechecked += static_cast<int64_t>(analysis->units_checked);
    } else {
      ++stats_.full_analyses;
    }
    if (!analysis->fallback.empty()) {
      ++stats_.fallbacks[analysis->fallback];
    }
  }
  auto& document = found->second;
  document.stale = false;  // a preempted job that finished anyway still counts
  if (!done->analysis) {
    return done;  // failed: logged; the next edit tries again
  }
  document.analysis = done->analysis;
  // Results for a version with queued edits are superseded; never publish them.
  Pull(false);
  if (!ChangePending(document.uri)) {
    Publish(document);
  }
  return done;
}
// Waits for job `ticket`, still taking in frames (cancellations act at once;
// other messages queue). A cancelled served request stops waiting (its probe
// job stops too).
std::shared_ptr<Analysis> Server::Await(uint64_t ticket) {
  for (;;) {
    if (auto done = Collect()) {
      if (done->ticket == ticket) {
        return done->analysis;
      }
      continue;
    }
    if (serving_ && cancelled_.contains(serving_->Dump())) {
      if (in_flight_ && in_flight_->probing) {
        in_flight_->cancel->store(true);
      }
      throw Interrupted{};
    }
    Pull(true);
  }
}
// Frees the worker for a request on `document`: its own current analysis is
// awaited; any other job (a background dependent, an outdated version) is
// cancelled, its document left stale.
void Server::MakeRoom(const Document& document) {
  if (!in_flight_) {
    return;
  }
  if (in_flight_->prewarm) {
    if (in_flight_->key != document.key) {
      // D342: back the next prewarm off so a stream of requests does not
      // restart it.
      prewarm_backoff_ =
          std::min(kMaxPrewarmBackoff,
                   std::max(kMinPrewarmBackoff, prewarm_backoff_ * 2));
      prewarm_after_ = std::chrono::steady_clock::now() + prewarm_backoff_;
      in_flight_->cancel->store(true);
    }
    // Its own document's prewarm runs on: it becomes this request's probe base.
  } else if (!RunningFor(document)) {
    if (in_flight_->workspace && in_flight_->background) {
      workspace_backoff_ =
          std::min(kMaxPrewarmBackoff,
                   std::max(kMinPrewarmBackoff, workspace_backoff_ * 2));
      workspace_ready_at_ =
          std::chrono::steady_clock::now() + workspace_backoff_;
    }
    if (!in_flight_->probing) {
      if (auto found = documents_.find(in_flight_->key);
          found != documents_.end()) {
        found->second.stale = true;
      }
    }
    in_flight_->cancel->store(true);
  }
  Await(in_flight_->ticket);
}
std::shared_ptr<Analysis> Server::Probe(const Document& document,
                                        std::string text, size_t focus) {
  MakeRoom(document);
  auto job = JobFor(document,
                    std::make_shared<const std::string>(std::move(text)), true);
  job.focus = focus;
  const auto ticket = job.ticket;
  const bool trusted = job.trust_disk;
  const uint64_t base_checked = job.base ? job.base->disk_checked : 0;
  auto keys = OverlayKeys(*job.overlays);
  in_flight_ = InFlight{ticket, document.key, document.generation,
                        true,   false,        job.cancel};
  ++stats_.probe_analyses;
  worker_.Submit(std::move(job));
  auto result = Await(ticket);
  if (result) {
    // D272: a trusted recheck keeps its base's disk view; anything else read
    // the disk now.
    result->disk_checked =
        trusted && result->incremental ? base_checked : ticket;
    result->overlay_keys = std::move(keys);
    stats_.probe_disk_trusted += trusted && result->incremental ? 1 : 0;
  }
  if (result && result->incremental) {
    ++stats_.probe_rechecks;
    if (result->index.probe_bodies_skipped > 0) {
      ++stats_.probe_body_rechecks;
    }
  }
  if (result && !result->fallback.empty()) {
    ++stats_.probe_fallbacks[result->fallback];
  }
  // The next probe's base (D256); a base this probe consumed or broke is
  // dropped. A job submitted before the latest disk event may have read a
  // changed file: never a base.
  if (auto found = documents_.find(document.key); found != documents_.end()) {
    auto& slot = found->second.probe_base;
    if (result && result->reusable && ticket > disk_event_ticket_) {
      slot = result;
    } else if (slot && !slot->reusable) {
      slot.reset();
    }
  }
  return result;
}
// D341: one background probe of the active document's current text when it is
// analyzed and has no probe base; false when there is nothing to prewarm. The
// base a prewarm left on another document goes (one prewarmed program at a
// time); probe bases its own completions made stay.
bool Server::SubmitPrewarm(
    std::chrono::steady_clock::time_point now,
    std::optional<std::chrono::steady_clock::time_point>& deadline,
    bool& backed_off) {
  backed_off = false;
  auto found = prewarm_ ? documents_.find(active_key_) : documents_.end();
  if (found == documents_.end()) {
    return false;
  }
  auto& document = found->second;
  if (!document.refused.empty() || document.stale || document.probe_base ||
      document.prewarmed_version == document.version || !document.analysis ||
      document.analysis->version != document.version) {
    return false;
  }
  if (now < prewarm_after_) {  // D342: backed off after a request cancelled the
                               // last one
    if (!deadline || prewarm_after_ < *deadline) {
      deadline = prewarm_after_;
    }
    backed_off = true;
    return false;
  }
  document.prewarmed_version = document.version;
  if (const auto earlier = prewarmed_.lock()) {
    for (auto& [key, other] : documents_) {
      if (key != document.key && other.probe_base == earlier) {
        other.probe_base.reset();
        // Closing the new active document can reactivate this version
        // without an edit. Its evicted probe must be eligible again.
        other.prewarmed_version = -1;
      }
    }
  }
  auto job = JobFor(document, document.SharedText(), true);
  prewarm_keys_ = OverlayKeys(*job.overlays);
  in_flight_ = InFlight{job.ticket, document.key, document.generation,
                        true,       true,         job.cancel};
  in_flight_->prewarm = true;
  ++stats_.prewarms;
  worker_.Submit(std::move(job));
  return true;
}
// The next document to analyze in the background: own edits first, then
// dependents whose debounce passed. `deadline` = when the earliest waiting
// dependent becomes ready.
Document* Server::NextStale(
    std::chrono::steady_clock::time_point now,
    std::optional<std::chrono::steady_clock::time_point>& deadline) {
  Document* ready = nullptr;
  for (auto& [key, document] : documents_) {
    (void)key;
    if (!document.stale) {
      continue;
    }
    if (document.urgent) {
      return &document;
    }
    if (document.ready_at <= now) {
      ready = ready ? ready : &document;
    } else if (!deadline || document.ready_at < *deadline) {
      deadline = document.ready_at;
    }
  }
  return ready;
}
void Server::DidOpen(const Json& params) {
  const auto* document = params.Get("textDocument");
  const auto* uri = document ? document->StringAt("uri") : nullptr;
  const auto* text = document ? document->StringAt("text") : nullptr;
  const auto version = document ? document->IntegerAt("version") : std::nullopt;
  if (!uri || !text || !version) {
    Log("didOpen ignored: invalid parameters");
    return;
  }
  auto path = UriPath(*uri);
  if (!path) {
    ShowMessage(2, "Agni analysis supports file: URIs only: " + *uri);
    return;
  }
  auto key = PathKey(*path);
  if (!documents_.contains(key) && documents_.size() >= kMaxOpenDocuments) {
    ShowMessage(1, "Agni language server: open-document limit of " +
                       std::to_string(kMaxOpenDocuments) + " reached; " + *uri +
                       " is not analyzed");
    return;
  }
  auto& stored = documents_[key];
  stored = Document{};
  stored.uri = *uri;
  stored.key = key;
  stored.path = NormalizeProjectPath(*path);
  stored.version = *version;
  Invalidate(stored, true);
  if (text->size() > kMaxDocumentBytes) {
    Refuse(stored,
           "document exceeds the 4 MiB analysis limit; editor features are "
           "disabled for it");
  } else if (OpenBytes() + text->size() > kMaxOpenBytes) {
    Refuse(stored,
           "open documents exceed the 64 MiB total limit; editor features are "
           "disabled for this document");
  } else {
    stored.text = *text;
  }
  MarkDependentsStale(key);
}
void Server::DidChange(const Json& params) {
  auto* document = find(&params);
  const auto* identifier = params.Get("textDocument");
  const auto version =
      identifier ? identifier->IntegerAt("version") : std::nullopt;
  const auto* changes = params.Get("contentChanges");
  if (!document || !version || !changes || !changes->IsArray()) {
    Log("didChange ignored: unknown document or invalid parameters");
    return;
  }
  if (*version <= document->version) {
    Log("didChange ignored: version " + std::to_string(*version) +
        " is not newer than " + std::to_string(document->version));
    return;
  }
  document->version = *version;
  Invalidate(*document, true);
  document->TextChanged();
  if (changes->Items().size() > kMaxContentChanges) {
    Refuse(*document,
           "a change carried more than 1024 edits; reopen the document");
    return;
  }
  for (const auto& change : changes->Items()) {
    const auto* text = change.StringAt("text");
    if (!text) {
      Refuse(*document, "invalid content change; reopen the document");
      return;
    }
    const auto* range = change.Get("range");
    if (!range) {
      if (text->size() > kMaxDocumentBytes) {
        Refuse(*document,
               "document exceeds the 4 MiB analysis limit; editor "
               "features are disabled for it");
        return;
      }
      document->refused.clear();
      document->text = *text;
      continue;
    }
    if (!document->refused.empty()) {
      continue;  // incremental edits cannot restore a discarded state
    }
    const LineIndex lines(document->text);
    auto start = lines.Offset(range->Get("start"), utf8_);
    auto end = lines.Offset(range->Get("end"), utf8_);
    if (!start || !end || *start > *end) {
      Refuse(*document, "invalid content change range; reopen the document");
      return;
    }
    if (document->text.size() - (*end - *start) + text->size() >
        kMaxDocumentBytes) {
      Refuse(*document,
             "document exceeds the 4 MiB analysis limit; editor features "
             "are disabled for it");
      return;
    }
    document->text.replace(*start, *end - *start, *text);
  }
  if (document->refused.empty() && OpenBytes() > kMaxOpenBytes) {
    Refuse(*document, "open documents exceed the 64 MiB total limit");
  }
  MarkDependentsStale(document->key);
}
void Server::DidClose(const Json& params) {
  auto* document = find(&params);
  if (!document) {
    return;
  }
  const auto uri = document->uri;
  const auto key = document->key;
  Invalidate(
      *document,
      true);  // a running analysis of it stops; its result finds no document
  documents_.erase(key);
  // D342: the open document active most recently takes over the prewarm.
  active_key_.clear();
  uint64_t latest = 0;
  for (const auto& [other_key, other] : documents_) {
    if (other.active_tick >= latest) {
      latest = other.active_tick;
      active_key_ = other_key;
    }
  }
  MarkDependentsStale(key);
  Send(Notification("textDocument/publishDiagnostics",
                    Json::Object()
                        .Set("uri", Json::String(uri))
                        .Set("diagnostics", Json::Array())));
}
void Server::DidChangeConfiguration(const Json& params) {
  // Hint switches the settings name apply at once; the client re-asks when it
  // supports it.
  if (ApplyHintSettings(params.Get("settings")) && hint_refresh_) {
    Send(Json::Object()
             .Set("jsonrpc", Json::String("2.0"))
             .Set("id", Json::String("agni-inlay-hint-refresh-" +
                                     std::to_string(++hint_refreshes_)))
             .Set("method", Json::String("workspace/inlayHint/refresh")));
  }
  // Settings without a target keep the current one; an empty target selects the
  // host.
  const auto* name = TargetSetting(params.Get("settings"));
  if (!name) {
    return;
  }
  const auto* selected = name->empty() ? &host_target() : find_target(*name);
  if (!selected) {
    ShowMessage(1, "unknown Agni target profile '" + *name + "'; keeping '" +
                       target_->name + "'");
    return;
  }
  if (selected != target_) {
    target_ = selected;
    MarkAllStale();
  }
}
// Files changed on disk (D239). A `.agni` file restales the documents that read
// it (an open document's own text stays authoritative) and keeps the project
// contexts: resolution reads no source contents (the entries it checks for are
// stamped). Anything else (a manifest, a lock) can change every project
// context, so the contexts are resolved again on next use and every document
// goes stale, as for more than max_watched_changes changes or a malformed list.
// The manual chapter (docs/manual/13-diagnostics.md, watched for its D264
// links) changing only drops the manual lookups and republishes; any
// non-`.agni` event drops them too (D357).
void Server::DidChangeWatchedFiles(const Json& params) {
  const auto* changes = params.Get("changes");
  if (!changes || !changes->IsArray() ||
      changes->Items().size() > kMaxWatchedChanges) {
    ForgetManualUris();
    ForgetProjectContexts();
    ForgetBases();
    MarkAllStale();
    return;
  }
  bool manual = false;
  for (const auto& change : changes->Items()) {
    const auto* uri = change.IsObject() ? change.StringAt("uri") : nullptr;
    const auto path = uri ? UriPath(*uri) : std::nullopt;
    if (!path) {
      continue;
    }
    // Only docs/manual/13-diagnostics.md is the chapter (D360); a same-named
    // file elsewhere is any other non-source change. D364: compared ignoring
    // ASCII case (a Windows client may report `Docs\Manual\...`).
    const auto same = [](const fs::path& part, std::string_view want) {
      const auto text = part.string();
      return text.size() == want.size() &&
             std::equal(
                 text.begin(), text.end(), want.begin(), [](char a, char b) {
                   return std::tolower(static_cast<unsigned char>(a)) == b;
                 });
    };
    if (same(path->filename(), "13-diagnostics.md") &&
        same(path->parent_path().filename(), "manual") &&
        same(path->parent_path().parent_path().filename(), "docs")) {
      manual = true;
      continue;
    }
    if (same(path->filename(), "agni-fmt.toml")) {
      continue;  // Formatting reads the nearest settings on each request.
    }
    if (same(path->filename(), "agni-lint.toml")) {
      MarkAllStale();  // The graph and lockfile did not change.
      continue;
    }
    if (path->extension() != ".agni") {
      ForgetManualUris();
      ForgetProjectContexts();
      ForgetBases();
      MarkAllStale();
      return;
    }
    MarkDependentsStale(PathKey(*path), true);
  }
  if (manual) {
    ForgetManualUris();
    MarkAllStale();  // republish every document with its new links
  }
}
// Asks a client that supports it to report changes of sources, manifests and
// locks.
void Server::RegisterWatchers() {
  if (!watch_files_) {
    return;
  }
  auto watchers = Json::Array();
  for (const auto* pattern :
       {"**/*.agni", "**/agni.toml", "**/agni.lock", "**/agni-lint.toml",
        "**/agni-fmt.toml", "**/docs/manual/13-diagnostics.md"}) {
    watchers.Push(Json::Object().Set("globPattern", Json::String(pattern)));
  }
  auto registration =
      Json::Object()
          .Set("id", Json::String("agni-watched-files"))
          .Set("method", Json::String("workspace/didChangeWatchedFiles"))
          .Set("registerOptions",
               Json::Object().Set("watchers", std::move(watchers)));
  Send(Json::Object()
           .Set("jsonrpc", Json::String("2.0"))
           .Set("id", Json::String("agni-register-watchers"))
           .Set("method", Json::String("client/registerCapability"))
           .Set("params", Json::Object().Set(
                              "registrations",
                              Json::Array().Push(std::move(registration)))));
}
// Everything a later request can observe of one analysis, ordered so that an
// incremental and a full analysis of the same text compare equal (D244). Shapes
// are compared by name and spellings: their creator unit may differ when the
// spellings agree (D242).
Json Server::DumpAnalysis(Document& document, const Json& params) {
  std::shared_ptr<Analysis> analysis;
  const auto* full = params.Get("full");
  if (full && full->AsBoolean()) {
    if (!document.refused.empty()) {
      return Json{};
    }
    const auto expected_generation = document.generation;
    MakeRoom(document);
    auto job = JobFor(document, document.SharedText(), false);
    job.base.reset();  // detached: never a recheck, never installed
                       // (InFlight::probing)
    const auto ticket = job.ticket;
    in_flight_ = InFlight{ticket, document.key, expected_generation,
                          true,   false,        job.cancel};
    worker_.Submit(std::move(job));
    analysis = Await(ticket);
    if (analysis) {
      analysis->generation = expected_generation;
    }
  } else if (Current(document)) {
    analysis = document.analysis;
  }
  if (!analysis) {
    return Json{};
  }
  const PackageSpellingScope spelling(analysis->spellings);
  const auto span = [](Span at) {
    return std::to_string(at.start) + '-' + std::to_string(at.end);
  };
  const auto sorted = [](std::vector<std::string> lines) {
    std::sort(lines.begin(), lines.end());
    auto out = Json::Array();
    for (auto& line : lines) {
      out.Push(Json::String(std::move(line)));
    }
    return out;
  };
  auto state = Json::Object();
  state.Set("version", Json::Number(analysis->version))
      .Set("complete", Json::Boolean(analysis->complete))
      .Set("diagnostics", Diagnostics(*analysis));
  std::vector<std::string> raw, references, imports;
  for (const auto& diagnostic : analysis->source->diagnostics) {
    raw.push_back(diagnostic.code + ' ' + span(diagnostic.span) + ' ' +
                  diagnostic.message);
  }
  for (const auto& reference : analysis->index.references) {
    references.push_back(std::to_string(reference.kind) + '|' + reference.file +
                         '|' + span(reference.span) + '|' + reference.target +
                         '|' + span(reference.declaration) + '|' +
                         reference.detail);
  }
  for (const auto& [path, at] : analysis->imports) {
    imports.push_back(path + ' ' + span(at));
  }
  auto raw_json = Json::Array();  // report order matters (D202)
  for (auto& line : raw) {
    raw_json.Push(Json::String(std::move(line)));
  }
  state.Set("raw_diagnostics", std::move(raw_json))
      .Set("references", sorted(std::move(references)))
      .Set("imports", sorted(std::move(imports)));
  if (analysis->program && !analysis->program->units.empty()) {
    const auto& program = *analysis->program;
    std::vector<std::string> units, nominal, layouts, functions, inactive;
    for (const auto& unit : program.units) {
      units.push_back(unit->source->path + ' ' + unit->module.name);
    }
    std::set<const Enumeration*> shapes;
    for (const auto& shape : program.result_shapes) {
      shapes.insert(shape.get());
    }
    if (program.structures) {
      for (const auto& [key, structure] : *program.structures) {
        nominal.push_back("struct " + key + ' ' + structure->module_name);
      }
    }
    if (program.enumerations) {
      for (const auto& [key, enumeration] : *program.enumerations) {
        nominal.push_back(shapes.contains(enumeration)
                              ? "shape " + key + ' ' +
                                    display_type(enumeration->type)
                              : "enum " + key + ' ' + enumeration->module_name);
      }
    }
    if (program.nominal_layouts) {
      for (const auto& [key, layout] : *program.nominal_layouts) {
        layouts.push_back(key + ' ' + std::to_string(layout.size) + ' ' +
                          std::to_string(layout.align));
      }
    }
    const auto& root = *program.units[0];
    for (const auto& function : root.module.functions) {
      std::string bits;
      for (const bool replaces : function.replaces_parameters) {
        bits += replaces ? '1' : '0';
      }
      functions.push_back(display_function(function) + " replaces=" + bits);
    }
    for (const auto& at : root.inactive_spans) {
      inactive.push_back(span(at));
    }
    auto units_json = Json::Array();  // load order is part of the state
    for (auto& unit : units) {
      units_json.Push(Json::String(std::move(unit)));
    }
    state.Set("units", std::move(units_json))
        .Set("nominal", sorted(std::move(nominal)))
        .Set("layouts", sorted(std::move(layouts)))
        .Set("functions", sorted(std::move(functions)))
        .Set("inactive", sorted(std::move(inactive)))
        .Set(
            "alias_result_positions",
            Json::Number(static_cast<int64_t>(program.alias_result_positions)));
  }
  return Json::Object()
      .Set("state", std::move(state))
      .Set("document_version", Json::Number(analysis->version))
      .Set("generation",
           Json::Number(static_cast<int64_t>(analysis->generation)))
      .Set("incremental", Json::Boolean(analysis->incremental))
      .Set("units_checked",
           Json::Number(static_cast<int64_t>(analysis->units_checked)))
      .Set("fallback", Json::String(analysis->fallback));
}
}  // namespace crux::lsp
