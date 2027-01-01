#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "CheckedModule.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/BodySummary.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/CheckProgram.hpp"
#include "sema/effects/Record.hpp"
#include "sema/effects/Replay.hpp"

namespace Agni
{
namespace
{
using Testing::Require;

constexpr std::string_view k_Body = "fn id<T:Copy>(x:T):T{return x;} struct P<T:Copy>{a:T;} fn "
                                    "f(x:u64):u64{let p=P<u64>{a:x};let t=(p,x+1);return id(t).0.a;}";
auto Fresh(BodySummaries& summaries) -> Program
{
    Program program;
    program.m_Units.push_back(Testing::ParseModule(k_Body, "test", false));
    program.m_Order = {0};
    summaries.Begin(program);
    program.m_BodySummaries = &summaries;
    return program;
}
auto Record() -> UnitSummary
{
    BodySummaries summaries;
    summaries.m_Read = false;
    auto program = Fresh(summaries);
    Check(program, false);
    UnitSummary entry;
    entry.m_Predict = summaries.m_Predict.at(0);
    entry.m_Effects = summaries.m_Recorded.at(0);
    SummaryFunction function;
    function.m_Index = 1;
    function.m_Name = program.m_Units[0]->m_Module.m_Functions[1].m_LinkName;
    entry.m_Functions.push_back(std::move(function));
    Require(entry.m_Effects.size() == 3, "fixture did not capture all effects");
    return entry;
}
void Replay(const UnitSummary& entry, bool expectStale)
{
    BodySummaries summaries;
    summaries.m_Loaded.m_Units.push_back(entry);
    summaries.Index();
    auto program = Fresh(summaries);
    Check(program, false);
    const bool k_Stale = summaries.m_Stale;
    Require(k_Stale == expectStale, "wrong replay result");
    Require(!summaries.m_ReplayEffect && !summaries.m_ReplayingEffects, "escaped replay hook");
    const auto& functions = program.m_Units[0]->m_Module.m_Functions;
    Require(functions.at(1).m_SummarySkipped == !expectStale, "wrong body skip");
    if (!expectStale)
    {
        Require(summaries.m_Recorded.at(0) == entry.m_Effects, "replay changed record order or duplicated effects");
        const auto& calls = summaries.m_ReplayedFnInstanceCalls.at(&functions.at(1));
        Require(calls.size() == 1 && calls[0]->m_Generic == &functions.at(0) && calls[0]->m_Args.size() == 1 &&
                    calls[0]->m_Args[0].IsTupleType(),
                "generic call owner or argument changed");
    }
}
void TestReplay()
{
    const auto k_Entry = Record();
    Replay(k_Entry, false);
    auto changed = k_Entry;
    changed.m_Effects.at(2).m_Args[0] = "N3:u64junk";
    Replay(changed, true);
    changed = k_Entry;
    changed.m_Effects.at(2).m_Member = "missing";
    Replay(changed, true);
    changed = k_Entry;
    changed.m_Effects.at(2).m_Args[0] = "N2:00";
    Replay(changed, true);
    changed = k_Entry;
    changed.m_Effects.at(1).m_Args[1] = "N5:ghost";
    Replay(changed, true);
    changed = k_Entry;
    changed.m_Effects.at(1).m_Args[0] = std::string(k_SummaryEffectDepthLimit + 1, 'P') + "N3:u64";
    Replay(changed, true);
    changed = k_Entry;
    changed.m_Effects.at(0).m_Member = "test.Unknown";
    Replay(changed, true);
    changed = k_Entry;
    changed.m_Effects.at(0).m_Args.clear();
    Replay(changed, true);
}

void TestTransferCallableReplay()
{
    // CR-014: Replay preserves `+Transfer` on FnOnce callables and rejects legacy unflagged `'f'`.
    BodySummaries summaries;
    auto program = Fresh(summaries);
    Check(program, false);
    const std::string k_FnName = "agni_fn_test$f";
    bool failed = false;
    std::vector<RecordedEffect> pending;
    EffectRecorder recorder(program, k_FnName, failed, &pending, nullptr);
    const Type k_PlainFn =
        Type::Compose(Type::Form::Owner, Type::FnInterfaceType("FnOnce", {Type{"i64"}}, Type{"void"}, false));
    const Type k_TransferFn =
        Type::Compose(Type::Form::Owner, Type::FnInterfaceType("FnOnce", {Type{"i64"}}, Type{"void"}, true));
    recorder.Tuple({k_PlainFn, k_TransferFn});
    Require(!failed && pending.size() == 1, "failed to record Transfer callable tuple");

    std::vector<EffectReplay::Calls> unitCalls(1);
    EffectReplay::CallsByFunction fnCalls;
    EffectReplay replay(program, unitCalls, fnCalls);
    const auto k_Ok = replay.Apply(pending[0], 0);
    Require(std::holds_alternative<bool>(k_Ok) && std::get<bool>(k_Ok), "Transfer callable tuple replay failed");
    const auto k_TupleKey = Type::Tuple({k_PlainFn, k_TransferFn}).m_Name;
    Require(program.m_Structures && program.m_Structures->contains(k_TupleKey),
            "replayed tuple did not preserve distinct plain vs +Transfer FnOnce identity");
    const auto& fields = program.m_Structures->at(k_TupleKey)->m_Fields;
    Require(fields.size() == 2 && fields[0].m_Type.m_Element && fields[1].m_Type.m_Element &&
                !fields[0].m_Type.m_Element->FnInterfaceTransfer() && fields[1].m_Type.m_Element->FnInterfaceTransfer(),
            "replayed fields lost +Transfer marker distinction");

    // Legacy encoding without '0'/'1' flag byte (starts with '6' after 'O'+'f' for "FnOnce").
    RecordedEffect legacy = pending[0];
    legacy.m_Args[0].erase(2, 1);
    const auto k_LegacyRes = replay.Apply(legacy, 0);
    Require(std::holds_alternative<bool>(k_LegacyRes) && !std::get<bool>(k_LegacyRes),
            "legacy unflagged FnOnce summary must be rejected as stale");
}

void TestGenericAsyncPollReplay()
{
    // CR-012: GenericCall targeting a generated async poll (`m_AsyncPolls`, `m_AsyncBody != nullptr`)
    // replays cleanly; unresolved targets and non-async entries stay rejected.
    BodySummaries summaries;
    auto program = Fresh(summaries);
    Check(program, false);
    const auto& caller = program.m_Units[0]->m_Module.m_Functions[1];

    auto poll = std::make_unique<Function>();
    poll->m_Name = "gen$poll";
    poll->m_LinkName = "agni_fn_test$gen$op.poll";
    GenericParam gp;
    gp.m_Name = "T";
    gp.m_Type = Type{"T"};
    gp.m_Type.m_Form = Type::Form::Parameter;
    poll->m_Generics.push_back(gp);
    poll->m_AsyncBody = &caller;
    const Function* pollPtr = poll.get();
    program.m_AsyncPolls.push_back(std::move(poll));

    auto nonAsyncPoll = std::make_unique<Function>();
    nonAsyncPoll->m_Name = "not_async$poll";
    nonAsyncPoll->m_LinkName = "agni_fn_test$not_async.poll";
    nonAsyncPoll->m_Generics.push_back(gp);
    program.m_AsyncPolls.push_back(std::move(nonAsyncPoll));

    std::vector<EffectReplay::Calls> unitCalls(1);
    EffectReplay::CallsByFunction fnCalls;
    EffectReplay replay(program, unitCalls, fnCalls);

    const RecordedEffect k_PollCall{
        SummaryEffect::GenericCall, "agni_fn_test$gen$op.poll", caller.m_LinkName, {"N3:u64"}};
    const auto k_Accepted = replay.Apply(k_PollCall, 0);
    Require(std::holds_alternative<ReplayGenericCall>(k_Accepted) &&
                std::get<ReplayGenericCall>(k_Accepted).m_Callee == pollPtr,
            "generic call to generated async poll must replay");

    const RecordedEffect k_Missing{
        SummaryEffect::GenericCall, "agni_fn_test$missing.poll", caller.m_LinkName, {"N3:u64"}};
    const auto k_MissingRes = replay.Apply(k_Missing, 0);
    Require(std::holds_alternative<bool>(k_MissingRes) && !std::get<bool>(k_MissingRes),
            "unresolved generic poll target must be rejected");

    const RecordedEffect k_NonAsync{
        SummaryEffect::GenericCall, "agni_fn_test$not_async.poll", caller.m_LinkName, {"N3:u64"}};
    const auto k_NonAsyncRes = replay.Apply(k_NonAsync, 0);
    Require(std::holds_alternative<bool>(k_NonAsyncRes) && !std::get<bool>(k_NonAsyncRes),
            "SIZE_MAX target without m_AsyncBody must be rejected");
}

void TestTupleListBoundRoundTrip()
{
    // CR-013: 4095 and 4096 nested elements encode & decode; 4097 is rejected.
    BodySummaries summaries;
    auto program = Fresh(summaries);
    Check(program, false);
    const std::string k_FnName = "agni_fn_test$f";
    std::vector<EffectReplay::Calls> unitCalls(1);
    EffectReplay::CallsByFunction fnCalls;
    EffectReplay replay(program, unitCalls, fnCalls);
    for (const size_t k_Count : {k_SummaryEffectArgLimit - 1, k_SummaryEffectArgLimit})
    {
        bool failed = false;
        std::vector<RecordedEffect> pending;
        EffectRecorder recorder(program, k_FnName, failed, &pending, nullptr);
        recorder.Tuple({Type::FunctionPointer(std::vector<Type>(k_Count, Type{"u8"}), Type{"void"}), Type{"u8"}});
        Require(!failed && pending.size() == 1, "bounded tuple failed to encode");
        const auto k_Decoded = replay.Apply(pending[0], 0);
        Require(std::holds_alternative<bool>(k_Decoded) && std::get<bool>(k_Decoded),
                "encoded tuple within bound failed to decode");
    }
}
} // namespace
} // namespace Agni
auto main() -> int
{
    Agni::TestReplay();
    Agni::TestTransferCallableReplay();
    Agni::TestGenericAsyncPollReplay();
    Agni::TestTupleListBoundRoundTrip();
    return 0;
}
