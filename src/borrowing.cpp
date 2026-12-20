#include "borrow/check.h"
#include "borrow/engine.h"
#include "borrow/static_defs.h"
#include "borrow/flow_state.h"
#include "borrow/loan_set.h"
#include "borrow/places.h"
#include "borrow/options.h"
#include "borrow/receiver_views.h"
#include "borrow/work.h"
#include "borrow_cfg.hpp"
#include "borrow_facts.hpp"
#include "borrow_place.hpp"
#include "borrow_results.hpp"
#include "borrow_sparse.hpp"
#include "borrow_ssa.hpp"
#include "borrow_undo.hpp"
#include "borrow_view.hpp"
#include "codegen/pool.hpp"
#include "diagnostic_render.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/diagnostic.h"
#include "diagnostics/item_paths.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "hash.hpp"
#include "language/lang_items.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/borrow_traits.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/program.h"
#include "model/store_plan.h"
#include "model/type.h"
#include "model/unit.h"
#include "progress.hpp"
#include "protocol/json_string.h"
#include "sema/check_program.h"
#include "sema/linear.h"
#include "sema/receiver_view.h"
#include "source/source_file.h"
#include "source/source_limits.h"
#include "source/span.h"
#include "summary.hpp"
#include "syntax/identifier.h"
#include "typed_walk.hpp"
#include "work_counts.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace crux::borrow_internal {
std::atomic<uint64_t> borrow_runs{0};
// Activates this thread's TypeFlags memo for the body checks of a check_borrows run.
class TypeFlagsScope {
    TypeFlagsMemo* outer = active_type_flags;

  public:
    explicit TypeFlagsScope(const Program& program) {
        if (program.borrow_run == 0 || (outer && type_flags_run(*outer) != program.borrow_run)) {
            active_type_flags = nullptr; // outside a run, or nested in another program's
            return;
        }
        if (outer) {
            return; // nested in this run's own scope
        }
        active_type_flags = type_flags_for_run(program.borrow_run);
    }
    TypeFlagsScope(const TypeFlagsScope&) = delete;
    TypeFlagsScope& operator=(const TypeFlagsScope&) = delete;
    ~TypeFlagsScope() {
        active_type_flags = outer;
    }
};

void BorrowChecker::run(bool check_cancellation) {
    // Include dense reruns, cancellation checks and default-on instance checks.
    if (active_work && current_unit < program.units.size()) {
        ++active_work->for_unit(program.units[current_unit]->shipped_std).borrow_runs;
    }
    cancellation = check_cancellation;
    borrow_work() = spent;
    site_units() = {};
    site_units()[static_cast<size_t>(Site::other)] = spent; // split sums to `units`
    revive_count() = 0;
    const uint64_t bytes = function.span.end - function.span.start;
    const uint64_t budget = work_budget(bytes, borrow_work_scale());
    struct Budget {
        explicit Budget(uint64_t units) {
            borrow_budget() = units;
        }
        Budget(const Budget&) = delete;
        Budget& operator=(const Budget&) = delete;
        ~Budget() {
            borrow_budget() = UINT64_MAX;
        }
    } scope_budget(budget);
    struct Pools {
        borrow_place::IdPool* ids;
        LoanPool* loans;
        Pools(borrow_place::IdPool& ids, LoanPool& loans)
            : ids(std::exchange(id_pool(), &ids)), loans(std::exchange(loan_pool(), &loans)) {}
        Pools(const Pools&) = delete;
        Pools& operator=(const Pools&) = delete;
        ~Pools() {
            id_pool() = ids;
            loan_pool() = loans;
        }
    } scope_pools(id_table, loan_table);
    struct Symbolic { // sp6e2: RefSets are region handles while this run is sparse
        RefRegions* saved;
        explicit Symbolic(RefRegions* table) : saved(std::exchange(ref_regions(), table)) {}
        Symbolic(const Symbolic&) = delete;
        Symbolic& operator=(const Symbolic&) = delete;
        ~Symbolic() {
            ref_regions() = saved;
        }
    } scope_symbolic(engine == Engine::sparse ? &region_table : nullptr);
    struct Mask { // D186: stale references masked while this run is sparse
        bool saved;
        explicit Mask(bool on) : saved(std::exchange(stale_masked(), on)) {}
        Mask(const Mask&) = delete;
        Mask& operator=(const Mask&) = delete;
        ~Mask() {
            stale_masked() = saved;
        }
    } scope_mask(engine == Engine::sparse);
    try {
        analyse();
        generic_results.publish(source);
    } catch (const WorkBudgetExceeded&) {
        source.fail("E0002",
                    "borrow analysis of '" + function.name + "' exceeds its work budget (" +
                        std::to_string(borrow_work()) + " > " + std::to_string(budget) +
                        " for " + std::to_string(bytes) +
                        " source bytes); split the function or pass --borrow-work-scale 0",
                    function.span);
    }
    // Only reached when analyse() returned (every error throws Stop out of run()), so the
    // fault hits exactly the bodies analyse() raised nothing on; a rejected body keeps its
    // own error. Raising it before analyse() would leave replaces_parameters unsized, and
    // the E0210 destructor pass indexes [0] (history.md#hardening-debt, sp6b).
    if (engine == Engine::sparse && sparse_fault() != Fault::off &&
        sparse_fault() != Fault::addressed && sparse_fault() != Fault::close &&
        sparse_fault() != Fault::oracle && sparse_fault() != Fault::lost) {
        source.fail("E9000",
                    "internal error: forced sparse borrow-engine fault in '" + function.name +
                        "' (AGNI_INTERNAL_BORROW_SPARSE_FAULT=" + fault_name(sparse_fault()) +
                        ")",
                    function.span);
    }
}

// D182 (sp6c): the sparse engine decides accept / reject; a body it rejects is replayed with the
// dense engine, whose first error becomes the body's diagnostic (on multi-error bodies phase 1
// can meet a rest-fact error before dense's first, D161). Not replayed: E0002 (a budget
// refusal is the engine's own verdict, and replaying it doubles the cost of the largest bodies),
// E9000 (the fault hook, unless FAULT=replay, D183), an error in another source. A replay the dense
// engine accepts (a verdict difference, the oracle's hard case) keeps the sparse diagnostics.
// `replay` tells the borrow log what happened, incl. the sparse engine's own first error.
struct Replay {
    std::optional<Diagnostic> sparse_first;
    uint64_t sparse_units = 0, micros = 0;
    bool out_of_budget = false;  // the dense replay ran out of the shared budget (E0002 dropped)
    bool addressed_miss = false; // D188: a loan root outside A; the body was rerun dense
    uint64_t miss_partial = 0;   // the sparse run's units before the miss (log `partial`)
    bool small = false;          // D452: a small body checked by the dense engine
};
uint64_t elapsed_micros(std::chrono::steady_clock::time_point start) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now() - start)
                                     .count());
}
void check_body(Source& source, Function& function, Program& program, Replay& replay,
                const ReceiverViewLookup* receiver_views = nullptr, size_t current_unit = SIZE_MAX,
                bool cancellation = false, borrow_results::Edges* result_calls = nullptr) {
    const TypeFlagsScope flags_scope(program);
    const Engine engine = borrow_engine();
    const size_t first = source.diagnostics.size();
    // The facts sink's sizes before the body, so a replay can drop the sparse run's facts.
    struct FactsMark {
        BorrowFacts* facts = borrow_facts_sink();
        size_t moves = facts ? facts->moves.size() : 0, loans = facts ? facts->loans.size() : 0,
               uses = facts ? facts->uses.size() : 0;
        void cut() const {
            if (facts) {
                facts->moves.erase(facts->moves.begin() + static_cast<std::ptrdiff_t>(moves),
                                   facts->moves.end());
                facts->loans.erase(facts->loans.begin() + static_cast<std::ptrdiff_t>(loans),
                                   facts->loans.end());
                facts->uses.erase(facts->uses.begin() + static_cast<std::ptrdiff_t>(uses),
                                  facts->uses.end());
            }
        }
    } const mark;
    if (small_dense(function)) {
        try {
            BorrowChecker(source, function, program, Engine::dense, 0, receiver_views, current_unit,
                          result_calls)
                .run(cancellation);
            replay.small = true;
            return;
        } catch (const Stop&) {
            if (source.diagnostics.size() <= first || last_failure().source != &source ||
                source.diagnostics[first].code != "E0002") {
                replay.small = true;
                throw; // the dense verdict is the oracle's: the body's result
            }
        }
        // Dense out of budget: the sparse run below decides, on a fresh meter (the log keeps
        // only the sparse units; the refused dense attempt is bounded by one budget).
        source.diagnostics.erase(source.diagnostics.begin() + static_cast<std::ptrdiff_t>(first),
                                 source.diagnostics.end());
        mark.cut();
    }
    try {
        BorrowChecker(source, function, program, engine, 0, receiver_views, current_unit,
                      result_calls)
            .run(cancellation);
        return;
    } catch (const AddressedMiss&) {
        // D188: the dense rerun's result is the body's whole result (verdict, diagnostics,
        // facts). D403: it gets the full per-body budget once (a fresh meter, not D184's shared
        // one), so a body the dense engine alone accepts is never refused for the sparse run's
        // partial work; total <= 2 budgets, still bounded. The log keeps both runs' units.
        source.diagnostics.erase(source.diagnostics.begin() + static_cast<std::ptrdiff_t>(first),
                                 source.diagnostics.end());
        mark.cut();
        replay.addressed_miss = true;
        // The sparse partial joins the meter on every exit, a rerun that rejects (Stop, E0002
        // included) too: the log's units are both runs' either way.
        struct Carry {
            uint64_t partial = borrow_work();
            Carry() = default;
            Carry(const Carry&) = delete;
            Carry& operator=(const Carry&) = delete;
            ~Carry() {
                borrow_work() = std::min(borrow_work(), UINT64_MAX - partial) + partial;
            }
        } const carry;
        replay.miss_partial = carry.partial;
        BorrowChecker rerun(source, function, program, Engine::dense, 0, receiver_views,
                            current_unit, result_calls);
        rerun.after_addressed_miss();
        rerun.run(cancellation);
        return;
    } catch (const Stop&) {
        if (engine != Engine::sparse || source.diagnostics.size() <= first ||
            last_failure().source != &source || source.diagnostics[first].code == "E0002" ||
            (source.diagnostics[first].code == "E9000" && sparse_fault() != Fault::replay &&
             sparse_fault() != Fault::replay_stop)) {
            throw;
        }
    }
    const auto offset = static_cast<std::ptrdiff_t>(first);
    std::vector<Diagnostic> sparse(source.diagnostics.begin() + offset, source.diagnostics.end());
    source.diagnostics.erase(source.diagnostics.begin() + offset, source.diagnostics.end());
    mark.cut();
    replay.sparse_first = sparse.front();
    replay.sparse_units = borrow_work();
    const auto start = std::chrono::steady_clock::now();
    // The replay continues the sparse run's meter (one budget per body, not two). A replay that
    // runs out of it keeps the sparse diagnostics: the body is rejected either way, and the
    // sparse error is real, where E0002 would only say the diagnostic got too expensive; the
    // borrow log records the cut ("out":true). Any other Stop (E9000 from a check hook, a
    // failure in another source) is the replay's own verdict and propagates unchanged; a Stop
    // that added nothing here gets the sparse diagnostics back, so the rejected body keeps one.
    try {
        if (sparse_fault() == Fault::replay_stop) {
            throw Stop{};
        }
        BorrowChecker(source, function, program, Engine::dense, replay.sparse_units, receiver_views,
                      current_unit, result_calls)
            .run(cancellation);
    } catch (const Stop&) {
        if (source.diagnostics.size() <= first || last_failure().source != &source ||
            source.diagnostics[first].code != "E0002") {
            replay.micros = elapsed_micros(start);
            if (source.diagnostics.size() <= first) {
                source.diagnostics.insert(source.diagnostics.end(), sparse.begin(), sparse.end());
            }
            throw;
        }
        source.diagnostics.erase(source.diagnostics.begin() + offset, source.diagnostics.end());
        replay.out_of_budget = true;
    }
    replay.micros = elapsed_micros(start);
    source.diagnostics.insert(source.diagnostics.end(), sparse.begin(), sparse.end());
    throw Stop{};
}
// Test hook (history.md#borrow-sparse sp1): AGNI_INTERNAL_BORROW_LOG=<dir> appends one JSON line
// per checked body to <dir>/<pid>.jsonl, so tests/borrow_diff.py can compare two compilers body by
// body: BLAKE3 of the source text, function name + start byte, verdict, number of errors, the
// first error (code, primary span, message, related notes), the body's work units and the engine
// (sp6b: "dense" | "sparse", never compared). Output
// only: the pass reads nothing back, so no verdict can change.
class BorrowLog {
  public:
    static BorrowLog* instance() {
        static BorrowLog* log = []() -> BorrowLog* {
            const auto directory = ReadBorrowLogDirectory();
            if (!directory || directory->empty()) {
                return nullptr;
            }
            static BorrowLog single{*directory};
            return &single;
        }();
        return log;
    }
    // A run's sources live until it ends; a later run (an LSP re-check) may reuse an address for
    // other text, so the per-source hash cache starts empty every run.
    void begin_run() {
        std::lock_guard guard(lock);
        hashes.clear();
    }
    // `first` = index of the body's first diagnostic in source.diagnostics (before the body ran).
    // A replayed body (D182) adds "replay":{"code","span","units","us"}: the sparse engine's own
    // first error, the dense replay's units (inside "units"), its wall time and "out":true when
    // the replay ran out of the shared budget (the sparse diagnostics stand).
    void record(const Source& source, const Function& function, size_t first, uint64_t units,
                const Replay& replay) {
        std::lock_guard guard(lock);
        auto [found, fresh] = hashes.try_emplace(&source);
        if (fresh) {
            found->second = hash_hex(source.text);
        }
        const size_t errors =
            source.diagnostics.size() > first ? source.diagnostics.size() - first : 0;
        std::string line = "{\"hash\":" + json_string(found->second) +
                           ",\"function\":" + json_string(function.name) +
                           ",\"start\":" + std::to_string(function.span.start) +
                           ",\"verdict\":" + (errors ? "\"reject\"" : "\"accept\"") +
                           ",\"errors\":" + std::to_string(errors);
        if (errors) {
            const auto& d = source.diagnostics[first];
            line += ",\"code\":" + json_string(d.code) + ",\"span\":[" +
                    std::to_string(d.span.start) + "," + std::to_string(d.span.end) +
                    "],\"message\":" + json_string(d.message) + ",\"related\":[";
            for (size_t i = 0; i < d.related.size(); ++i) {
                const auto& [at, message] = d.related[i];
                line += (i ? "," : "") + std::string("{\"span\":[") +
                        std::to_string(at.bytes.start) + "," + std::to_string(at.bytes.end) +
                        "],\"message\":" + json_string(message) + "}";
            }
            line += ']';
        }
        if (replay.sparse_first) {
            const auto& d = *replay.sparse_first;
            line += ",\"replay\":{\"code\":" + json_string(d.code) + ",\"span\":[" +
                    std::to_string(d.span.start) + "," + std::to_string(d.span.end) +
                    "],\"units\":" + std::to_string(units - replay.sparse_units) +
                    ",\"us\":" + std::to_string(replay.micros) +
                    (replay.out_of_budget ? ",\"out\":true}" : "}");
        }
        if (replay.addressed_miss) {
            line += ",\"miss\":true,\"partial\":" + std::to_string(replay.miss_partial);
        }
        line += ",\"units\":" + std::to_string(units) + ",\"engine\":" +
                (borrow_engine() == Engine::sparse && !replay.small ? "\"sparse\"" : "\"dense\"") +
                (replay.small ? ",\"small\":true" : "") + "}\n";
        out << line;
        out.flush();
    }

  private:
    explicit BorrowLog(const std::string& directory) {
        const std::filesystem::path folder(directory);
        std::error_code ignored;
        std::filesystem::create_directories(folder, ignored);
#ifdef _WIN32
        const auto pid = static_cast<unsigned long long>(_getpid());
#else
        const auto pid = static_cast<unsigned long long>(getpid());
#endif
        out.open(folder / (std::to_string(pid) + ".jsonl"), std::ios::app | std::ios::binary);
    }
    std::mutex lock;
    std::ofstream out;
    std::unordered_map<const Source*, std::string> hashes;
};

// One recovery per function (D201). D100: a refused (or rejected) body's units count too.
// `root_only` (D241): only units[0]'s functions are checked; the other units' replacement bits
// are final already, and nothing they call is in units[0] (nothing imports the root), so only
// the root's bits can still change.
void check_borrow_functions(Program& program, uint64_t& work, bool root_only,
                            const std::vector<size_t>* only_units = nullptr) {
    BorrowLog* const log = BorrowLog::instance();
    if (log) {
        log->begin_run();
    }
    std::vector<uint8_t> visit_mask;
    if (only_units) {
        visit_mask.assign(program.units.size(), 0);
        for (const size_t u : *only_units) {
            if (u < visit_mask.size()) {
                visit_mask[u] = 1;
            }
        }
    }
    const auto visits = [&](size_t index) {
        if (only_units) {
            return index < visit_mask.size() && visit_mask[index] != 0;
        }
        if (root_only) {
            return index == 0;
        }
        return index < program.units.size() && !program.units[index]->snapshot_hydrated;
    };
    std::vector<size_t> order;
    if (only_units) {
        order.reserve(only_units->size());
        for (const size_t u : program.order) {
            if (visits(u)) {
                order.push_back(u);
            }
        }
    } else if (root_only) {
        order = {0};
    } else {
        order.reserve(program.order.size());
        for (const size_t u : program.order) {
            if (visits(u)) {
                order.push_back(u);
            }
        }
    }
    // P2 b4: a summarized unit's plain bodies keep their recorded bits and are not walked; a
    // plain body that reports here is never summarized.
    auto* const summaries = (root_only || only_units) ? nullptr : program.body_summaries;
    if (summaries) {
        apply_summary_bits(program);
    }
    const ReceiverViewLookup rv_lookup(program);
    const size_t rv_workers = frontend_workers(order.size());
    infer_receiver_views(program, rv_lookup, order, rv_workers);
    if (!root_only && !only_units) {
        // Count package-internal cross-unit receiver-view edges deterministically.
        uint64_t pkg_edges = 0;
        for (size_t u : order) {
            const auto& unit = *program.units[u];
            for (const auto& f : unit.module.functions) {
                if (f.inferred_receiver_view.active) {
                    ++pkg_edges;
                }
            }
        }
        program.summary_view_edges = pkg_edges;
    }
    // One unit's bodies in order; `spent` sums their meter readings (saturating).
    std::vector<borrow_results::Edges> result_calls(program.units.size());
    const auto check_unit = [&](size_t index, uint64_t& spent) {
        result_calls[index].clear();
        if (summaries && summaries->trace) {
            summaries->observations[index].borrow_reports.clear();
        }
        const auto add_work = [&] {
            spent = borrow_work() > UINT64_MAX - spent ? UINT64_MAX : spent + borrow_work();
        };
        auto& unit = *program.units[index];
        const progress::Step step(&unit.module.name);
        const bool skipped = summaries && summaries->skips(index);
        auto check_fn = [&](Function& function) {
            if (function.c_abi == Function::CAbi::Extern || function.builtin ||
                (unit.shipped_std && function.lazy_body.end != 0)) {
                // R6a.1 / L5.3: no body; declaration-only std bodies leave lazy_body unparsed.
                function.replaces_parameters.assign(function.parameters.size(), false);
                function.replacement_spans.assign(function.parameters.size(), Span{});
                return;
            }
            const bool plain = summaries && summary_plain_function(function);
            if (plain && skipped && function.summary_skipped) {
                return; // a4b: a skipped unit's copied bodies are still walked
            }
            const size_t first = unit.source->diagnostics.size();
            const size_t warned = unit.source->warnings.size();
            // A plain body that reports anything makes its unit unsummarizable (P2 b4).
            const auto taint = [&] {
                if (plain && (unit.source->diagnostics.size() != first ||
                              unit.source->warnings.size() != warned)) {
                    summaries->tainted[index] = 1;
                    if (summaries->trace) {
                        summaries->observations[index].borrow_reports.push_back(&function);
                    }
                }
            };
            Replay replay;
            try {
                recover(*unit.source, [&] {
                    check_body(*unit.source, function, program, replay, &rv_lookup, index, false,
                               &result_calls[index]);
                });
            } catch (const Stop&) {
                taint();
                add_work();
                if (log) {
                    log->record(*unit.source, function, first, borrow_work(), replay);
                }
                throw;
            }
            taint();
            add_work();
            if (log) {
                log->record(*unit.source, function, first, borrow_work(), replay);
            }
        };
        for (auto& function : unit.module.functions) {
            check_fn(function);
        }
        for (auto& function : unit.module.synthesized_methods) {
            check_fn(*function);
        }
    };
    // P2 b3 (D-P2.42): units on the frontend pool. A body writes only its own Function's
    // replacement fields and its unit's diagnostics; the engine state is thread_local. Kept
    // serial for the hooks whose output order is per run (borrow log, facts sink, liveness
    // report), a forced engine (thread_local) and bound thread scopes (editor cancellation,
    // spellings). Any escape (error limit Stop, internal error) rolls the units back and the
    // serial loop reruns them, so the outcome is always the serial one.
    static const bool liveness_report =
        ReadLivenessReport();
    const progress::Scope stage(progress::Stage::borrow, order.size());
    const size_t workers = frontend_workers(order.size());
    const bool parallel = workers > 1 && !log && !borrow_facts_sink() && !engine_override() &&
                          !liveness_report && !thread_scopes_bound();
    bool done = false;
    if (parallel) {
        struct Mark {
            size_t diagnostics, warnings;
            uint8_t tainted;
            uint64_t runs = 0;
        };
        std::vector<Mark> marks;
        marks.reserve(order.size());
        for (size_t index : order) {
            const auto& source = *program.units[index]->source;
            marks.push_back({source.diagnostics.size(), source.warnings.size(),
                             summaries ? summaries->tainted[index] : uint8_t{0}});
        }
        std::vector<uint64_t> spent(order.size(), 0);
        // LPT scheduling: dispatch heaviest units first so large stdlib modules do not straggle
        // at the end of topological post-order; diagnostics and work still adopt in exact `order`.
        std::vector<size_t> work_order(order.size());
        for (size_t i = 0; i < order.size(); ++i) {
            work_order[i] = i;
        }
        std::sort(work_order.begin(), work_order.end(), [&](size_t a, size_t b) {
            const auto& ua = *program.units[order[a]];
            const auto& ub = *program.units[order[b]];
            const size_t sa = ua.source ? ua.source->text.size() : 0;
            const size_t sb = ub.source ? ub.source->text.size() : 0;
            if (sa != sb) {
                return sa > sb;
            }
            return a < b;
        });
        const bool trace = active_work != nullptr;
        const auto errors = run_frontend_pool(workers, order.size(), [&](size_t k) {
            const size_t i = work_order[k];
            if (trace) {
                // Only adopt a successful worker pass. A serial retry counts its own runs.
                BuildWork local;
                const WorkScope scope(&local);
                check_unit(order[i], spent[i]);
                marks[i].runs = local.for_unit(program.units[order[i]]->shipped_std).borrow_runs;
            } else {
                check_unit(order[i], spent[i]);
            }
            return true;
        });
        done = std::ranges::none_of(errors, [](const auto& error) { return error != nullptr; });
        for (size_t i = 0; i < order.size(); ++i) {
            auto& source = *program.units[order[i]]->source;
            if (done) {
                adopt_failures(source, marks[i].diagnostics); // renumbered in unit order
                if (active_work) {
                    active_work->for_unit(program.units[order[i]]->shipped_std).borrow_runs +=
                        marks[i].runs;
                }
                work = spent[i] > UINT64_MAX - work ? UINT64_MAX : work + spent[i];
                continue;
            }
            source.diagnostics.erase(source.diagnostics.begin() +
                                         static_cast<std::ptrdiff_t>(marks[i].diagnostics),
                                     source.diagnostics.end());
            source.warnings.erase(source.warnings.begin() +
                                      static_cast<std::ptrdiff_t>(marks[i].warnings),
                                  source.warnings.end());
            if (summaries) {
                summaries->tainted[order[i]] = marks[i].tainted;
            }
        }
    }
    if (!done) {
        progress::reset_counts(order.size()); // the serial rerun counts every unit again
        for (size_t index : order) {
            uint64_t spent = 0;
            struct Add {
                uint64_t& work;
                uint64_t& spent;
                ~Add() {
                    work = spent > UINT64_MAX - work ? UINT64_MAX : work + spent;
                }
            } const add{work, spent};
            check_unit(index, spent);
        }
    }
    if (summaries && summaries->trace) {
        BodyEffects effects;
        effects.add(SummaryEffect::BorrowDiagnostic);
        for (auto& observation : summaries->observations) {
            for (const Function* function : observation.borrow_reports) {
                observation.record(*function, effects);
            }
            observation.borrow_reports.clear();
        }
    }
    {
        // Result obligations can cross units, so meter the serial graph as
        // one pass at the normal per-pass ceiling, outside the body meters.
        const MeterPause saved;
        borrow_work() = 0;
        borrow_budget() = work_budget(UINT64_MAX, borrow_work_scale());
        try {
            borrow_results::validate(program, result_calls, charge);
        } catch (const WorkBudgetExceeded&) {
            program.units.front()->source->fail(
                "E0002", "generic result obligations exceed the borrow work budget", {});
        }
        work = std::min(work, UINT64_MAX - borrow_work()) + borrow_work();
    }
    struct Caller {
        Function* function;
        size_t parameter;
        Span span;
    };
    struct CallerKeyHash {
        size_t operator()(const std::pair<std::string_view, size_t>& k) const noexcept {
            return std::hash<std::string_view>{}(k.first) ^ (k.second * 0x9e3779b97f4a7c15ULL);
        }
    };
    std::unordered_map<std::pair<std::string_view, size_t>, std::vector<Caller>, CallerKeyHash>
        callers;
    std::vector<std::pair<Function*, size_t>> pending;
    for (size_t index = 0; index < program.units.size(); ++index) {
        const auto& unit = program.units[index];
        auto note_edges = [&](Function& function) {
            for (size_t i = 0; i < function.replaces_parameters.size(); ++i) {
                if (function.replaces_parameters[i]) {
                    pending.emplace_back(&function, i);
                }
            }
            if (!visits(index)) {
                return;
            }
            for (const auto& edge : function.replacement_calls) {
                callers[{std::string_view(edge.callee), edge.callee_parameter}].push_back(
                    {&function, edge.parameter, edge.span});
            }
        };
        for (auto& function : unit->module.functions) {
            note_edges(function);
        }
        for (auto& function : unit->module.synthesized_methods) {
            note_edges(*function);
        }
    }
    // Every parameter bit changes at most once, including through mutually recursive calls.
    for (size_t i = 0; i < pending.size(); ++i) {
        auto [callee, parameter] = pending[i];
        auto found = callers.find({std::string_view(callee->link_name), parameter});
        if (found == callers.end()) {
            continue;
        }
        for (const auto& caller : found->second) {
            if (!caller.function->replaces_parameters[caller.parameter]) {
                caller.function->replaces_parameters[caller.parameter] = true;
                caller.function->replacement_spans[caller.parameter] = caller.span;
                pending.emplace_back(caller.function, caller.parameter);
            }
        }
    }
    for (size_t index = 0; index < program.units.size(); ++index) {
        if (!visits(index)) {
            continue;
        }
        const auto& unit = program.units[index];
        for (const auto& function : unit->module.functions) {
            recover(*unit->source, [&] {
                if (!function.destructor_target.empty() && !function.replaces_parameters.empty() &&
                    function.replaces_parameters[0]) {
                    unit->source->fail("E0210",
                                       "a destructor cannot replace the object being destroyed, "
                                       "including through a helper call",
                                       function.replacement_spans[0]);
                }
            });
        }
    }
}
} // namespace crux::borrow_internal

namespace crux {
using borrow_internal::Engine;
using borrow_internal::ReceiverViewLookup;
using borrow_internal::Replay;
using borrow_internal::borrow_runs;
using borrow_internal::borrow_work;
using borrow_internal::check_body;
using borrow_internal::check_borrow_functions;
using borrow_internal::engine_override;

void set_borrow_engine_for_testing(std::optional<bool> dense) {
    engine_override() =
        dense ? std::optional<Engine>(*dense ? Engine::dense : Engine::sparse) : std::nullopt;
}

void check_frame_cancellation(Program& program, Source& source, Function& function) {
    const ReceiverViewLookup views(program);
    const auto unit =
        std::ranges::find_if(program.units, [&](const auto& u) { return u->source == &source; });
    Replay replay;
    check_body(source, function, program, replay, &views,
               static_cast<size_t>(unit - program.units.begin()), true);
}

static void recheck_instance_borrows(Program& program, size_t unit, Function& instance,
                                     const ReceiverViewLookup& views, uint64_t* work = nullptr) {
    auto& source = *program.units[unit]->source;
    const size_t first = source.diagnostics.size();
    Replay replay;
    std::optional<Diagnostic> broken;
    borrow_work() = 0;
    try {
        recover(source, [&] { check_body(source, instance, program, replay, &views, unit); });
    } catch (const Stop&) { // NOLINT(bugprone-empty-catch): Stop follows a recorded diagnostic,
                            // read just below and turned into the E9000 recheck report
    }
    if (work) {
        *work = borrow_work() > UINT64_MAX - *work ? UINT64_MAX : *work + borrow_work();
    }
    if (source.diagnostics.size() > first) {
        broken = source.diagnostics[first];
        source.diagnostics.resize(first);
    }
    if (broken) {
        source.fail("E9000",
                    "internal compiler error: instance '" + instance.link_name +
                        "' fails the borrow check its generic passed: " + broken->code + " " +
                        broken->message + "; please report",
                    broken->span);
    }
}

std::function<void(size_t, Function&)> instance_borrow_checker(Program& program, uint64_t* work) {
    // Receiver views apply even when the program has no Task effects. Index callees once,
    // as in check_borrow_functions, then use each instance's defining unit for visibility.
    const auto views = std::make_shared<const ReceiverViewLookup>(program);
    return [&program, views, work](size_t unit, Function& instance) {
        recheck_instance_borrows(program, unit, instance, *views, work);
    };
}

void check_borrows(Program& program, uint64_t& work, bool root_only, BorrowFacts* facts) {
    // R3d.5 (D260): the facts sink for this check; one fact per site after the fixpoints.
    struct Sink {
        BorrowFacts* facts;
        BorrowFacts* outer; // a check nested in another one (or a test) gets its sink back
        explicit Sink(BorrowFacts* to) : facts(to), outer(borrow_facts_sink()) {
            borrow_facts_sink() = to;
        }
        Sink(const Sink&) = delete;
        Sink& operator=(const Sink&) = delete;
        ~Sink() {
            borrow_facts_sink() = outer;
            if (facts) {
                try {
                    dedupe_borrow_facts(*facts);
                } catch (...) { // a destructor never throws: out of memory leaves raw facts
                    facts->uses.clear();
                }
            }
        }
    } const sink(facts);
    // The TypeFlags memos answer for this run only (types and traits are final while it lasts).
    struct Run {
        Program& program;
        uint64_t outer;
        explicit Run(Program& p) : program(p), outer(p.borrow_run) {
            program.borrow_run = ++borrow_runs;
        }
        Run(const Run&) = delete;
        Run& operator=(const Run&) = delete;
        ~Run() {
            program.borrow_run = outer;
        }
    } const run(program);
    // Diagnostics reach the entry source once, in report order (D202); any error stops the
    // build after every function was checked.
    auto& entry = *program.units[0]->source;
    const size_t entry_start = entry.diagnostics.size();
    std::vector<std::pair<const Source*, size_t>> starts;
    starts.reserve(program.units.size());
    for (const auto& unit : program.units) {
        starts.emplace_back(unit->source, unit->source->diagnostics.size());
    }
    try {
        if (!root_only) {
            program.borrows_checked = false;
        }
        check_borrow_functions(program, work, root_only && program.borrows_checked);
        program.borrows_checked = true;
    } catch (const Stop&) {
        merge_diagnostics(entry, entry_start, starts);
        spell_item_paths(program, entry, entry_start);
        throw;
    }
    merge_diagnostics(entry, entry_start, starts);
    spell_item_paths(program, entry, entry_start);
    if (entry.diagnostics.size() > entry_start) {
        throw Stop{};
    }
}

void check_borrows_units(Program& program, const std::vector<size_t>& units, uint64_t& work) {
    if (units.empty() || program.units.empty()) {
        return;
    }
    struct Run {
        Program& program;
        uint64_t outer;
        explicit Run(Program& p) : program(p), outer(p.borrow_run) {
            program.borrow_run = ++borrow_runs;
        }
        Run(const Run&) = delete;
        Run& operator=(const Run&) = delete;
        ~Run() {
            program.borrow_run = outer;
        }
    } const run(program);
    auto& entry = *program.units[0]->source;
    const size_t entry_start = entry.diagnostics.size();
    std::vector<std::pair<const Source*, size_t>> starts;
    starts.reserve(program.units.size());
    for (const auto& unit : program.units) {
        starts.emplace_back(unit->source, unit->source->diagnostics.size());
    }
    try {
        check_borrow_functions(program, work, false, &units);
    } catch (const Stop&) {
        merge_diagnostics(entry, entry_start, starts);
        spell_item_paths(program, entry, entry_start);
        throw;
    }
    merge_diagnostics(entry, entry_start, starts);
    spell_item_paths(program, entry, entry_start);
    if (entry.diagnostics.size() > entry_start) {
        throw Stop{};
    }
}
} // namespace crux
