#include "CompilerTestSession.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace Agni
{
namespace
{

void Require(bool condition, const char* message)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

void TestValidAndInvalidStages()
{
    CompilerTestSession session;

    TestRequest okReq;
    okReq.m_CaseId = "valid-fn";
    okReq.m_Fixture.m_Path = "valid.agni";
    okReq.m_Fixture.m_Source = "module m;\nfn add(a: i32, b: i32): i32 { return a + b; }\n";
    okReq.m_Stage = TestStage::Borrow;

    const auto k_OkObs = session.Run(okReq);
    Require(k_OkObs.m_Succeeded, "valid-fn should succeed");
    Require(k_OkObs.m_Outcome == "ok", "valid-fn outcome should be ok");
    Require(k_OkObs.m_StageReached == TestStage::Borrow, "valid-fn should reach Borrow stage");
    Require(k_OkObs.m_Diagnostics.empty(), "valid-fn should emit zero diagnostics");
    Require(k_OkObs.m_Audit.IsClean(), "session audit after valid-fn must be clean");

    TestRequest errReq;
    errReq.m_CaseId = "type-mismatch";
    errReq.m_Fixture.m_Path = "bad.agni";
    errReq.m_Fixture.m_Source = "module m;\nfn bad(): i32 { return true; }\n";
    errReq.m_Stage = TestStage::Borrow;

    const auto k_ErrObs = session.Run(errReq);
    Require(!k_ErrObs.m_Succeeded, "type-mismatch must fail");
    Require(k_ErrObs.m_Outcome == "diagnostic_error", "type-mismatch outcome should be diagnostic_error");
    Require(!k_ErrObs.m_Diagnostics.empty(), "type-mismatch must report at least one diagnostic");
    Require(k_ErrObs.m_Audit.IsClean(), "session audit after error must be clean");
}

void TestABAIsolationAndTargetSwitchingV10()
{
    CompilerTestSession session;

    TestRequest reqA;
    reqA.m_CaseId = "case-A";
    reqA.m_Fixture.m_Path = "case_a.agni";
    reqA.m_Fixture.m_TargetName = "linux-x64";
    reqA.m_Fixture.m_Source = "module a;\npub fn compute(x: i32): i32 {\n"
                              "    var acc = x;\n"
                              "    acc += 7;\n"
                              "    return acc;\n"
                              "}\n";
    reqA.m_Stage = TestStage::Borrow;

    const auto k_FirstA = session.Run(reqA);
    Require(k_FirstA.m_Succeeded, "first A must succeed");
    Require(k_FirstA.m_TargetResolved == "linux-x64", "first A target must be linux-x64");
    Require(k_FirstA.m_Audit.IsClean(), "first A audit clean");

    // B1: error on different target (windows-x64)
    TestRequest reqBErr;
    reqBErr.m_CaseId = "case-B-err";
    reqBErr.m_Fixture.m_Path = "case_b.agni";
    reqBErr.m_Fixture.m_TargetName = "windows-x64";
    reqBErr.m_Fixture.m_Source = "module a;\nfn compute(): i32 { return unknown_symbol; }\n";
    reqBErr.m_Stage = TestStage::Borrow;
    const auto k_ObsBErr = session.Run(reqBErr);
    Require(!k_ObsBErr.m_Succeeded, "B-err must fail");
    Require(k_ObsBErr.m_TargetResolved == "windows-x64", "B-err target must be windows-x64");
    Require(k_ObsBErr.m_Audit.IsClean(), "B-err audit clean");

    // B2: pre-cancelled request on macos-arm64
    const std::atomic<bool> k_CancelFlag{true};
    TestRequest reqBCancel;
    reqBCancel.m_CaseId = "case-B-cancel";
    reqBCancel.m_Fixture.m_Path = "case_b_cancel.agni";
    reqBCancel.m_Fixture.m_TargetName = "macos-arm64";
    reqBCancel.m_Fixture.m_Source = reqA.m_Fixture.m_Source;
    reqBCancel.m_CancelFlag = &k_CancelFlag;
    const auto k_ObsBCancel = session.Run(reqBCancel);
    Require(k_ObsBCancel.m_Cancelled, "B-cancel must report cancelled");
    Require(k_ObsBCancel.m_Outcome == "cancelled", "B-cancel outcome must be cancelled");
    Require(k_ObsBCancel.m_Audit.IsClean(), "B-cancel audit must leave cancellation unbound");

    // B3: invalid UTF-8 input
    TestRequest reqBUtf8;
    reqBUtf8.m_CaseId = "case-B-utf8";
    reqBUtf8.m_Fixture.m_Path = "bad_utf8.agni";
    reqBUtf8.m_Fixture.m_Source = std::string("module m;\nlet x = 1;\xff\n");
    const auto k_ObsBUtf8 = session.Run(reqBUtf8);
    Require(!k_ObsBUtf8.m_Succeeded, "B-utf8 must fail");
    Require(k_ObsBUtf8.m_Audit.IsClean(), "B-utf8 audit clean");

    // B4: unknown target
    TestRequest reqBTarget;
    reqBTarget.m_CaseId = "case-B-target";
    reqBTarget.m_Fixture.m_TargetName = "nonexistent-arch";
    reqBTarget.m_Fixture.m_Source = "module m;\n";
    const auto k_ObsBTarget = session.Run(reqBTarget);
    Require(!k_ObsBTarget.m_Succeeded && k_ObsBTarget.m_Outcome == "unknown_target", "unknown target must fail");
    Require(k_ObsBTarget.m_Audit.IsClean(), "B-target audit clean");

    // Re-run A: must be identical to first A with zero leakage!
    const auto k_SecondA = session.Run(reqA);
    Require(k_SecondA.m_Succeeded == k_FirstA.m_Succeeded, "A->B->A succeeded mismatch");
    Require(k_SecondA.m_Outcome == k_FirstA.m_Outcome, "A->B->A outcome mismatch");
    Require(k_SecondA.m_TargetResolved == k_FirstA.m_TargetResolved, "A->B->A target mismatch");
    Require(k_SecondA.m_StageReached == k_FirstA.m_StageReached, "A->B->A stage mismatch");
    Require(k_SecondA.m_Diagnostics == k_FirstA.m_Diagnostics, "A->B->A diagnostics mismatch");
    Require(k_SecondA.m_BorrowWork == k_FirstA.m_BorrowWork, "A->B->A borrow work mismatch");
    Require(k_SecondA.m_Audit.IsClean(), "second A audit clean");
    Require(session.Epoch() == 6, "session epoch should equal total runs");
}

} // namespace
} // namespace Agni

auto main() -> int
{
    Agni::TestValidAndInvalidStages();
    Agni::TestABAIsolationAndTargetSwitchingV10();
    std::puts("CompilerTestSessionTests: OK");
    return 0;
}
