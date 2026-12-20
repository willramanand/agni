#include "borrow/options.h"

#include <cstdint>
#include <optional>
#include <string>

#include "model/function.h"
#include "platform/environment.h"

namespace crux::borrow_internal {

// sp6g2b: lists holder `key` (a local symbol, RefRegions::kDeferred / kHeld) under `refs`'
// region in the region -> holders index the C side reads (sparse engine only: no table else).
// `site` names the call site for the test fault below.
// Test hook (sp6g3): AGNI_INTERNAL_BORROW_SPARSE_FAULT=note_<site> drops every index note from
// that one call site, so CROSSCHECK's `check_holder_index` (E9000 'a live holder is missing')
// is shown firing per site (test_sparse_holder_index_fault).
NoteSite skipped_note_site() {
    static const NoteSite site = [] {
        const auto value = EnvironmentValue("AGNI_INTERNAL_BORROW_SPARSE_FAULT").value_or("");
        return value == "note_join_deferred" ? NoteSite::join_deferred
               : value == "note_join_local"  ? NoteSite::join_local
               : value == "note_reinstate"   ? NoteSite::reinstate
               : value == "note_retain"      ? NoteSite::retain
               : value == "note_store"       ? NoteSite::store
               : value == "note_defer"       ? NoteSite::defer
               : value == "note_field"       ? NoteSite::field
                                             : NoteSite::none;
    }();
    return site;
}
// Engine switch (history.md#borrow-sparse sp6b, D160). The sp6 region-dense engine decides by
// default since the flip (sp6j); AGNI_INTERNAL_BORROW_DENSE=1 forces the dense path, the test-only
// oracle (D176) `tests/borrow_diff.py --oracle` and the fuzz differential compare against.
// D424 (sp6j): the fuzz differential picks the engine per input on its thread.
std::optional<Engine>& engine_override() {
    thread_local std::optional<Engine> engine;
    return engine;
}
Engine borrow_engine() {
    if (const auto forced = engine_override()) {
        return *forced;
    }
    static const Engine engine = [] {
        return EnvironmentValue("AGNI_INTERNAL_BORROW_DENSE").value_or("") == "1" ? Engine::dense
                                                                                  : Engine::sparse;
    }();
    return engine;
}
// Test hook (sp6b): AGNI_INTERNAL_BORROW_SPARSE_FAULT=1 makes the sparse engine raise E9000 on
// every body whose analyse() returned without an error, so a harness test can show
// `borrow_diff --oracle` sees a difference. A body analyse() rejected (any error, E0002 included)
// keeps its own first error. The fault is raised before the cross-function E0210 destructor pass,
// which still runs on the faulted bodies. Reject only: it can never turn a rejected program into
// an accepted one. Ignored by the dense engine. `=replay` (D183) raises the same fault but lets
// check_body replay it dense like a real reject, so a test reaches the "dense accepts a sparse
// reject" branch (the fault stays the body's diagnostic). `=replay_stop` (sp6d3) is `=replay` whose
// dense replay throws a bare Stop that adds nothing, so a test shows the sparse diagnostics
// survive. `=addressed` (D188) raises no E9000: the sparse engine runs with A = {}, so every
// local-rooted loan misses the A guard and the body reruns dense (its result is the body's).
// `=close` (sp6g2b) raises no E9000: the sparse store check lets a reference escape to a
// shallower scope (no E0204 at the store), so the scope close meets a live outliving loan and
// raises E0204 itself, CROSSCHECK comparing close H == C on a non-null loan (user code reaches
// no such close: the store check always fires first). Reject only (the store still escapes).
// `=edges` (sp6g3b) records no child-loan edge, so CROSSCHECK's I7 permits hook (`borrow`)
// raises E9000 at the first reference taken through another one.
// static_m (sp6h): static-defs rows without M (no slot class / call reach), so the hook's
// E9000 on an indirect write can be shown.
// permit_fold (sp7g): a permits_of fold miss adds a bogus permit id, so CROSSCHECK's fold ==
// per-reference scan compare is shown firing (E9000); without CROSSCHECK the forced E9000 above.
// oracle (HX1.2, D1002): oracle_verify treats the first live local it compares as differing from
// the dense oracle (a seeded mismatch), so a test shows the D410 compare raises E9000; no forced
// E9000 otherwise (CROSSCHECK only: without it no oracle pass runs).
// lost (F4 review): every borrowed call result drops its loans before availability is judged, so
// a test shows the lost-loan guard (E9000) firing, for a whole result and for a pruned variant;
// no forced E9000 otherwise. Both engines.
Fault sparse_fault() {
    static const Fault fault = [] {
        const auto value = EnvironmentValue("AGNI_INTERNAL_BORROW_SPARSE_FAULT").value_or("");
        return value == "1"             ? Fault::on
               : value == "replay"      ? Fault::replay
               : value == "replay_stop" ? Fault::replay_stop
               : value == "addressed"   ? Fault::addressed
               : value == "close"       ? Fault::close
               : value == "edges"       ? Fault::edges
               : value == "static_m"    ? Fault::static_m
               : value == "permit_fold" ? Fault::permit_fold
               : value == "oracle"      ? Fault::oracle
               : value == "lost"        ? Fault::lost
                                        : Fault::off;
    }();
    return fault;
}
// The env value that selected `fault` (the forced E9000 message names it).
const char* fault_name(Fault fault) {
    switch (fault) {
    case Fault::off:
        return "off";
    case Fault::on:
        return "1";
    case Fault::replay:
        return "replay";
    case Fault::replay_stop:
        return "replay_stop";
    case Fault::addressed:
        return "addressed";
    case Fault::close:
        return "close";
    case Fault::edges:
        return "edges";
    case Fault::static_m:
        return "static_m";
    case Fault::permit_fold:
        return "permit_fold";
    case Fault::oracle:
        return "oracle";
    case Fault::lost:
        return "lost";
    }
    return "?";
}

// D452 (R4a+ perf carry, D177 fallback): a body of at most this many source bytes is checked by
// the dense engine (the D176 oracle), which skips the sparse engine's fixed per-body cost (phase
// 2 re-run, region tables) that dominates small bodies. Dense work on a small body is bounded
// by its size and the same per-body budget; a dense E0002 reruns the body sparse with a fresh
// budget (D403-like, total <= 2 budgets). AGNI_INTERNAL_BORROW_SMALL=<bytes> sets the cutoff
// (0 = off: every body sparse, what the sparse-engine tests pin). Off while a sparse test hook
// runs (CROSSCHECK, SPARSE_FAULT) or an engine is forced (DENSE=1, the fuzz override).
uint64_t small_body_bytes() {
    static const uint64_t bytes = [] {
        const auto value = EnvironmentValue("AGNI_INTERNAL_BORROW_SMALL");
        if (!value || value->empty()) {
            return uint64_t{2048};
        }
        uint64_t parsed = 0;
        for (const char c : *value) {
            if (c < '0' || c > '9' || parsed > UINT64_MAX / 10 - 1) {
                return uint64_t{2048};
            }
            parsed = parsed * 10 + static_cast<uint64_t>(c - '0');
        }
        return parsed;
    }();
    return bytes;
}
bool small_dense(const Function& function) {
    static const bool hooks =
        ReadCrosscheck() ||
        sparse_fault() != Fault::off;
    const uint64_t small_limit = small_body_bytes();
    return !hooks && !engine_override() && borrow_engine() == Engine::sparse && small_limit > 0 &&
           function.span.end - function.span.start <= small_limit;
}
bool ReadCrosscheck() { return EnvironmentValue("AGNI_INTERNAL_SPARSE_CROSSCHECK").value_or("") == "1"; }
bool ReadLivenessReport() { return EnvironmentValue("AGNI_INTERNAL_LIVENESS_WORK").value_or("") == "1"; }
bool ReadShareDisabled() { return EnvironmentValue("AGNI_INTERNAL_BORROW_SHARE").value_or("") == "0"; }
bool ReadCloseCheck() { return EnvironmentValue("AGNI_INTERNAL_CLOSE_CHECK").value_or("") == "1"; }
std::optional<std::string> ReadBorrowLogDirectory() { return EnvironmentValue("AGNI_INTERNAL_BORROW_LOG"); }

} // namespace crux::borrow_internal
