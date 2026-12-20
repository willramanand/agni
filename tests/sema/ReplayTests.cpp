#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "CheckedModule.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/BodySummary.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/CheckProgram.hpp"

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
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestReplay();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
