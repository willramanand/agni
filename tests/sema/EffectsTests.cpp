#include <exception>
#include <iostream>
#include <string_view>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;

void CheckEffects(std::string_view body, const std::vector<RecordedEffect>& expected, bool tainted, bool error = false)
{
    BodySummaries summaries;
    Program program;
    program.m_Units.push_back(Testing::ParseModule(body, "test", false));
    program.m_Order = {0};
    summaries.m_Trace = true;
    summaries.m_Read = false;
    summaries.Begin(program);
    program.m_BodySummaries = &summaries;
    ClearThreadBail();
    Check(program, false);
    const auto& diagnostics = program.m_Units.at(0)->m_Source->m_Diagnostics;
    const bool k_Stopped = !diagnostics.empty();
    ClearThreadBail();
    Require(k_Stopped == error && diagnostics.size() == (error ? 1u : 0u),
            "unexpected diagnostics during effect recording");
    Require(!error || diagnostics.front().m_Code == "E0100", "failed body had wrong error");
    Require(summaries.m_Recorded.at(0) == expected, "effect order or type encoding changed");
    Require((summaries.m_Tainted.at(0) != 0) == tainted, "summary eligibility changed");
    Require(!summaries.m_RecordingPlain && !summaries.m_ReplayingEffects && !summaries.m_ReplayEffect &&
                summaries.m_EffectScopeDepth == 0 && summaries.m_PendingEffects.empty(),
            "effect scope escaped a body check");
}

void TestBodies()
{
    CheckEffects("fn f(x:u64):u64{return x+1;}", {}, false);
    CheckEffects("struct P<T:Copy>{a:T;} fn f(x:u64):u64{let p=P<u64>{a:x};return p.a;}",
                 {{SummaryEffect::TypeInstance, "S", "test.P", {"N3:u64"}}}, false);
    CheckEffects("fn f(x:u64):u64{let t=(x,x+1);return t.0+t.1;}",
                 {{SummaryEffect::Tuple, "", "", {"N3:u64", "N3:u64"}}}, false);
    CheckEffects("fn f(x:u64):u64{let g=fn(y:u64):u64=>y+x;return g(1)+0;}", {}, true);
    CheckEffects("fn id<T:Copy>(x:T):T{return x;} struct P<T:Copy>{a:T;} fn "
                 "f(x:u64):u64{let p=P<u64>{a:x};let t=(p,x+1);return id(t).0.a;}",
                 {{SummaryEffect::TypeInstance, "S", "test.P", {"N3:u64"}},
                  {SummaryEffect::Tuple, "", "", {"GS6:test.P1:1N3:u64", "N3:u64"}},
                  {SummaryEffect::GenericCall, "crux_fn_test$id", "crux_fn_test$f", {"T1:2GS6:test.P1:1N3:u64N3:u64"}}},
                 false);
    CheckEffects("fn id<T:Copy>(x:T):T{return x;} fn f(x:u64):u64{let p=id(x);return "
                 "missing;}",
                 {}, true, true);
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestBodies();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
