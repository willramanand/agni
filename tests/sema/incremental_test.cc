#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "analysis/recheck.h"
#include "borrow/check.h"
#include "diagnostics/diagnostic.h"
#include "diagnostics/item_paths.h"
#include "model/ast.h"
#include "model/interface.h"
#include "model/module.h"
#include "model/program.h"
#include "model/unit.h"
#include "model/wide_constant.h"
#include "sema/check_program.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"

namespace crux {
namespace {
constexpr std::string_view kPlain =
    "module util; pub fn value():i32{return 1;}";
void AddUnit(Program& program, std::string_view text) {
  auto& unit = *program.units.emplace_back(std::make_unique<Unit>());
  unit.storage = std::make_unique<Source>();
  unit.source = unit.storage.get();
  unit.source->text = text;
  const auto tokens = lex(*unit.source);
  unit.module = parse(*unit.source, tokens);
  unit.source->path = unit.module.name + ".agni";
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
              unit.source->text == kEdit &&
              program.units.front()->source == root,
          "edit did not commit the checked body or replaced its importer");
  const auto clean = Checked(kEdit);
  Require(
      interface_text(unit.module) == interface_text(clean.units[1]->module) &&
          interface_surface_hash(program, 1) ==
              interface_surface_hash(clean, 1),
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
  Require(program.units[1]->source == source && source->text == old_text &&
              interface_text(program.units[1]->module) == before,
          "rejected candidate mutated the prior program");
}

void TestRollback() {
  auto program = Checked(kPlain);
  const auto result =
      Recheck(program, "module util; pub fn value():i32{return true;}");
  Require(!result.applied && !result.fallback_full &&
              result.syntax_or_check_error &&
              program.units[1]->source->text == kPlain &&
              !program.units[0]->source->diagnostics.empty(),
          "invalid body did not roll back and report its error");
}

void TestItemPaths() {
  auto program = Checked(kPlain);
  Source report;
  auto& earlier = report.diagnostics.emplace_back();
  earlier.message = "util.value";
  auto& error = report.diagnostics.emplace_back();
  error.message =
      "util.value.method u.value app.main field.name /tmp/util.value";
  error.related.emplace_back(Location{}, "also util.value");
  spell_item_paths(program, report, 1);
  Require(report.diagnostics[0].message == "util.value" &&
              error.message ==
                  "util::value.method u::value app::main field.name "
                  "/tmp/util.value" &&
              error.related[0].second == "also util::value",
          "diagnostic path spelling changed outside item qualifiers");
}

}  // namespace
}  // namespace crux

int main() {
  try {
    crux::TestBodyEdit();
    crux::TestRollback();
    crux::TestFallback(crux::kPlain,
                       "module util; pub fn value():u32{return 2;}");
    crux::TestFallback(crux::kPlain,
                       "module util; pub fn value():i32{return 2;");
    crux::TestFallback("module util; pub const fn value():i32{return 1;}",
                       "module util; pub const fn value():i32{return 2;}");
    crux::TestFallback("module util; pub fn value():i32=>1;",
                       "module util; pub fn value():i32=>2;");
    crux::TestFallback("module util; pub fn value<T>(a:T):T{return a;}",
                       "module util; pub fn value<T>(a:T):T{return move a;}");
    crux::TestItemPaths();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
