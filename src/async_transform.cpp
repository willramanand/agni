// R9 step 4 (docs/history.md#async 2.1, D1057): the frontend half of the async transform.
// After the borrow check, each `async fn` body is normalised so every `await` is the whole
// initializer of its own `let $awaitN = await op;` statement (lowering emits one suspension point
// per such statement and nothing else crosses one), then the operation type's frame is laid out:
// a `$state` word plus a value field (and a drop flag when it needs cleanup) per local symbol.
#include "sema/async/AsyncInternal.hpp"
#include "sema/types/FrameLayout.hpp"
#include "transform/AsyncTransform.hpp"

#include "base/Cancellation.hpp"
#include "base/OriginWork.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Clone.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"

#include <algorithm>
#include <cstddef>
#include <set>
#include <utility>
#include <vector>

namespace Agni {

namespace {
struct AsyncRecoverOutcome {
    bool ok = false;
    bool propagating_stop = false;
};

template <typename Body>
AsyncRecoverOutcome recover_async_nonthrowing(Source& source, Body&& body) {
    if (PollCancellationNonThrowing()) {
        RecordThreadCancelled();
        return {false, true};
    }
    const auto before = LastFailure().m_Count;
    const ThreadBailKind saved = CurrentThreadBail();
    ClearThreadBail();
    const bool body_ok = body();
    const ThreadBailKind bail = CurrentThreadBail();
    if (bail == ThreadBailKind::Cancelled) {
        return {false, true};
    }
    const bool poisoned = bail == ThreadBailKind::Poisoned;
    const bool stopped = !body_ok || bail == ThreadBailKind::Stop;
    if (!stopped && !poisoned) {
        SetThreadBail(saved);
        return {true, false};
    }
    ClearThreadBail();
    if (poisoned) {
        return {false, false};
    }
    const auto mark = LastFailure();
    if (mark.m_Count == before || mark.m_Source != &source ||
        source.m_Diagnostics.empty() ||
        source.m_Diagnostics.back().m_Code == "E0002") {
        return {false, true};
    }
    if (const size_t limit = ErrorLimit();
        limit != 0 && source.m_Diagnostics.size() >= limit) {
        RecordFailure(source, Diagnostic{"E0002", ErrorLimitNote(limit),
                                         source.m_Diagnostics.back().m_Span,
                                         source.Locate(source.m_Diagnostics.back().m_Span)});
        return {false, true};
    }
    return {false, false};
}
} // namespace

static bool concrete_body(const Function& f) {
    return f.async_function && f.async_op && f.async_poll && f.body && f.generics.empty();
}

void check_editor_suspensions(Program& program) {
    ClearThreadBail();
    if (program.async_polls.empty() || program.units.empty() ||
        program.units.front()->snapshot_hydrated) {
        return;
    }
    auto& root = *program.units.front();
    AstArenaPauseGuard pause;
    bool failed = false;
    for (auto& f : root.module.functions) {
        if (!concrete_body(f)) {
            continue;
        }
        const auto outcome = recover_async_nonthrowing(*root.source, [&] {
            // A by-value parameter can need rollback even before the first poll.
            if (!async_internal::statement_awaits(*f.body) &&
                !std::ranges::any_of(f.parameters, [](const Parameter& p) {
                    return p.type.contains_linear();
                })) {
                return true;
            }
            // Cancellation replay needs the checked signature and the normalized
            // body of this very function. Restore the original tree on every exit.
            struct Restore {
                Function& function;
                S original;
                ~Restore() {
                    function.body = std::move(original);
                }
            } restore{f, std::exchange(f.body, clone_editor_body(*f.body))};
            if (PollCancellationNonThrowing()) {
                RecordThreadCancelled();
                return false;
            }
            async_internal::Transform transform(program, *root.source, f);
            transform.check_suspensions({});
            return !transform.aborted();
        });
        if (!outcome.ok) {
            failed = true;
            if (outcome.propagating_stop) {
                break;
            }
        }
    }
    if (CurrentThreadBail() != ThreadBailKind::Cancelled) {
        ClearThreadBail();
    }
    (void)failed;
}

static void fail_recursive_async(Source& source, const Function& f) {
    Diagnostic diagnostic{
        "E0901",
        "a recursive `async fn` ('" + f.name +
            "' awaits itself) needs explicit boxing: its frame would hold itself",
        f.span,
        source.Locate(f.span),
    };
    diagnostic.m_Related.push_back(
        {source.Locate(f.span),
         "use a manual state machine (`struct` + `impl task::Operation`) with explicit "
         "heap-allocated storage (`new`) for recursive steps"});
    RecordFailure(source, std::move(diagnostic));
}

bool transform_bodies_nonthrowing(Program& program, bool root_only, OriginCounters counters) {
    std::vector<std::pair<Unit*, Function*>> done;
    const size_t limit =
        root_only ? std::min<size_t>(1, program.units.size()) : program.units.size();
    bool failed = false;
    bool propagating_stop = false;
    const auto transform_one = [&](Unit& unit, Function& f) {
        if (propagating_stop || !concrete_body(f)) {
            return; // R9 s5: a generic body transforms per instance
                    // (async_transform_instance)
        }
        if (unit.snapshot_hydrated) {
            // G5.0: std.cxmod carries the transformed body and laid-out frame (and its
            // layout); transforming again would re-lift the lifted awaits.
            if (!program.nominal_layouts->contains(f.async_op->type.name.str())) {
                MeasureAsyncFrame(program, *f.async_op, *unit.source);
            }
            return;
        }
        const auto outcome = recover_async_nonthrowing(*unit.source, [&] {
            async_internal::Transform transform(program, *unit.source, f);
            transform.run(counters);
            return !transform.aborted();
        });
        if (!outcome.ok) {
            failed = true;
            propagating_stop = outcome.propagating_stop;
            return;
        }
        done.emplace_back(&unit, &f);
    };
    for (size_t ui = 0; ui < limit && !propagating_stop; ++ui) {
        auto& unit = program.units[ui];
        AstArenaScope arena_scope(ensure_arena(unit->module).get());
        for (auto& f : unit->module.functions) {
            transform_one(*unit, f);
        }
        for (auto& fp : unit->module.synthesized_methods) {
            if (fp) {
                transform_one(*unit, *fp);
            }
        }
    }
    if (failed) {
        return false;
    }
    for (const auto& [unit, f] : done) {
        std::set<const Structure*> open;
        open.insert(f->async_op);
        for (const auto& field : f->async_op->fields) {
            if (async_internal::frame_holds_self(field.type, *f->async_op, open, program)) {
                fail_recursive_async(*unit->source, *f);
                return false;
            }
        }
    }
    std::vector<const Structure*> frames;
    frames.reserve(done.size());
    for (const auto& [unit, f] : done) {
        frames.push_back(f->async_op);
    }
    RemeasureAsyncFrames(program, frames);
    return true;
}
void async_transform(Program& program, bool root_only, OriginCounters counters) {
    ClearThreadBail();
    bool ok = true;
    if (root_only || program.units.empty()) {
        ok = transform_bodies_nonthrowing(program, root_only, counters);
    } else {
        WithMergedDiagnostics(*program.units.front()->source, program.units,
                                [&] { ok = transform_bodies_nonthrowing(program, false, counters); });
    }
    if (CurrentThreadBail() != ThreadBailKind::Cancelled) {
        ClearThreadBail();
    }
    (void)ok;
}
void async_transform_instance(Program& program, Source& source, Function& f,
                              OriginCounters counters) {
    ClearThreadBail();
    async_internal::Transform transform(program, source, f);
    transform.run(counters);
    if (transform.aborted()) {
        if (CurrentThreadBail() != ThreadBailKind::Cancelled) {
            ClearThreadBail();
        }
        return;
    }
    std::set<const Structure*> open;
    open.insert(f.async_op);
    for (const auto& field : f.async_op->fields) {
        if (async_internal::frame_holds_self(field.type, *f.async_op, open, program)) {
            fail_recursive_async(source, f);
            if (CurrentThreadBail() != ThreadBailKind::Cancelled) {
                ClearThreadBail();
            }
            return;
        }
    }
    if (CurrentThreadBail() != ThreadBailKind::Cancelled) {
        ClearThreadBail();
    }
}

}  // namespace Agni
