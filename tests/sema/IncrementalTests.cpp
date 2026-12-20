#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "analysis/Recheck.hpp"
#include "base/Cancellation.hpp"
#include "borrow/Check.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/ItemPaths.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Interface.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "sema/body/RunStats.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

namespace Agni {
namespace {
constexpr std::string_view kPlain =
    "module util; pub fn value():i32{return 1;}";
void AddUnit(Program& program, std::string_view text) {
  auto& unit = *program.m_Units.emplace_back(std::make_unique<Unit>());
  unit.m_Storage = std::make_unique<Source>();
  unit.m_Source = unit.m_Storage.get();
  unit.m_Source->m_Text = text;
  const auto tokens = Lex(*unit.m_Source);
  unit.m_Module = Parse(*unit.m_Source, tokens);
  unit.m_Source->m_Path = unit.m_Module.m_Name + ".agni";
}

Program Checked(std::string_view dependency) {
  Program program;
  AddUnit(program, "module app; import util as u; fn main(){}");
  AddUnit(program, dependency);
  program.m_Units.front()->m_Imports.emplace("u", 1);
  program.m_Order = {1, 0};
  check(program, false);
  uint64_t work = 0;
  CheckBorrows(program, work);
  return program;
}

UnitBodyRecheckOutcome Recheck(Program& program, std::string_view text) {
  uint64_t work = 0;
  return RecheckNonRootBodies(program, {{1, std::string(text), {}}}, false,
                                 work);
}
void Require(bool value, const char* message) {
  if (!value) {
    throw std::runtime_error(message);
  }
}

void TestBodyStats() {
  Program program;
  AddUnit(program, "module app; fn main() {}");
  program.m_Order = {0};
  BodyCheckRunStats stats{8, 8, 8, 8, 8, 8};
  check(program, false, &stats);
  Require(stats.tasks == 0 && stats.workers == 1 && stats.fallbacks == 0 &&
              stats.deferred_waves == 0 && stats.unique_instances == 0 &&
              stats.deduped_instances == 0,
          "serial body counters retained another request's work");
}

void TestBatch() {
  Program program;
  AddUnit(program,
          "module app; import util as u; import extra as e; fn main(){}");
  AddUnit(program, kPlain);
  AddUnit(program, "module extra; pub fn other():i32{return 2;}");
  program.m_Units[0]->m_Imports.emplace("u", 1);
  program.m_Units[0]->m_Imports.emplace("e", 2);
  program.m_Order = {2, 1, 0};
  check(program, false);
  uint64_t work = 0;
  CheckBorrows(program, work);
  DirtyUnitInput first{1, "module util; pub fn value():i32{return 3;}", {}};
  DirtyUnitInput second{2, "module extra; pub fn other():i32{return 4;}", {}};
  first.m_ReadStat.emplace().m_Size = 100;
  second.m_ReadStat.emplace().m_Size = 200;
  program.m_Units[1]->m_Origin.m_DiskStamp.emplace().m_Size = kPlain.size();
  const auto* old_first = program.m_Units[1]->m_Source;
  const auto* old_second = program.m_Units[2]->m_Source;
  const auto reject = [&](const DirtyUnitInput& invalid) {
    const auto outcome =
        RecheckNonRootBodies(program, {first, invalid}, false, work);
    Require(outcome.m_FallbackFull && !outcome.m_Applied &&
                outcome.m_CheckedUnits.empty() &&
                program.m_Units[1]->m_Source == old_first &&
                program.m_Units[2]->m_Source == old_second &&
                program.m_Units[1]->m_Origin.m_DiskStamp &&
                program.m_Units[1]->m_Origin.m_DiskStamp->m_Size == kPlain.size() &&
                !program.m_Units[1]->m_Origin.m_ReadStat &&
                !program.m_Units[2]->m_Origin.m_ReadStat,
            "rejected batch installed a partial edit");
  };
  reject(first);
  reject({0, first.m_SourceText, {}});
  reject({3, second.m_SourceText, {}});
  reject({2, "module extra; pub fn other():i32{", {}});
  const auto outcome =
      RecheckNonRootBodies(program, {first, second}, false, work);
  Require(outcome.m_Applied &&
              outcome.m_CheckedUnits == std::vector<size_t>{2, 1} &&
              program.m_Units[1]->m_Source->m_Text == first.m_SourceText &&
              program.m_Units[2]->m_Source->m_Text == second.m_SourceText &&
              program.m_Units[1]->m_Origin.m_ReadStat == first.m_ReadStat &&
              program.m_Units[2]->m_Origin.m_ReadStat == second.m_ReadStat,
          "batch did not retain edit metadata or follow dependency order");
  Require(!program.m_Units[1]->m_Origin.m_DiskStamp,
          "replacement source retained a previous revision's editor stamp");
}

void TestBodyEdit() {
  auto program = Checked(kPlain);
  constexpr std::string_view kEdit =
      "module util; pub fn value():i32{return 2;}";
  const auto* root = program.m_Units.front()->m_Source;
  const auto result = Recheck(program, kEdit);
  Require(result.m_Applied && !result.m_FallbackFull &&
              !result.m_SyntaxOrCheckError &&
              result.m_CheckedUnits == std::vector<size_t>{1},
          "plain edit did not recheck only the dependency");
  const auto& unit = *program.m_Units[1];
  const auto& returned =
      unit.m_Module.m_Functions.at(0).m_Body->m_Statements.at(0)->m_Expr;
  Require(returned && returned->m_Constant && *returned->m_Constant == 2 &&
              unit.m_Source->m_Text == kEdit &&
              program.m_Units.front()->m_Source == root,
          "edit did not commit the checked body or replaced its importer");
  const auto clean = Checked(kEdit);
  const auto prog_hash = InterfaceSurfaceHash(program, 1);
  const auto clean_hash = InterfaceSurfaceHash(clean, 1);
  Require(
      InterfaceText(unit.m_Module) == InterfaceText(clean.m_Units[1]->m_Module) &&
          prog_hash.has_value() && clean_hash.has_value() &&
          prog_hash->get() == clean_hash->get(),
      "edited dependency has a different interface from a clean check");
}

void TestFallback(std::string_view old_text, std::string_view new_text) {
  auto program = Checked(old_text);
  const auto* source = program.m_Units[1]->m_Source;
  const auto before = InterfaceText(program.m_Units[1]->m_Module);
  const auto result = Recheck(program, new_text);
  Require(!result.m_Applied && result.m_FallbackFull &&
              !result.m_SyntaxOrCheckError && result.m_CheckedUnits.empty(),
          "incompatible edit did not request a full check");
  Require(program.m_Units[1]->m_Source == source && source->m_Text == old_text &&
              InterfaceText(program.m_Units[1]->m_Module) == before,
          "rejected candidate mutated the prior program");
}

void TestRollback() {
  auto program = Checked(kPlain);
  const auto result =
      Recheck(program, "module util; pub fn value():i32{return true;}");
  Require(!result.m_Applied && !result.m_FallbackFull &&
              result.m_SyntaxOrCheckError &&
              program.m_Units[1]->m_Source->m_Text == kPlain &&
              !program.m_Units[0]->m_Source->m_Diagnostics.empty(),
          "invalid body did not roll back and report its error");
}

void TestBorrowRollback() {
  auto program = Checked(kPlain);
  auto& dependency = *program.m_Units[1];
  const auto* original = dependency.m_Source;
  const auto* body = dependency.m_Module.m_Functions.front().m_Body.Get();
  auto& errors = program.m_Units.front()->m_Source->m_Diagnostics;
  constexpr std::string_view k_Invalid =
      "module util; pub fn value():i32{var n:i32=1;let r=&n;n=2;return *r;}";
  const auto k_Error = Recheck(program, k_Invalid);
  Require(k_Error.m_SyntaxOrCheckError && k_Error.m_FailedInBorrow &&
              !k_Error.m_FallbackFull && !k_Error.m_Applied &&
              errors.size() == 1 && errors.front().m_Code == "E0202" &&
              dependency.m_Source == original &&
              dependency.m_Module.m_Functions.front().m_Body.Get() == body &&
              program.m_PhasesComplete && program.m_BorrowsChecked,
          "borrow failure did not restore the checked dependency");
  errors.clear();
  const auto k_Limit = ErrorLimit();
  SetErrorLimit(1);
  const auto k_Fallback = Recheck(program, k_Invalid);
  SetErrorLimit(k_Limit);
  Require(k_Fallback.m_FallbackFull && !k_Fallback.m_SyntaxOrCheckError &&
              !k_Fallback.m_Applied && errors.empty() &&
              dependency.m_Source == original &&
              dependency.m_Module.m_Functions.front().m_Body.Get() == body,
          "borrow limit leaked candidate state into the full retry");
  Require(Recheck(program, "module util; pub fn value():i32{return 3;}").m_Applied &&
              errors.empty() && dependency.m_Source != original,
          "a corrected edit could not reuse the rolled-back program");
}

void TestBorrowCancellation() {
  auto program = Checked(kPlain);
  std::atomic<bool> cancel = false;
  bool endedChecking = false;
  bool cancelled = false;
  const CancellationScope k_Scope(&cancel);
  const PollObserver k_Observer([&] {
    if (program.m_BorrowRun) {
      endedChecking = program.m_CheckingPhase == Program::k_PhaseOther &&
                      !program.m_CheckingUnit && !program.m_RootRechecking;
      cancel.store(true);
    }
  });
  ClearThreadBail();
  (void)Recheck(program, "module util; pub fn value():i32{return 3;}");
  cancelled = CurrentThreadBail() == ThreadBailKind::Cancelled;
  ClearThreadBail();
  Require(cancelled && endedChecking && program.m_BorrowRun == 0 &&
              program.m_Units.front()->m_Source->m_Diagnostics.empty(),
          "borrow cancellation crossed a live semantic scope or became a diagnostic");
}

void TestItemPaths() {
  auto program = Checked(kPlain);
  Source report;
  auto& earlier = report.m_Diagnostics.emplace_back();
  earlier.m_Message = "util.value";
  auto& error = report.m_Diagnostics.emplace_back();
  error.m_Message =
      "util.value.method u.value app.main field.name /tmp/util.value";
  error.m_Related.emplace_back(Location{}, "also util.value");
  SpellItemPaths(program, report, 1);
  Require(report.m_Diagnostics[0].m_Message == "util.value" &&
              error.m_Message ==
                  "util::value.method u::value app::main field.name "
                  "/tmp/util.value" &&
              error.m_Related[0].second == "also util::value",
          "diagnostic path spelling changed outside item qualifiers");
}

}  // namespace
}  // namespace Agni

int main() {
  try {
    Agni::TestBodyEdit();
    Agni::TestBodyStats();
    Agni::TestBatch();
    Agni::TestRollback();
    Agni::TestBorrowRollback();
    Agni::TestBorrowCancellation();
    Agni::TestFallback(Agni::kPlain,
                       "module util; pub fn value():u32{return 2;}");
    Agni::TestFallback(Agni::kPlain,
                       "module util; pub fn value():i32{return 2;");
    Agni::TestFallback("module util; pub const fn value():i32{return 1;}",
                       "module util; pub const fn value():i32{return 2;}");
    Agni::TestFallback("module util; pub fn value():i32=>1;",
                       "module util; pub fn value():i32=>2;");
    Agni::TestFallback("module util; pub fn value<T>(a:T):T{return a;}",
                       "module util; pub fn value<T>(a:T):T{return move a;}");
    Agni::TestItemPaths();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
