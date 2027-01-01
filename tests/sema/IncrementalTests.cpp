#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "analysis/Recheck.hpp"
#include "base/Cancellation.hpp"
#include "base/StringHash.hpp"
#include "borrow/Check.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/ItemPaths.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "sema/body/RunStats.hpp"
#include "sema/CheckProgram.hpp"
#include "sema/incremental/BodyCompatibility.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

namespace Agni
{
namespace
{
constexpr std::string_view k_Plain = "module util; pub fn value():i32{return 1;}";
void AddUnit(Program& program, std::string_view text)
{
    auto& unit = *program.m_Units.emplace_back(std::make_unique<Unit>());
    unit.m_Storage = std::make_unique<Source>();
    unit.m_Source = unit.m_Storage.get();
    unit.m_Source->m_Text = text;
    const auto k_Tokens = Lex(*unit.m_Source);
    unit.m_Module = Parse(*unit.m_Source, k_Tokens);
    unit.m_Source->m_Path = unit.m_Module.m_Name + ".agni";
}

auto Checked(std::string_view dependency) -> Program
{
    Program program;
    AddUnit(program, "module app; import util as u; fn main(){}");
    AddUnit(program, dependency);
    program.m_Units.front()->m_Imports.emplace("u", 1);
    program.m_Order = {1, 0};
    Check(program, false);
    uint64_t work = 0;
    CheckBorrows(program, work);
    return program;
}

auto Recheck(Program& program, std::string_view text) -> UnitBodyRecheckOutcome
{
    uint64_t work = 0;
    return RecheckNonRootBodies(program, {{1, std::string(text), {}}}, false, work);
}
void Require(bool value, const char* message)
{
    if (!value)
    {
        std::fputs(message, stderr);
        std::fputc('\n', stderr);
        std::exit(1);
    }
}

void TestBodyStats()
{
    Program program;
    AddUnit(program, "module app; fn main() {}");
    program.m_Order = {0};
    BodyCheckRunStats stats{8, 8, 8, 8, 8, 8};
    Check(program, false, &stats);
    Require(stats.m_Tasks == 0 && stats.m_Workers == 1 && stats.m_Fallbacks == 0 && stats.m_DeferredWaves == 0 &&
                stats.m_UniqueInstances == 0 && stats.m_DedupedInstances == 0,
            "serial body counters retained another request's work");
}

void TestBatch()
{
    Program program;
    AddUnit(program, "module app; import util as u; import extra as e; fn main(){}");
    AddUnit(program, k_Plain);
    AddUnit(program, "module extra; pub fn other():i32{return 2;}");
    program.m_Units[0]->m_Imports.emplace("u", 1);
    program.m_Units[0]->m_Imports.emplace("e", 2);
    program.m_Order = {2, 1, 0};
    Check(program, false);
    uint64_t work = 0;
    CheckBorrows(program, work);
    DirtyUnitInput first{1, "module util; pub fn value():i32{return 3;}", {}};
    DirtyUnitInput second{2, "module extra; pub fn other():i32{return 4;}", {}};
    first.m_ReadStat.emplace().m_Size = 100;
    second.m_ReadStat.emplace().m_Size = 200;
    program.m_Units[1]->m_Origin.m_DiskStamp.emplace().m_Size = k_Plain.size();
    const auto* oldFirst = program.m_Units[1]->m_Source;
    const auto* oldSecond = program.m_Units[2]->m_Source;
    const auto k_Reject = [&](const DirtyUnitInput& invalid)
    {
        const auto k_Outcome = RecheckNonRootBodies(program, {first, invalid}, false, work);
        Require(k_Outcome.m_FallbackFull && !k_Outcome.m_Applied && k_Outcome.m_CheckedUnits.empty() &&
                    program.m_Units[1]->m_Source == oldFirst && program.m_Units[2]->m_Source == oldSecond &&
                    program.m_Units[1]->m_Origin.m_DiskStamp &&
                    program.m_Units[1]->m_Origin.m_DiskStamp->m_Size == k_Plain.size() &&
                    !program.m_Units[1]->m_Origin.m_ReadStat && !program.m_Units[2]->m_Origin.m_ReadStat,
                "rejected batch installed a partial edit");
    };
    k_Reject(first);
    k_Reject({0, first.m_SourceText, {}});
    k_Reject({3, second.m_SourceText, {}});
    k_Reject({2, "module extra; pub fn other():i32{", {}});
    const auto k_Outcome = RecheckNonRootBodies(program, {first, second}, false, work);
    Require(k_Outcome.m_Applied && k_Outcome.m_CheckedUnits == std::vector<size_t>{2, 1} &&
                program.m_Units[1]->m_Source->m_Text == first.m_SourceText &&
                program.m_Units[2]->m_Source->m_Text == second.m_SourceText &&
                program.m_Units[1]->m_Origin.m_ReadStat == first.m_ReadStat &&
                program.m_Units[2]->m_Origin.m_ReadStat == second.m_ReadStat,
            "batch did not retain edit metadata or follow dependency order");
    Require(!program.m_Units[1]->m_Origin.m_DiskStamp,
            "replacement source retained a previous revision's editor stamp");
}

void TestBodyEdit()
{
    auto program = Checked(k_Plain);
    constexpr std::string_view k_Edit = "module util; pub fn value():i32{return 2;}";
    const auto* root = program.m_Units.front()->m_Source;
    const auto k_Result = Recheck(program, k_Edit);
    Require(k_Result.m_Applied && !k_Result.m_FallbackFull && !k_Result.m_SyntaxOrCheckError &&
                k_Result.m_CheckedUnits == std::vector<size_t>{1},
            "plain edit did not recheck only the dependency");
    const auto& unit = *program.m_Units[1];
    const auto& returned = unit.m_Module.m_Functions.at(0).m_Body->m_Statements.at(0)->m_Expr;
    Require(returned && returned->m_Constant && *returned->m_Constant == 2 && unit.m_Source->m_Text == k_Edit &&
                program.m_Units.front()->m_Source == root,
            "edit did not commit the checked body or replaced its importer");
    const auto k_Clean = Checked(k_Edit);
    const auto k_ProgHash = InterfaceSurfaceHash(program, 1);
    const auto k_CleanHash = InterfaceSurfaceHash(k_Clean, 1);
    Require(InterfaceText(unit.m_Module) == InterfaceText(k_Clean.m_Units[1]->m_Module) && k_ProgHash.has_value() &&
                k_CleanHash.has_value() && k_ProgHash->get() == k_CleanHash->get(),
            "edited dependency has a different interface from a clean check");
}

void TestFallback(std::string_view oldText, std::string_view newText)
{
    auto program = Checked(oldText);
    const auto* source = program.m_Units[1]->m_Source;
    const auto k_Before = InterfaceText(program.m_Units[1]->m_Module);
    const auto k_Result = Recheck(program, newText);
    Require(!k_Result.m_Applied && k_Result.m_FallbackFull && !k_Result.m_SyntaxOrCheckError &&
                k_Result.m_CheckedUnits.empty(),
            "incompatible edit did not request a full check");
    Require(program.m_Units[1]->m_Source == source && source->m_Text == oldText &&
                InterfaceText(program.m_Units[1]->m_Module) == k_Before,
            "rejected candidate mutated the prior program");
}

void TestRollback()
{
    auto program = Checked(k_Plain);
    const auto k_Result = Recheck(program, "module util; pub fn value():i32{return true;}");
    Require(!k_Result.m_Applied && !k_Result.m_FallbackFull && k_Result.m_SyntaxOrCheckError &&
                program.m_Units[1]->m_Source->m_Text == k_Plain && !program.m_Units[0]->m_Source->m_Diagnostics.empty(),
            "invalid body did not roll back and report its error");
}

void TestBorrowRollback()
{
    auto program = Checked(k_Plain);
    auto& dependency = *program.m_Units[1];
    const auto* original = dependency.m_Source;
    const auto* body = dependency.m_Module.m_Functions.front().m_Body.Get();
    auto& errors = program.m_Units.front()->m_Source->m_Diagnostics;
    constexpr std::string_view k_Invalid = "module util; pub fn value():i32{var n:i32=1;let r=&n;n=2;return *r;}";
    const auto k_Error = Recheck(program, k_Invalid);
    Require(k_Error.m_SyntaxOrCheckError && k_Error.m_FailedInBorrow && !k_Error.m_FallbackFull && !k_Error.m_Applied &&
                errors.size() == 1 && errors.front().m_Code == "E0202" && dependency.m_Source == original &&
                dependency.m_Module.m_Functions.front().m_Body.Get() == body && program.m_PhasesComplete &&
                program.m_BorrowsChecked,
            "borrow failure did not restore the checked dependency");
    errors.clear();
    const auto k_Limit = ErrorLimit();
    SetErrorLimit(1);
    const auto k_Fallback = Recheck(program, k_Invalid);
    SetErrorLimit(k_Limit);
    Require(k_Fallback.m_FallbackFull && !k_Fallback.m_SyntaxOrCheckError && !k_Fallback.m_Applied && errors.empty() &&
                dependency.m_Source == original && dependency.m_Module.m_Functions.front().m_Body.Get() == body,
            "borrow limit leaked candidate state into the full retry");
    Require(Recheck(program, "module util; pub fn value():i32{return 3;}").m_Applied && errors.empty() &&
                dependency.m_Source != original,
            "a corrected edit could not reuse the rolled-back program");
}

void TestBorrowCancellation()
{
    auto program = Checked(k_Plain);
    auto& dependency = *program.m_Units[1];
    const auto* oldSource = dependency.m_Source;
    const auto* oldBody = dependency.m_Module.m_Functions.front().m_Body.Get();
    const auto k_OldDiagCount = program.m_Units.front()->m_Source->m_Diagnostics.size();
    const auto k_OldBorrowRun = program.m_BorrowRun;
    constexpr std::string_view k_NextEdit = "module util; pub fn value():i32{return 3;}";

    bool endedChecking = false;
    bool cancelled = false;
    uint64_t observedBorrowRun = 0;
    UnitBodyRecheckOutcome cancelOutcome;
    {
        std::atomic<bool> cancel = false;
        const CancellationScope k_Scope(&cancel);
        const PollObserver k_Observer(
            [&]
            {
                if (program.m_BorrowRun)
                {
                    observedBorrowRun = program.m_BorrowRun;
                    endedChecking = program.m_CheckingPhase == Program::k_PhaseOther && !program.m_CheckingUnit &&
                                    !program.m_RootRechecking;
                    cancel.store(true);
                }
            });
        ClearThreadBail();
        cancelOutcome = Recheck(program, k_NextEdit);
        cancelled = CurrentThreadBail() == ThreadBailKind::Cancelled;
        ClearThreadBail();
    }
    Require(cancelled && endedChecking && observedBorrowRun != 0 && program.m_BorrowRun == k_OldBorrowRun &&
                !cancelOutcome.m_Applied && !cancelOutcome.m_FallbackFull && cancelOutcome.m_SyntaxOrCheckError &&
                cancelOutcome.m_FailedInBorrow && cancelOutcome.m_CheckedUnits.empty() &&
                dependency.m_Source == oldSource && dependency.m_Source->m_Text == k_Plain &&
                dependency.m_Module.m_Functions.front().m_Body.Get() == oldBody &&
                program.m_Units.front()->m_Source->m_Diagnostics.size() == k_OldDiagCount && program.m_PhasesComplete &&
                program.m_BorrowsChecked,
            "borrow cancellation crossed a live semantic scope, became a diagnostic, or left replacement body "
            "installed");

    const auto k_Next = Recheck(program, k_NextEdit);
    const auto& returned = dependency.m_Module.m_Functions.front().m_Body->m_Statements.at(0)->m_Expr;
    Require(k_Next.m_Applied && !k_Next.m_FallbackFull && !k_Next.m_SyntaxOrCheckError && !k_Next.m_FailedInBorrow &&
                k_Next.m_CheckedUnits == std::vector<size_t>{1} && dependency.m_Source != oldSource &&
                dependency.m_Module.m_Functions.front().m_Body.Get() != oldBody &&
                dependency.m_Source->m_Text == k_NextEdit && returned && returned->m_Constant &&
                *returned->m_Constant == 3 && program.m_Units.front()->m_Source->m_Diagnostics.empty() &&
                program.m_BorrowRun == 0 && program.m_PhasesComplete && program.m_BorrowsChecked,
            "next valid edit after borrow cancellation did not match a fresh check");
    const auto k_Clean = Checked(k_NextEdit);
    const auto k_ProgHash = InterfaceSurfaceHash(program, 1);
    const auto k_CleanHash = InterfaceSurfaceHash(k_Clean, 1);
    Require(InterfaceText(dependency.m_Module) == InterfaceText(k_Clean.m_Units[1]->m_Module) &&
                k_ProgHash.has_value() && k_CleanHash.has_value() && k_ProgHash->get() == k_CleanHash->get(),
            "post-cancellation edit has a different interface from a fresh check");
}

void TestItemPaths()
{
    const auto k_Program = Checked(k_Plain);
    Source report;
    auto& earlier = report.m_Diagnostics.emplace_back();
    earlier.m_Message = "util.value";
    auto& error = report.m_Diagnostics.emplace_back();
    error.m_Message = "util.value.method u.value app.main field.name /tmp/util.value";
    error.m_Related.emplace_back(Location{}, "also util.value");
    SpellItemPaths(k_Program, report, 1);
    Require(report.m_Diagnostics[0].m_Message == "util.value" &&
                error.m_Message == "util::value.method u::value app::main field.name "
                                   "/tmp/util.value" &&
                error.m_Related[0].second == "also util::value",
            "diagnostic path spelling changed outside item qualifiers");
}

void TestBorrowCheckedBitAfterDiagnostic()
{
    Program program;
    AddUnit(program, "module app; import util as u; fn main(){}");
    AddUnit(program, "module util; pub fn value():i32{var n:i32=1;let r=&n;n=2;return *r;}");
    program.m_Units.front()->m_Imports.emplace("u", 1);
    program.m_Order = {1, 0};
    Check(program, false);
    uint64_t work = 0;
    const bool k_FirstOk = TryCheckBorrows(program, work, false);
    Require(!k_FirstOk && !program.m_BorrowsChecked && !program.m_Units[0]->m_Source->m_Diagnostics.empty(),
            "CR-019: failing full borrow check must leave m_BorrowsChecked false");
    program.m_Units[0]->m_Source->m_Diagnostics.clear();
    program.m_Units[1]->m_Source->m_Diagnostics.clear();
    const bool k_RetryOk = TryCheckBorrows(program, work, true);
    Require(!k_RetryOk && !program.m_BorrowsChecked && !program.m_Units[0]->m_Source->m_Diagnostics.empty() &&
                program.m_Units[0]->m_Source->m_Diagnostics.front().m_Code == "E0202",
            "CR-019: root-only request after failed full check must rerun full borrow check");
}

void TestConstForRemovalIncompatible()
{
    Unit oldUnit;
    oldUnit.m_Storage = std::make_unique<Source>();
    oldUnit.m_Source = oldUnit.m_Storage.get();
    oldUnit.m_Source->m_Path = "util.agni";
    oldUnit.m_Source->m_Text = k_Plain;
    oldUnit.m_Module = Parse(*oldUnit.m_Source, Lex(*oldUnit.m_Source));
    {
        const AstArenaScope k_Scope(EnsureArena(oldUnit.m_Module).get());
        auto& oldBody = *oldUnit.m_Module.m_Functions.front().m_Body;
        auto cfor = MakeStmt();
        cfor->m_Kind = Stmt::Kind::ConstFor;
        oldBody.m_Statements.push_back(std::move(cfor));
    }
    Source newSrc{"util.agni", std::string(k_Plain), {}};
    const auto k_NewTokens = Lex(newSrc);
    const Module k_NewMod = Parse(newSrc, k_NewTokens);
    std::vector<size_t> replaceable;
    const bool k_Compatible = IsBodyOnlyCompatible(oldUnit, newSrc, k_NewMod, k_NewTokens, replaceable);
    Require(!k_Compatible && replaceable.empty(),
            "CR-246: removing const for from a body must not be body-only compatible");
}

void TestClosureEnvLayoutInvalidation()
{
    Program program;
    AddUnit(program, "module app; fn main(){}");
    program.m_Order = {0};
    Check(program, false);
    const std::string k_EnvKey = "app.closure$0";
    auto env = std::make_unique<Structure>();
    env->m_ModuleName = "app";
    env->m_Name = "closure$0";
    env->m_Type = Type{k_EnvKey};
    Structure* envPtr = env.get();
    program.m_ClosureEnvironments.push_back(std::move(env));
    (*program.m_Structures)[k_EnvKey] = envPtr;
    if (!program.m_NominalLayouts)
    {
        program.m_NominalLayouts = std::make_unique<StringUnorderedMap<StorageLayout>>();
    }
    if (!program.m_NominalDepths)
    {
        program.m_NominalDepths = std::make_unique<StringUnorderedMap<size_t>>();
    }
    (*program.m_NominalLayouts)[k_EnvKey] = StorageLayout{8, 8};
    (*program.m_NominalDepths)[k_EnvKey] = 1;
    ForgetRootChecking(program);
    Require(program.m_ClosureEnvironments.empty() && !program.m_Structures->contains(k_EnvKey) &&
                !program.m_NominalLayouts->contains(k_EnvKey) && !program.m_NominalDepths->contains(k_EnvKey),
            "CR-247: ForgetRootChecking must invalidate nominal layout and depth for removed closure environments");
}

void TestSynthReceiverViewFallback()
{
    constexpr std::string_view k_Old = "module util;\n"
                                       "pub interface Pick { fn pick(): i32; fn get(): i32 { return self.pick(); } }\n"
                                       "pub struct Pair: Pick { pub a: i32; pub b: i32; }\n"
                                       "pub fn Pair.pick(): i32 { return self.a; }\n";
    constexpr std::string_view k_New = "module util;\n"
                                       "pub interface Pick { fn pick(): i32; fn get(): i32 { return self.pick(); } }\n"
                                       "pub struct Pair: Pick { pub a: i32; pub b: i32; }\n"
                                       "pub fn Pair.pick(): i32 { return self.b; }\n";
    Program program;
    AddUnit(program, "module app; import util as u; fn main(){}");
    AddUnit(program, k_Old);
    program.m_Units.front()->m_Imports.emplace("u", 1);
    program.m_Order = {1, 0};
    Check(program, false);
    Require(program.m_Units[0]->m_Source->m_Diagnostics.empty() && program.m_Units[1]->m_Source->m_Diagnostics.empty(),
            "CR-022: fixture must check cleanly before recheck");
    uint64_t work = 0;
    CheckBorrows(program, work);
    Require(!program.m_Units[1]->m_Module.m_SynthesizedMethods.empty(),
            "CR-022: fixture must synthesize default interface method");
    const auto k_Outcome = Recheck(program, k_New);
    Require(k_Outcome.m_FallbackFull && !k_Outcome.m_Applied && program.m_Units[1]->m_Source->m_Text == k_Old,
            "CR-022: synthesized receiver view change must force fallback");
}

void TestFallbackClearsUnrolledRegistryGrowth()
{
    // Verify BodyRecheck rollback handles non-empty m_ClosureEnvironments/m_AsyncPolls cleanly.
    auto program = Checked(k_Plain);
    auto& fn = program.m_Units[1]->m_Module.m_Functions.front();
    auto fakeOp = std::make_unique<Structure>();
    fakeOp->m_ModuleName = "util";
    fakeOp->m_Name = "value$op";
    fakeOp->m_Type = Type{"util.value$op"};
    fakeOp->m_AsyncFn = &fn;
    Structure* opPtr = fakeOp.get();
    program.m_ClosureEnvironments.push_back(std::move(fakeOp));
    (*program.m_Structures)["util.value$op"] = opPtr;
    fn.m_AsyncOp = opPtr;
    const auto k_Outcome = Recheck(program, "module util; pub fn value():i32{return true;}");
    Require(!k_Outcome.m_Applied && k_Outcome.m_SyntaxOrCheckError && fn.m_AsyncOp == opPtr,
            "U-003: existing pre-edit async op pointer must remain intact after rollback");
}

} // namespace
} // namespace Agni

auto main() -> int
{
    Agni::TestBodyEdit();
    Agni::TestBodyStats();
    Agni::TestBatch();
    Agni::TestRollback();
    Agni::TestBorrowRollback();
    Agni::TestBorrowCancellation();
    Agni::TestFallback(Agni::k_Plain, "module util; pub fn value():u32{return 2;}");
    Agni::TestFallback(Agni::k_Plain, "module util; pub fn value():i32{return 2;");
    Agni::TestFallback("module util; pub const fn value():i32{return 1;}",
                       "module util; pub const fn value():i32{return 2;}");
    Agni::TestFallback("module util; pub fn value():i32=>1;", "module util; pub fn value():i32=>2;");
    Agni::TestFallback("module util; pub fn value<T>(a:T):T{return a;}",
                       "module util; pub fn value<T>(a:T):T{return move a;}");
    Agni::TestItemPaths();
    Agni::TestBorrowCheckedBitAfterDiagnostic();
    Agni::TestConstForRemovalIncompatible();
    Agni::TestClosureEnvLayoutInvalidation();
    Agni::TestSynthReceiverViewFallback();
    Agni::TestFallbackClearsUnrolledRegistryGrowth();
    return 0;
}
