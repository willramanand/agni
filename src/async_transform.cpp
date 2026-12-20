// R9 step 4 (docs/history.md#async 2.1, D1057): the frontend half of the async transform.
// After the borrow check, each `async fn` body is normalised so every `await` is the whole
// initializer of its own `let $awaitN = await op;` statement (lowering emits one suspension point
// per such statement and nothing else crosses one), then the operation type's frame is laid out:
// a `$state` word plus a value field (and a drop flag when it needs cleanup) per local symbol.
#include "sema/async/AsyncInternal.hpp"
#include "sema/types/FrameLayout.hpp"
#include "transform/async_transform.h"

#include "base/cancellation.h"
#include "base/origin_work.h"
#include "diagnostics/diagnostic.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/clone.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/program.h"
#include "model/unit.h"
#include "source/source_file.h"

#include <algorithm>
#include <cstddef>
#include <set>
#include <utility>
#include <vector>

namespace crux {

static bool concrete_body(const Function& f) {
    return f.async_function && f.async_op && f.async_poll && f.body && f.generics.empty();
}

void check_editor_suspensions(Program& program) {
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
        if (!recover(*root.source, [&] {
                // A by-value parameter can need rollback even before the first poll.
                if (!async_internal::statement_awaits(*f.body) &&
                    !std::ranges::any_of(f.parameters, [](const Parameter& p) {
                        return p.type.contains_linear();
                    })) {
                    return;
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
                PollCancellation();
                async_internal::Transform(program, *root.source, f).check_suspensions({});
            })) {
            failed = true;
        }
    }
    if (failed) {
        throw Stop{};
    }
}

[[noreturn]] static void fail_recursive_async(Source& source, const Function& f) {
    Diagnostic diagnostic{
        "E0901",
        "a recursive `async fn` ('" + f.name +
            "' awaits itself) needs explicit boxing: its frame would hold itself",
        f.span,
        source.locate(f.span),
    };
    diagnostic.related.push_back(
        {source.locate(f.span),
         "use a manual state machine (`struct` + `impl task::Operation`) with explicit "
         "heap-allocated storage (`new`) for recursive steps"});
    source.fail(std::move(diagnostic));
}

void transform_bodies(Program& program, bool root_only, OriginCounters counters) {
    std::vector<std::pair<Unit*, Function*>> done;
    const size_t limit =
        root_only ? std::min<size_t>(1, program.units.size()) : program.units.size();
    bool failed = false;
    const auto transform_one = [&](Unit& unit, Function& f) {
        if (!concrete_body(f)) {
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
        if (!recover(*unit.source, [&] { async_internal::Transform(program, *unit.source, f).run(counters); })) {
            failed = true;
            return;
        }
        done.emplace_back(&unit, &f);
    };
    for (size_t ui = 0; ui < limit; ++ui) {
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
        throw Stop{};
    }
    for (const auto& [unit, f] : done) {
        std::set<const Structure*> open;
        open.insert(f->async_op);
        for (const auto& field : f->async_op->fields) {
            if (async_internal::frame_holds_self(field.type, *f->async_op, open, program)) {
                fail_recursive_async(*unit->source, *f);
            }
        }
    }
    std::vector<const Structure*> frames;
    frames.reserve(done.size());
    for (const auto& [unit, f] : done) {
        frames.push_back(f->async_op);
    }
    RemeasureAsyncFrames(program, frames);
}
void async_transform(Program& program, bool root_only, OriginCounters counters) {
    if (root_only || program.units.empty()) {
        transform_bodies(program, root_only, counters);
        return;
    }
    with_merged_diagnostics(*program.units.front()->source, program.units,
                            [&] { transform_bodies(program, false, counters); });
}
void async_transform_instance(Program& program, Source& source, Function& f,
                              OriginCounters counters) {
    async_internal::Transform(program, source, f).run(counters);
    std::set<const Structure*> open;
    open.insert(f.async_op);
    for (const auto& field : f.async_op->fields) {
        if (async_internal::frame_holds_self(field.type, *f.async_op, open, program)) {
            fail_recursive_async(source, f);
        }
    }
}

}  // namespace crux
