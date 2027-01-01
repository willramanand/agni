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

namespace Agni::Lsp
{
using Agni::Protocol::Json;

auto Server::Find(const Json* params) -> Document*
{
    const auto* document = params ? params->Get("textDocument") : nullptr;
    const auto* uri = document ? document->StringAt("uri") : nullptr;
    if (!uri)
    {
        return nullptr;
    }
    auto path = UriPath(*uri);
    if (!path)
    {
        return nullptr;
    }
    const auto k_Found = m_Documents.find(PathKey(*path));
    return k_Found == m_Documents.end() ? nullptr : &k_Found->second;
}

auto Server::OpenBytes() const -> size_t
{
    size_t total = 0;
    for (const auto& [k_Key, k_Document] : m_Documents)
    {
        (void)k_Key;
        total += k_Document.m_Text.size();
    }
    return total;
}

// A stale document is analyzed again; any job still running for it is
// superseded and stops at its next declaration boundary (D212). An own change
// also preempts a background job of another document, as a request does
// (make_room): that document stays stale and runs again after this one.
void Server::Invalidate(Document& document, bool ownChange)
{
    WorkspaceChanged();
    document.m_Stale = true;
    document.m_Generation = ++m_Generations;
    const auto k_Now = std::chrono::steady_clock::now();
    if (ownChange)
    {
        document.m_Urgent = true;
        document.m_ReadyAt = k_Now;
    }
    else if (!document.m_Urgent)
    {
        document.m_ReadyAt = k_Now + k_DependentDebounce;
    }
    if (ownChange)
    {
        m_ActiveKey = document.m_Key;
        document.m_ActiveTick = ++m_Activity;
    }
    if (m_InFlight && m_InFlight->m_Prewarm)
    {
        m_InFlight->m_Cancel->store(true); // D341: any invalidation outranks a prewarm
        return;
    }
    if (!m_InFlight || m_InFlight->m_Probing)
    {
        return;
    }
    if (m_InFlight->m_Key == document.m_Key)
    {
        m_InFlight->m_Cancel->store(true);
    }
    else if (ownChange && m_InFlight->m_Background)
    {
        if (const auto k_Found = m_Documents.find(m_InFlight->m_Key); k_Found != m_Documents.end())
        {
            k_Found->second.m_Stale = true;
        }
        m_InFlight->m_Cancel->store(true);
    }
}

void Server::MarkDependentsStale(const std::string& key, bool disk)
{
    if (disk)
    {
        m_DiskEventTicket = m_Tickets;
        WorkspaceChanged(); // the file may be indexed without any document
                            // reading it
    }
    for (auto& [k_Other, document] : m_Documents)
    {
        if (k_Other == key)
        {
            continue;
        }
        const bool k_CurrentAnalysis =
            document.m_Analysis && !document.m_Stale && document.m_Analysis->m_Version == document.m_Version &&
            document.m_Analysis->m_Generation == document.m_Generation && !RunningFor(document);
        const bool k_RecordedDep = document.m_Analysis && (document.m_Analysis->m_DependsOnEverything ||
                                                           document.m_Analysis->m_Inputs.contains(key));
        const bool k_MayHaveNewImport =
            !document.m_Analysis || (!k_CurrentAnalysis && document.m_Text.find("import") != std::string::npos);
        if (k_RecordedDep || k_MayHaveNewImport)
        {
            Invalidate(document, false);
            if (disk)
            {
                // D241: a same-size write within the stamp's tick (or during the read)
                // is invisible to the base's stamps; the event is not.
                document.m_Base.reset();
                document.m_ProbeBase.reset();
            }
        }
    }
}

void Server::ForgetBases()
{
    m_DiskEventTicket = m_Tickets;
    WorkspaceChanged();
    for (auto& [k_Key, document] : m_Documents)
    {
        (void)k_Key;
        document.m_Base.reset();
        document.m_ProbeBase.reset();
    }
}

void Server::MarkAllStale()
{
    WorkspaceChanged();
    for (auto& [k_Key, document] : m_Documents)
    {
        (void)k_Key;
        Invalidate(document, false);
    }
}

void Server::Refuse(Document& document, const std::string& reason)
{
    document.m_Refused = reason;
    document.m_Text.clear();
    document.TextChanged();
    document.m_Analysis.reset();
    document.m_Base.reset();
    document.m_ProbeBase.reset();
    document.m_Symbols.reset();
    Invalidate(document, true);
    ShowMessage(1, document.m_Uri + ": " + reason);
}

// A refused document still shadows its disk file: importers see an empty module
// and the resulting diagnostic is rewritten to name the refusal; open files are
// never read from disk.
void Server::CollectOverlays(Overlays& result) const
{
    static const auto k_Withheld = std::make_shared<const std::string>();
    for (const auto& [k_Key, k_Document] : m_Documents)
    {
        result.m_Texts.emplace(k_Key, k_Document.m_Refused.empty() ? k_Document.SharedText() : k_Withheld);
    }
}

auto Server::Refusal(const std::string& file) const -> const std::string*
{
    const auto k_Found = m_Documents.find(PathKey(file));
    return k_Found == m_Documents.end() || k_Found->second.m_Refused.empty() ? nullptr : &k_Found->second.m_Refused;
}

auto Server::ProjectRequest(Document& document, const Json& params, NavigationKind kind) -> std::optional<Json>
{
    if (m_Interrupted)
    {
        return std::nullopt;
    }
    auto* analysis = Current(document);
    if (!analysis || !analysis->m_Navigation)
    {
        return std::nullopt;
    }
    const auto& navigation = *analysis->m_Navigation;
    const NavigationQuery k_Query{kind,
                                  params,
                                  document.m_Path,
                                  document.m_Key,
                                  document.m_Text,
                                  m_Utf8,
                                  m_DocumentChanges,
                                  [&](const std::string& key) -> std::optional<OpenSnapshot>
                                  {
                                      const auto k_Open = m_Documents.find(key);
                                      if (k_Open == m_Documents.end())
                                      {
                                          return std::nullopt;
                                      }
                                      const auto& doc = k_Open->second;
                                      return OpenSnapshot{doc.m_Uri, doc.m_Text, doc.m_Version};
                                  },
                                  [&](const std::string& key)
                                  {
                                      return Editable(key);
                                  },
                                  [&](std::string reason)
                                  {
                                      m_Failure.emplace(static_cast<int>(ProtocolError::RequestFailed),
                                                        std::move(reason));
                                  }};
    return navigation.m_Request(navigation.m_Index, k_Query);
}

// The document's analysis for its current version, waiting for the worker when
// needed (D212): a request never answers from another version's positions. Null
// for a refused document, or when the analysis failed.
auto Server::Current(Document& document) -> Analysis*
{
    if (m_Interrupted || !document.m_Refused.empty())
    {
        return nullptr;
    }
    const auto k_Needed = [&]
    {
        return document.m_Stale || !document.m_Analysis || document.m_Analysis->m_Version != document.m_Version ||
               document.m_Analysis->m_Generation != document.m_Generation;
    };
    if (k_Needed())
    {
        if (!RunningFor(document))
        {
            MakeRoom(document);
            if (m_Interrupted)
            {
                return nullptr;
            }
            if (k_Needed())
            {
                Submit(document);
            }
        }
        if (m_InFlight)
        {
            Await(m_InFlight->m_Ticket);
            if (m_Interrupted)
            {
                return nullptr;
            }
        }
    }
    if (!document.m_Analysis || document.m_Analysis->m_Version != document.m_Version ||
        document.m_Analysis->m_Generation != document.m_Generation)
    {
        return nullptr;
    }
    SetPackageSpellings(document.m_Analysis->m_Spellings); // D237: spelled by its own plan
    return document.m_Analysis.get();
}

auto Server::JobFor(const Document& document, std::shared_ptr<const std::string> text, bool probing) -> AnalysisJob
{
    AnalysisJob job;
    job.m_Ticket = ++m_Tickets;
    job.m_Path = document.m_Path;
    job.m_Text = std::move(text);
    job.m_Version = document.m_Version;
    CollectOverlays(*job.m_Overlays);
    job.m_Target = m_Target;
    job.m_TestBuild = m_TestBuild;
    job.m_LanguageModeOverride = m_LanguageModeOverride;
    job.m_Probing = probing;
    // D241: only an older version's analysis, which no request reads again.
    if (!probing && document.m_Base && document.m_Base->m_Version < document.m_Version)
    {
        job.m_Base = document.m_Base;
    }
    // D256: probes recheck the previous probe's program, never the edits' base;
    // one a request still holds (an earlier miss kept by completion) is not taken
    // from under it.
    if (probing && document.m_ProbeBase && document.m_ProbeBase.use_count() == 1)
    {
        job.m_Base = document.m_ProbeBase;
        // D272: no disk event since the base's disk view was checked and the same
        // documents open -> its file-system probes and stamps answer as then. Edits
        // never trust: an external write without a watch event is seen by the next
        // edit's analysis.
        job.m_TrustDisk =
            job.m_Base->m_DiskChecked > m_DiskEventTicket && job.m_Base->m_OverlayKeys == OverlayKeys(*job.m_Overlays);
    }
    return job;
}

// Hands the document's current text to the idle worker.
void Server::Submit(Document& document)
{
    const bool k_Background = !document.m_Urgent;
    document.m_Stale = false;
    document.m_Urgent = false;
    if (!document.m_Refused.empty())
    {
        PublishRefused(document);
        return;
    }
    const auto k_Job = JobFor(document, document.SharedText(), false);
    m_InFlight = InFlight{k_Job.m_Ticket, document.m_Key, document.m_Generation, false, k_Background, k_Job.m_Cancel};
    ++m_Stats.m_AnalysesStarted;
    m_Worker.Submit(k_Job);
}

auto Server::RunningFor(const Document& document) const -> bool
{
    return m_InFlight && !m_InFlight->m_Probing && m_InFlight->m_Key == document.m_Key &&
           m_InFlight->m_Generation == document.m_Generation;
}

// Takes the worker's finished job, if any. A document analysis whose document
// did not change meanwhile is installed and published; superseded and cancelled
// ones are dropped (their documents are stale and run again).
auto Server::Collect() -> std::optional<AnalysisDone>
{
    auto done = m_Worker.Take();
    if (!done)
    {
        return done;
    }
    const auto k_Flight = std::exchange(m_InFlight, std::nullopt);
    if (k_Flight && k_Flight->m_Workspace)
    {
        if (done->m_Cancelled)
        {
            ++m_Stats.m_CancelledWorkspaceBuilds;
        }
        else if (done->m_Workspace)
        {
            ++m_Stats.m_WorkspaceBuilds;
            m_WorkspaceBackoff = std::chrono::milliseconds{0};
            m_Stats.m_WorkspaceRebuilt = static_cast<int64_t>(done->m_Workspace->m_Rebuilt);
            m_Stats.m_WorkspaceDiscoveryWorkers = static_cast<int64_t>(done->m_Workspace->m_DiscoveryWorkers);
            m_Stats.m_WorkspaceRootWorkers = static_cast<int64_t>(done->m_Workspace->m_RootWorkers);
            m_Stats.m_WorkspaceDependenciesReused = static_cast<int64_t>(done->m_Workspace->m_DependenciesReused);
            m_Stats.m_WorkspaceMemoryHits = static_cast<int64_t>(done->m_Workspace->m_MemoryHits);
            m_Stats.m_WorkspaceDiskHits = static_cast<int64_t>(done->m_Workspace->m_DiskHits);
            m_Stats.m_WorkspacePatched = static_cast<int64_t>(done->m_Workspace->m_Patched);
            m_Stats.m_WorkspaceWrites = static_cast<int64_t>(done->m_Workspace->m_Writes);
            m_Stats.m_WorkspacePrograms = static_cast<int64_t>(done->m_Workspace->m_Programs);
            m_Stats.m_WorkspaceFiles = static_cast<int64_t>(done->m_Workspace->m_Files.size());
            if (k_Flight->m_Generation == m_WorkspaceGeneration)
            {
                if (done->m_Workspace->m_Catalog)
                {
                    m_Catalog = done->m_Workspace;
                }
                else
                {
                    m_Workspace = done->m_Workspace;
                }
            }
        }
        else
        {
            Log("workspace index failed: " + done->m_Error);
            m_WorkspaceFailed = k_Flight->m_Generation;
        }
        return done;
    }
    if (k_Flight && k_Flight->m_Prewarm)
    {
        // D341: kept as the probe base only for a document that has none yet (a
        // request's probe may have installed one meanwhile) and that no disk event
        // since may have changed.
        const auto k_Found = m_Documents.find(k_Flight->m_Key);
        const auto& analysis = done->m_Analysis;
        if (done->m_Cancelled)
        {
            ++m_Stats.m_PrewarmsCancelled;
            if (k_Found != m_Documents.end())
            {
                k_Found->second.m_PrewarmedVersion = -1; // try again when idle
            }
        }
        else if (analysis && k_Found != m_Documents.end() && !k_Found->second.m_ProbeBase && analysis->m_Reusable &&
                 done->m_Ticket > m_DiskEventTicket)
        {
            // D272: its disk view is as of its submission, like a request's probe.
            analysis->m_DiskChecked = done->m_Ticket;
            analysis->m_OverlayKeys = std::move(m_PrewarmKeys);
            k_Found->second.m_ProbeBase = analysis;
            m_Prewarmed = analysis;
            m_PrewarmBackoff = std::chrono::milliseconds{0};
            ++m_Stats.m_PrewarmsKept;
        }
        return done;
    }
    if (done->m_Cancelled)
    {
        ++m_Stats.m_CancelledAnalyses;
        return done;
    }
    if (!done->m_Error.empty())
    {
        Log("analysis failed: " + done->m_Error);
    }
    if (!k_Flight || k_Flight->m_Probing)
    {
        return done;
    }
    const auto k_Found = m_Documents.find(k_Flight->m_Key);
    // The next edit's base (D241), even from a superseded job; an analysis that
    // cannot serve (no program: the text did not parse) keeps the earlier base.
    // No job runs now, so reading `reusable` here races with nothing. A job
    // submitted before the latest disk event may have read a file the event
    // reports as changed: never a base.
    if (k_Found != m_Documents.end() && done->m_Analysis && done->m_Ticket > m_DiskEventTicket)
    {
        auto& base = k_Found->second.m_Base;
        if (!base || !base->m_Reusable ||
            (done->m_Analysis->m_Reusable && base->m_Version <= done->m_Analysis->m_Version))
        {
            base = done->m_Analysis;
        }
    }
    if (k_Found == m_Documents.end() || k_Found->second.m_Generation != k_Flight->m_Generation)
    {
        ++m_Stats.m_SupersededAnalyses;
        return done;
    }
    ++m_Stats.m_FinishedAnalyses;
    if (const auto& analysis = done->m_Analysis)
    {
        analysis->m_Generation = k_Flight->m_Generation;
        m_Stats.m_DependenciesReused += static_cast<int64_t>(analysis->m_DependenciesReused);
        m_Stats.m_DependenciesStored += static_cast<int64_t>(analysis->m_DependenciesStored);
        m_Stats.m_InternedTypeNameBytes = static_cast<int64_t>(analysis->m_InternedTypeNameBytes);
        if (analysis->m_Incremental)
        {
            ++m_Stats.m_IncrementalAnalyses;
            m_Stats.m_UnitsRechecked += static_cast<int64_t>(analysis->m_UnitsChecked);
        }
        else
        {
            ++m_Stats.m_FullAnalyses;
        }
        if (!analysis->m_Fallback.empty())
        {
            ++m_Stats.m_Fallbacks[analysis->m_Fallback];
        }
    }
    auto& document = k_Found->second;
    document.m_Stale = false; // a preempted job that finished anyway still counts
    if (!done->m_Analysis)
    {
        return done; // failed: logged; the next edit tries again
    }
    document.m_Analysis = done->m_Analysis;
    // Results for a version with queued edits are superseded; never publish them.
    Pull(false);
    if (!ChangePending(document.m_Uri))
    {
        Publish(document);
    }
    return done;
}

// Waits for job `ticket`, still taking in frames (cancellations act at once;
// other messages queue). A cancelled served request stops waiting (its probe
// job stops too).
auto Server::Await(uint64_t ticket) -> std::shared_ptr<Analysis>
{
    if (m_Interrupted)
    {
        return nullptr;
    }
    for (;;)
    {
        if (auto done = Collect())
        {
            if (done->m_Ticket == ticket)
            {
                return done->m_Analysis;
            }
            continue;
        }
        if (m_Serving && m_Cancelled.contains(m_Serving->Dump()))
        {
            if (m_InFlight && m_InFlight->m_Probing)
            {
                m_InFlight->m_Cancel->store(true);
            }
            m_Interrupted = true;
            return nullptr;
        }
        Pull(true);
    }
}

// Frees the worker for a request on `document`: its own current analysis is
// awaited; any other job (a background dependent, an outdated version) is
// cancelled, its document left stale.
void Server::MakeRoom(const Document& document)
{
    if (m_Interrupted || !m_InFlight)
    {
        return;
    }
    if (m_InFlight->m_Prewarm)
    {
        if (m_InFlight->m_Key != document.m_Key)
        {
            // D342: back the next prewarm off so a stream of requests does not
            // restart it.
            m_PrewarmBackoff = std::min(k_MaxPrewarmBackoff, std::max(k_MinPrewarmBackoff, m_PrewarmBackoff * 2));
            m_PrewarmAfter = std::chrono::steady_clock::now() + m_PrewarmBackoff;
            m_InFlight->m_Cancel->store(true);
        }
        // Its own document's prewarm runs on: it becomes this request's probe base.
    }
    else if (!RunningFor(document))
    {
        if (m_InFlight->m_Workspace && m_InFlight->m_Background)
        {
            m_WorkspaceBackoff = std::min(k_MaxPrewarmBackoff, std::max(k_MinPrewarmBackoff, m_WorkspaceBackoff * 2));
            m_WorkspaceReadyAt = std::chrono::steady_clock::now() + m_WorkspaceBackoff;
        }
        if (!m_InFlight->m_Probing)
        {
            if (const auto k_Found = m_Documents.find(m_InFlight->m_Key); k_Found != m_Documents.end())
            {
                k_Found->second.m_Stale = true;
            }
        }
        m_InFlight->m_Cancel->store(true);
    }
    Await(m_InFlight->m_Ticket);
}

auto Server::Probe(const Document& document, std::string text, size_t focus) -> std::shared_ptr<Analysis>
{
    if (m_Interrupted)
    {
        return nullptr;
    }
    MakeRoom(document);
    if (m_Interrupted)
    {
        return nullptr;
    }
    auto job = JobFor(document, std::make_shared<const std::string>(std::move(text)), true);
    job.m_Focus = focus;
    const auto k_Ticket = job.m_Ticket;
    const bool k_Trusted = job.m_TrustDisk;
    const uint64_t k_BaseChecked = job.m_Base ? job.m_Base->m_DiskChecked : 0;
    auto keys = OverlayKeys(*job.m_Overlays);
    m_InFlight = InFlight{k_Ticket, document.m_Key, document.m_Generation, true, false, job.m_Cancel};
    ++m_Stats.m_ProbeAnalyses;
    m_Worker.Submit(job);
    auto result = Await(k_Ticket);
    if (m_Interrupted)
    {
        return nullptr;
    }
    if (result)
    {
        // D272: a trusted recheck keeps its base's disk view; anything else read
        // the disk now.
        result->m_DiskChecked = k_Trusted && result->m_Incremental ? k_BaseChecked : k_Ticket;
        result->m_OverlayKeys = std::move(keys);
        m_Stats.m_ProbeDiskTrusted += k_Trusted && result->m_Incremental ? 1 : 0;
    }
    if (result && result->m_Incremental)
    {
        ++m_Stats.m_ProbeRechecks;
        if (result->m_Index.m_ProbeBodiesSkipped > 0)
        {
            ++m_Stats.m_ProbeBodyRechecks;
        }
    }
    if (result && !result->m_Fallback.empty())
    {
        ++m_Stats.m_ProbeFallbacks[result->m_Fallback];
    }
    // The next probe's base (D256); a base this probe consumed or broke is
    // dropped. A job submitted before the latest disk event may have read a
    // changed file: never a base.
    if (const auto k_Found = m_Documents.find(document.m_Key); k_Found != m_Documents.end())
    {
        auto& slot = k_Found->second.m_ProbeBase;
        if (result && result->m_Reusable && k_Ticket > m_DiskEventTicket)
        {
            slot = result;
        }
        else if (slot && !slot->m_Reusable)
        {
            slot.reset();
        }
    }
    return result;
}

// D341: one background probe of the active document's current text when it is
// analyzed and has no probe base; false when there is nothing to prewarm. The
// base a prewarm left on another document goes (one prewarmed program at a
// time); probe bases its own completions made stay.
auto Server::SubmitPrewarm(std::chrono::steady_clock::time_point now,
                           std::optional<std::chrono::steady_clock::time_point>& deadline, bool& backedOff) -> bool
{
    backedOff = false;
    const auto k_Found = m_Prewarm ? m_Documents.find(m_ActiveKey) : m_Documents.end();
    if (k_Found == m_Documents.end())
    {
        return false;
    }
    auto& document = k_Found->second;
    if (!document.m_Refused.empty() || document.m_Stale || document.m_ProbeBase ||
        document.m_PrewarmedVersion == document.m_Version || !document.m_Analysis ||
        document.m_Analysis->m_Version != document.m_Version)
    {
        return false;
    }
    if (now < m_PrewarmAfter)
    { // D342: backed off after a request cancelled the
      // last one
        if (!deadline || m_PrewarmAfter < *deadline)
        {
            deadline = m_PrewarmAfter;
        }
        backedOff = true;
        return false;
    }
    document.m_PrewarmedVersion = document.m_Version;
    if (const auto k_Earlier = m_Prewarmed.lock())
    {
        for (auto& [k_Key, other] : m_Documents)
        {
            if (k_Key != document.m_Key && other.m_ProbeBase == k_Earlier)
            {
                other.m_ProbeBase.reset();
                // Closing the new active document can reactivate this version
                // without an edit. Its evicted probe must be eligible again.
                other.m_PrewarmedVersion = -1;
            }
        }
    }
    const auto k_Job = JobFor(document, document.SharedText(), true);
    m_PrewarmKeys = OverlayKeys(*k_Job.m_Overlays);
    m_InFlight = InFlight{k_Job.m_Ticket, document.m_Key, document.m_Generation, true, true, k_Job.m_Cancel};
    m_InFlight->m_Prewarm = true;
    ++m_Stats.m_Prewarms;
    m_Worker.Submit(k_Job);
    return true;
}

// The next document to analyze in the background: own edits first, then
// dependents whose debounce passed. `deadline` = when the earliest waiting
// dependent becomes ready.
auto Server::NextStale(std::chrono::steady_clock::time_point now,
                       std::optional<std::chrono::steady_clock::time_point>& deadline) -> Document*
{
    Document* ready = nullptr;
    for (auto& [k_Key, document] : m_Documents)
    {
        (void)k_Key;
        if (!document.m_Stale)
        {
            continue;
        }
        if (document.m_Urgent)
        {
            return &document;
        }
        if (document.m_ReadyAt <= now)
        {
            ready = ready ? ready : &document;
        }
        else if (!deadline || document.m_ReadyAt < *deadline)
        {
            deadline = document.m_ReadyAt;
        }
    }
    return ready;
}

} // namespace Agni::Lsp
