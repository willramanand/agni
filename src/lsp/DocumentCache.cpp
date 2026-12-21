#include "lsp/DocumentsInternal.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "lsp/Bounds.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/ProjectNavigation.hpp"
#include "lsp/Server.hpp"
#include "lsp/Worker.hpp"
#include "protocol/Json.hpp"
#include "source/PackageSpelling.hpp"

namespace Agni::lsp {
using Agni::Protocol::Json;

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
  if (interrupted_) {
    return std::nullopt;
  }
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
  if (interrupted_ || !document.refused.empty()) {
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
      if (interrupted_) {
        return nullptr;
      }
      if (needed()) {
        Submit(document);
      }
    }
    if (in_flight_) {
      Await(in_flight_->ticket);
      if (interrupted_) {
        return nullptr;
      }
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
  if (interrupted_) {
    return nullptr;
  }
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
      interrupted_ = true;
      return nullptr;
    }
    Pull(true);
  }
}

// Frees the worker for a request on `document`: its own current analysis is
// awaited; any other job (a background dependent, an outdated version) is
// cancelled, its document left stale.
void Server::MakeRoom(const Document& document) {
  if (interrupted_ || !in_flight_) {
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
  if (interrupted_) {
    return nullptr;
  }
  MakeRoom(document);
  if (interrupted_) {
    return nullptr;
  }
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
  if (interrupted_) {
    return nullptr;
  }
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
    if (result->index.m_ProbeBodiesSkipped > 0) {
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

}  // namespace Agni::lsp
