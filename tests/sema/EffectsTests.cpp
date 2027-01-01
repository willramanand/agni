#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/CheckProgram.hpp"
#include "sema/effects/Record.hpp"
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
                  {SummaryEffect::GenericCall, "agni_fn_test$id", "agni_fn_test$f", {"T1:2GS6:test.P1:1N3:u64N3:u64"}}},
                 false);
    CheckEffects("fn id<T:Copy>(x:T):T{return x;} fn f(x:u64):u64{let p=id(x);return "
                 "missing;}",
                 {}, true, true);
}

void TestEncodeListBoundsAndTransfer()
{
    // CR-013: Nested tuple list length obeys decoder's k_SummaryEffectArgLimit (4096).
    const Program k_Program;
    const std::string k_FnName = "agni_fn_test$f";
    for (const size_t k_Count : {k_SummaryEffectArgLimit - 1, k_SummaryEffectArgLimit, k_SummaryEffectArgLimit + 1})
    {
        std::vector<Type> elems(k_Count, Type{"u8"});
        bool failed = false;
        std::vector<RecordedEffect> pending;
        EffectRecorder recorder(k_Program, k_FnName, failed, &pending, nullptr);
        recorder.Tuple({Type::Tuple(std::move(elems)), Type{"u8"}});
        const bool k_ExpectOk = k_Count <= k_SummaryEffectArgLimit;
        Require(failed == !k_ExpectOk, "nested list bound mismatch during encoding");
        Require(pending.size() == (k_ExpectOk ? 1u : 0u), "oversized list must not emit summary effect");
    }

    // CR-014: FnInterface encoding preserves `+Transfer` flag distinctly.
    bool failed = false;
    std::vector<RecordedEffect> pending;
    EffectRecorder recorder(k_Program, k_FnName, failed, &pending, nullptr);
    const Type k_PlainFn = Type::FnInterfaceType("FnOnce", {Type{"i64"}}, Type{"void"}, false);
    const Type k_TransferFn = Type::FnInterfaceType("FnOnce", {Type{"i64"}}, Type{"void"}, true);
    recorder.Tuple({k_PlainFn, k_TransferFn});
    Require(!failed && pending.size() == 1 && pending[0].m_Args.size() == 2, "failed to encode FnOnce signatures");
    Require(pending[0].m_Args[0].starts_with("f0") && pending[0].m_Args[1].starts_with("f1"),
            "FnOnce encoding must distinguish +Transfer with f0/f1 flag");
    Require(pending[0].m_Args[0] != pending[0].m_Args[1], "encoded FnOnce signatures collided");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    Agni::TestBodies();
    Agni::TestEncodeListBoundsAndTransfer();
    return 0;
}
