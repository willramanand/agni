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
    return f.m_AsyncFunction && f.m_AsyncOp && f.m_AsyncPoll && f.m_Body && f.m_Generics.empty();
}

void check_editor_suspensions(Program& program) {
    ClearThreadBail();
    if (program.m_AsyncPolls.empty() || program.m_Units.empty() ||
        program.m_Units.front()->m_SnapshotHydrated) {
        return;
    }
    auto& root = *program.m_Units.front();
    AstArenaPauseGuard pause;
    bool failed = false;
    for (auto& f : root.m_Module.m_Functions) {
        if (!concrete_body(f)) {
            continue;
        }
        const auto outcome = recover_async_nonthrowing(*root.m_Source, [&] {
            // A by-value parameter can need rollback even before the first poll.
            if (!async_internal::statement_awaits(*f.m_Body) &&
                !std::ranges::any_of(f.m_Parameters, [](const Parameter& p) {
                    return p.m_Type.ContainsLinear();
                })) {
                return true;
            }
            // Cancellation replay needs the checked signature and the normalized
            // body of this very function. Restore the original tree on every exit.
            struct Restore {
                Function& function;
                S original;
                ~Restore() {
                    function.m_Body = std::move(original);
                }
            } restore{f, std::exchange(f.m_Body, CloneEditorBody(*f.m_Body))};
            if (PollCancellationNonThrowing()) {
                RecordThreadCancelled();
                return false;
            }
            async_internal::Transform transform(program, *root.m_Source, f);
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
        "a recursive `async fn` ('" + f.m_Name +
            "' awaits itself) needs explicit boxing: its frame would hold itself",
        f.m_Span,
        source.Locate(f.m_Span),
    };
    diagnostic.m_Related.push_back(
        {source.Locate(f.m_Span),
         "use a manual state machine (`struct` + `impl task::Operation`) with explicit "
         "heap-allocated storage (`new`) for recursive steps"});
    RecordFailure(source, std::move(diagnostic));
}

bool transform_bodies_nonthrowing(Program& program, bool root_only, OriginCounters counters) {
    std::vector<std::pair<Unit*, Function*>> done;
    const size_t limit =
        root_only ? std::min<size_t>(1, program.m_Units.size()) : program.m_Units.size();
    bool failed = false;
    bool propagating_stop = false;
    const auto transform_one = [&](Unit& unit, Function& f) {
        if (propagating_stop || !concrete_body(f)) {
            return; // R9 s5: a generic body transforms per instance
                    // (async_transform_instance)
        }
        if (unit.m_SnapshotHydrated) {
            // G5.0: std.cxmod carries the transformed body and laid-out frame (and its
            // layout); transforming again would re-lift the lifted awaits.
            if (!program.m_NominalLayouts->contains(f.m_AsyncOp->m_Type.m_Name.Str())) {
                MeasureAsyncFrame(program, *f.m_AsyncOp, *unit.m_Source);
            }
            return;
        }
        const auto outcome = recover_async_nonthrowing(*unit.m_Source, [&] {
            async_internal::Transform transform(program, *unit.m_Source, f);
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
        auto& unit = program.m_Units[ui];
        AstArenaScope arena_scope(EnsureArena(unit->m_Module).get());
        for (auto& f : unit->m_Module.m_Functions) {
            transform_one(*unit, f);
        }
        for (auto& fp : unit->m_Module.m_SynthesizedMethods) {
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
        open.insert(f->m_AsyncOp);
        for (const auto& field : f->m_AsyncOp->m_Fields) {
            if (async_internal::frame_holds_self(field.m_Type, *f->m_AsyncOp, open, program)) {
                fail_recursive_async(*unit->m_Source, *f);
                return false;
            }
        }
    }
    std::vector<const Structure*> frames;
    frames.reserve(done.size());
    for (const auto& [unit, f] : done) {
        frames.push_back(f->m_AsyncOp);
    }
    RemeasureAsyncFrames(program, frames);
    return true;
}
void AsyncTransform(Program& program, bool root_only, OriginCounters counters) {
    ClearThreadBail();
    bool ok = true;
    if (root_only || program.m_Units.empty()) {
        ok = transform_bodies_nonthrowing(program, root_only, counters);
    } else {
        WithMergedDiagnostics(*program.m_Units.front()->m_Source, program.m_Units,
                                [&] { ok = transform_bodies_nonthrowing(program, false, counters); });
    }
    if (CurrentThreadBail() != ThreadBailKind::Cancelled) {
        ClearThreadBail();
    }
    (void)ok;
}
void AsyncTransformInstance(Program& program, Source& source, Function& f,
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
    open.insert(f.m_AsyncOp);
    for (const auto& field : f.m_AsyncOp->m_Fields) {
        if (async_internal::frame_holds_self(field.m_Type, *f.m_AsyncOp, open, program)) {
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
