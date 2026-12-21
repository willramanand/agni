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

namespace Agni
{

namespace
{
struct AsyncRecoverOutcome
{
    bool m_Ok = false;
    bool m_PropagatingStop = false;
};

template <typename Body>
auto RecoverAsyncNonthrowing(Source& source, Body&& body) -> AsyncRecoverOutcome
{
    if (PollCancellationNonThrowing())
    {
        RecordThreadCancelled();
        return {false, true};
    }
    const auto k_Before = LastFailure().m_Count;
    const ThreadBailKind k_Saved = CurrentThreadBail();
    ClearThreadBail();
    const bool k_BodyOk = body();
    const ThreadBailKind k_Bail = CurrentThreadBail();
    if (k_Bail == ThreadBailKind::Cancelled)
    {
        return {false, true};
    }
    const bool k_Poisoned = k_Bail == ThreadBailKind::Poisoned;
    const bool k_Stopped = !k_BodyOk || k_Bail == ThreadBailKind::Stop;
    if (!k_Stopped && !k_Poisoned)
    {
        SetThreadBail(k_Saved);
        return {true, false};
    }
    ClearThreadBail();
    if (k_Poisoned)
    {
        return {false, false};
    }
    const auto k_Mark = LastFailure();
    if (k_Mark.m_Count == k_Before || k_Mark.m_Source != &source || source.m_Diagnostics.empty() ||
        source.m_Diagnostics.back().m_Code == "E0002")
    {
        return {false, true};
    }
    if (const size_t k_Limit = ErrorLimit(); k_Limit != 0 && source.m_Diagnostics.size() >= k_Limit)
    {
        RecordFailure(source, Diagnostic{"E0002", ErrorLimitNote(k_Limit), source.m_Diagnostics.back().m_Span,
                                         source.Locate(source.m_Diagnostics.back().m_Span)});
        return {false, true};
    }
    return {false, false};
}
} // namespace

static auto ConcreteBody(const Function& f) -> bool
{
    return f.m_AsyncFunction && f.m_AsyncOp && f.m_AsyncPoll && f.m_Body && f.m_Generics.empty();
}

void CheckEditorSuspensions(Program& program)
{
    ClearThreadBail();
    if (program.m_AsyncPolls.empty() || program.m_Units.empty() || program.m_Units.front()->m_SnapshotHydrated)
    {
        return;
    }
    auto& root = *program.m_Units.front();
    AstArenaPauseGuard const k_Pause;
    bool failed = false;
    for (auto& f : root.m_Module.m_Functions)
    {
        if (!ConcreteBody(f))
        {
            continue;
        }
        const auto k_Outcome =
            RecoverAsyncNonthrowing(*root.m_Source,
                                    [&]
                                    {
                                        // A by-value parameter can need rollback even before the first poll.
                                        if (!AsyncInternal::StatementAwaits(*f.m_Body) &&
                                            !std::ranges::any_of(f.m_Parameters,
                                                                 [](const Parameter& p)
                                                                 {
                                                                     return p.m_Type.ContainsLinear();
                                                                 }))
                                        {
                                            return true;
                                        }
                                        // Cancellation replay needs the checked signature and the normalized
                                        // body of this very function. Restore the original tree on every exit.
                                        struct Restore
                                        {
                                            Function& m_Function;
                                            S m_Original;
                                            ~Restore()
                                            {
                                                m_Function.m_Body = std::move(m_Original);
                                            }
                                        };
                                        const Restore k_Restore{f, std::exchange(f.m_Body, CloneEditorBody(*f.m_Body))};
                                        if (PollCancellationNonThrowing())
                                        {
                                            RecordThreadCancelled();
                                            return false;
                                        }
                                        AsyncInternal::Transform transform(program, *root.m_Source, f);
                                        transform.CheckSuspensions({});
                                        return !transform.Aborted();
                                    });
        if (!k_Outcome.m_Ok)
        {
            failed = true;
            if (k_Outcome.m_PropagatingStop)
            {
                break;
            }
        }
    }
    if (CurrentThreadBail() != ThreadBailKind::Cancelled)
    {
        ClearThreadBail();
    }
    (void)failed;
}

static void FailRecursiveAsync(Source& source, const Function& f)
{
    Diagnostic diagnostic{
        "E0901",
        "a recursive `async fn` ('" + f.m_Name + "' awaits itself) needs explicit boxing: its frame would hold itself",
        f.m_Span,
        source.Locate(f.m_Span),
    };
    diagnostic.m_Related.emplace_back(source.Locate(f.m_Span),
                                      "use a manual state machine (`struct` + `impl task::Operation`) with explicit "
                                      "heap-allocated storage (`new`) for recursive steps");
    RecordFailure(source, std::move(diagnostic));
}

auto TransformBodiesNonthrowing(Program& program, bool rootOnly, OriginCounters counters) -> bool
{
    std::vector<std::pair<Unit*, Function*>> done;
    const size_t k_Limit = rootOnly ? std::min<size_t>(1, program.m_Units.size()) : program.m_Units.size();
    bool failed = false;
    bool propagatingStop = false;
    const auto k_TransformOne = [&](Unit& unit, Function& f)
    {
        if (propagatingStop || !ConcreteBody(f))
        {
            return; // R9 s5: a generic body transforms per instance
                    // (async_transform_instance)
        }
        if (unit.m_SnapshotHydrated)
        {
            // G5.0: std.agnimod carries the transformed body and laid-out frame (and its
            // layout); transforming again would re-lift the lifted awaits.
            if (!program.m_NominalLayouts->contains(f.m_AsyncOp->m_Type.m_Name.Str()))
            {
                MeasureAsyncFrame(program, *f.m_AsyncOp, *unit.m_Source);
            }
            return;
        }
        const auto k_Outcome =
            RecoverAsyncNonthrowing(*unit.m_Source,
                                    [&]
                                    {
                                        AsyncInternal::Transform transform(program, *unit.m_Source, f);
                                        transform.Run(counters);
                                        return !transform.Aborted();
                                    });
        if (!k_Outcome.m_Ok)
        {
            failed = true;
            propagatingStop = k_Outcome.m_PropagatingStop;
            return;
        }
        done.emplace_back(&unit, &f);
    };
    for (size_t ui = 0; ui < k_Limit && !propagatingStop; ++ui)
    {
        auto const& unit = program.m_Units[ui];
        AstArenaScope const k_ArenaScope(EnsureArena(unit->m_Module).get());
        for (auto& f : unit->m_Module.m_Functions)
        {
            k_TransformOne(*unit, f);
        }
        for (auto const& fp : unit->m_Module.m_SynthesizedMethods)
        {
            if (fp)
            {
                k_TransformOne(*unit, *fp);
            }
        }
    }
    if (failed)
    {
        return false;
    }
    for (const auto& [k_Unit, k_F] : done)
    {
        std::set<const Structure*> open;
        open.insert(k_F->m_AsyncOp);
        for (const auto& field : k_F->m_AsyncOp->m_Fields)
        {
            if (AsyncInternal::FrameHoldsSelf(field.m_Type, *k_F->m_AsyncOp, open, program))
            {
                FailRecursiveAsync(*k_Unit->m_Source, *k_F);
                return false;
            }
        }
    }
    std::vector<const Structure*> frames;
    frames.reserve(done.size());
    for (const auto& [k_Unit, k_F] : done)
    {
        frames.push_back(k_F->m_AsyncOp);
    }
    RemeasureAsyncFrames(program, frames);
    return true;
}
void AsyncTransform(Program& program, bool rootOnly, OriginCounters counters)
{
    ClearThreadBail();
    bool ok = true;
    if (rootOnly || program.m_Units.empty())
    {
        ok = TransformBodiesNonthrowing(program, rootOnly, counters);
    }
    else
    {
        WithMergedDiagnostics(*program.m_Units.front()->m_Source, program.m_Units,
                              [&]
                              {
                                  ok = TransformBodiesNonthrowing(program, false, counters);
                              });
    }
    if (CurrentThreadBail() != ThreadBailKind::Cancelled)
    {
        ClearThreadBail();
    }
    (void)ok;
}
void AsyncTransformInstance(Program& program, Source& source, Function& f, OriginCounters counters)
{
    ClearThreadBail();
    AsyncInternal::Transform transform(program, source, f);
    transform.Run(counters);
    if (transform.Aborted())
    {
        if (CurrentThreadBail() != ThreadBailKind::Cancelled)
        {
            ClearThreadBail();
        }
        return;
    }
    std::set<const Structure*> open;
    open.insert(f.m_AsyncOp);
    for (const auto& field : f.m_AsyncOp->m_Fields)
    {
        if (AsyncInternal::FrameHoldsSelf(field.m_Type, *f.m_AsyncOp, open, program))
        {
            FailRecursiveAsync(source, f);
            if (CurrentThreadBail() != ThreadBailKind::Cancelled)
            {
                ClearThreadBail();
            }
            return;
        }
    }
    if (CurrentThreadBail() != ThreadBailKind::Cancelled)
    {
        ClearThreadBail();
    }
}

} // namespace Agni
