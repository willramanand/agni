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
#include "sema/body/run_stats.h"
#include "sema/check_program.h"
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
  auto& unit = *program.units.emplace_back(std::make_unique<Unit>());
  unit.storage = std::make_unique<Source>();
  unit.source = unit.storage.get();
  unit.source->m_Text = text;
  const auto tokens = Lex(*unit.source);
  unit.module = Parse(*unit.source, tokens);
  unit.source->m_Path = unit.module.name + ".agni";
}

Program Checked(std::string_view dependency) {
  Program program;
  AddUnit(program, "module app; import util as u; fn main(){}");
  AddUnit(program, dependency);
  program.units.front()->imports.emplace("u", 1);
  program.order = {1, 0};
  check(program, false);
  uint64_t work = 0;
  check_borrows(program, work);
  return program;
}

UnitBodyRecheckOutcome Recheck(Program& program, std::string_view text) {
  uint64_t work = 0;
  return recheck_non_root_bodies(program, {{1, std::string(text), {}}}, false,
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
  program.order = {0};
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
  program.units[0]->imports.emplace("u", 1);
  program.units[0]->imports.emplace("e", 2);
  program.order = {2, 1, 0};
  check(program, false);
  uint64_t work = 0;
  check_borrows(program, work);
  DirtyUnitInput first{1, "module util; pub fn value():i32{return 3;}", {}};
  DirtyUnitInput second{2, "module extra; pub fn other():i32{return 4;}", {}};
  first.read_stat.emplace().m_Size = 100;
  second.read_stat.emplace().m_Size = 200;
  program.units[1]->origin.m_DiskStamp.emplace().m_Size = kPlain.size();
  const auto* old_first = program.units[1]->source;
  const auto* old_second = program.units[2]->source;
  const auto reject = [&](const DirtyUnitInput& invalid) {
    const auto outcome =
        recheck_non_root_bodies(program, {first, invalid}, false, work);
    Require(outcome.fallback_full && !outcome.applied &&
                outcome.checked_units.empty() &&
                program.units[1]->source == old_first &&
                program.units[2]->source == old_second &&
                program.units[1]->origin.m_DiskStamp &&
                program.units[1]->origin.m_DiskStamp->m_Size == kPlain.size() &&
                !program.units[1]->origin.m_ReadStat &&
                !program.units[2]->origin.m_ReadStat,
            "rejected batch installed a partial edit");
  };
  reject(first);
  reject({0, first.source_text, {}});
  reject({3, second.source_text, {}});
  reject({2, "module extra; pub fn other():i32{", {}});
  const auto outcome =
      recheck_non_root_bodies(program, {first, second}, false, work);
  Require(outcome.applied &&
              outcome.checked_units == std::vector<size_t>{2, 1} &&
              program.units[1]->source->m_Text == first.source_text &&
              program.units[2]->source->m_Text == second.source_text &&
              program.units[1]->origin.m_ReadStat == first.read_stat &&
              program.units[2]->origin.m_ReadStat == second.read_stat,
          "batch did not retain edit metadata or follow dependency order");
  Require(!program.units[1]->origin.m_DiskStamp,
          "replacement source retained a previous revision's editor stamp");
}

void TestBodyEdit() {
  auto program = Checked(kPlain);
  constexpr std::string_view kEdit =
      "module util; pub fn value():i32{return 2;}";
  const auto* root = program.units.front()->source;
  const auto result = Recheck(program, kEdit);
  Require(result.applied && !result.fallback_full &&
              !result.syntax_or_check_error &&
              result.checked_units == std::vector<size_t>{1},
          "plain edit did not recheck only the dependency");
  const auto& unit = *program.units[1];
  const auto& returned =
      unit.module.functions.at(0).body->statements.at(0)->expr;
  Require(returned && returned->constant && *returned->constant == 2 &&
              unit.source->m_Text == kEdit &&
              program.units.front()->source == root,
          "edit did not commit the checked body or replaced its importer");
  const auto clean = Checked(kEdit);
  const auto prog_hash = interface_surface_hash(program, 1);
  const auto clean_hash = interface_surface_hash(clean, 1);
  Require(
      interface_text(unit.module) == interface_text(clean.units[1]->module) &&
          prog_hash.has_value() && clean_hash.has_value() &&
          prog_hash->get() == clean_hash->get(),
      "edited dependency has a different interface from a clean check");
}

void TestFallback(std::string_view old_text, std::string_view new_text) {
  auto program = Checked(old_text);
  const auto* source = program.units[1]->source;
  const auto before = interface_text(program.units[1]->module);
  const auto result = Recheck(program, new_text);
  Require(!result.applied && result.fallback_full &&
              !result.syntax_or_check_error && result.checked_units.empty(),
          "incompatible edit did not request a full check");
  Require(program.units[1]->source == source && source->m_Text == old_text &&
              interface_text(program.units[1]->module) == before,
          "rejected candidate mutated the prior program");
}

void TestRollback() {
  auto program = Checked(kPlain);
  const auto result =
      Recheck(program, "module util; pub fn value():i32{return true;}");
  Require(!result.applied && !result.fallback_full &&
              result.syntax_or_check_error &&
              program.units[1]->source->m_Text == kPlain &&
              !program.units[0]->source->m_Diagnostics.empty(),
          "invalid body did not roll back and report its error");
}

void TestBorrowRollback() {
  auto program = Checked(kPlain);
  auto& dependency = *program.units[1];
  const auto* original = dependency.source;
  const auto* body = dependency.module.functions.front().body.get();
  auto& errors = program.units.front()->source->m_Diagnostics;
  constexpr std::string_view k_Invalid =
      "module util; pub fn value():i32{var n:i32=1;let r=&n;n=2;return *r;}";
  const auto k_Error = Recheck(program, k_Invalid);
  Require(k_Error.syntax_or_check_error && k_Error.failed_in_borrow &&
              !k_Error.fallback_full && !k_Error.applied &&
              errors.size() == 1 && errors.front().m_Code == "E0202" &&
              dependency.source == original &&
              dependency.module.functions.front().body.get() == body &&
              program.phases_complete && program.borrows_checked,
          "borrow failure did not restore the checked dependency");
  errors.clear();
  const auto k_Limit = ErrorLimit();
  SetErrorLimit(1);
  const auto k_Fallback = Recheck(program, k_Invalid);
  SetErrorLimit(k_Limit);
  Require(k_Fallback.fallback_full && !k_Fallback.syntax_or_check_error &&
              !k_Fallback.applied && errors.empty() &&
              dependency.source == original &&
              dependency.module.functions.front().body.get() == body,
          "borrow limit leaked candidate state into the full retry");
  Require(Recheck(program, "module util; pub fn value():i32{return 3;}").applied &&
              errors.empty() && dependency.source != original,
          "a corrected edit could not reuse the rolled-back program");
}

void TestBorrowCancellation() {
  auto program = Checked(kPlain);
  std::atomic<bool> cancel = false;
  bool endedChecking = false;
  bool cancelled = false;
  const CancellationScope k_Scope(&cancel);
  const PollObserver k_Observer([&] {
    if (program.borrow_run) {
      endedChecking = program.checking_phase == Program::phase_other &&
                      !program.checking_unit && !program.root_rechecking;
      cancel.store(true);
    }
  });
  ClearThreadBail();
  (void)Recheck(program, "module util; pub fn value():i32{return 3;}");
  cancelled = CurrentThreadBail() == ThreadBailKind::Cancelled;
  ClearThreadBail();
  Require(cancelled && endedChecking && program.borrow_run == 0 &&
              program.units.front()->source->m_Diagnostics.empty(),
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
