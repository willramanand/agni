#include "sema/lookup_diagnostics.h"

#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <utility>

#include "checked_module.h"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/arena.h"
#include "model/ast.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/context.h"
#include "sema/types/layout_queries.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {
namespace {
using testing::Require;
void TestLookup() {
  auto program = testing::CheckModule("");
  auto& unit = *program.units.front();
  auto& source = *unit.source;
  source.text = "module test;\r\nArrayList String Vec";
  const CheckIndex index(program);
  const auto diagnose = [&](const std::string& name,
                            const std::string& written) -> const Diagnostic& {
    const auto at = source.text.find(name);
    ClearThreadBail();
    FailLookup(program, unit, name, {at, at + name.size()},
               MissingLookup::kType, written);
    Require(CurrentThreadBail() == ThreadBailKind::kStop,
            "lookup did not record stop bail");
    ClearThreadBail();
    return source.diagnostics.back();
  };
  const auto& unknown = diagnose("ArrayList", "");
  Require(unknown.code == "E0100" && unknown.facts &&
              unknown.facts->place == "ArrayList" &&
              unknown.facts->rule == "resolution.unknown-type" &&
              unknown.facts->origin.at(0).location.bytes.start == 7,
          "lookup lost name or module origin");
  const auto& fix = unknown.facts->reviews.at(0);
  Require(
      fix.file == source.path &&
          fix.original_sha256 == index.EditHash(source) &&
          fix.edits.at(0).first.start == 12 &&
          fix.edits.at(0).second == "\r\nimport std::collection::ArrayList;",
      "reviewed facade edit changed its snapshot, scope or line ending");
  const auto& qualified = diagnose("String", "other.String");
  Require(qualified.facts && qualified.facts->place == "other.String" &&
              qualified.facts->reviews.empty(),
          "qualified lookup offered an unrelated import");
  const auto& foreign = diagnose("Vec", "");
  Require(foreign.related.size() == 1 &&
              foreign.related[0].second.find("ArrayList") != std::string::npos,
          "foreign language spelling did not suggest the Agni type");
}
void TestPath() {
  Source source;
  source.text = "m::Box<u32>.make";
  Expr call;
  call.text = "m.Box.make";
  call.span = {0, source.text.size()};
  call.type_args_on_type = true;
  auto arguments = std::make_shared<TypeArguments>(1);
  arguments->front().span = {7, 10};
  call.type_args = arguments;
  const Span name = GenericNameSpan(source, call);
  Require(GenericPath(call) == "m.Box" && name.start == 3 && name.end == 6,
          "generic call diagnostic did not isolate the type identifier");
  arguments->front().resolved = true;
  Require(GenericNameSpan(source, call).end == source.text.size(),
          "synthesized argument used a written span");
  Require(!BuiltinArgumentError(call, 1, 0) &&
              std::string(BuiltinArgumentError(call, 2)) == "E0127",
          "builtin arity changed");
  arguments->front().value = std::make_shared<Expr>();
  Require(std::string(BuiltinArgumentError(call, 1)) == "E0102",
          "a value in a type slot was accepted");
}
void TestLayout() {
  auto program = testing::CheckModule(
      "struct Inner{a:u32;b:u32;} struct Outer{pad:u32;inner:Inner;} fn "
      "size_of(){}");
  auto& unit = *program.units.front();
  Expr call;
  call.kind = Expr::Call;
  call.text = "size_of";
  Require(ModuleShadowsName(unit, call.text) &&
              !LayoutQueryName(program, unit, call),
          "local function was interpreted as an implicit builtin");
  auto first = make_expr();
  first->kind = Expr::Variant;
  first->text = ".inner";
  auto step = make_expr();
  step->kind = Expr::Member;
  step->text = "b";
  step->args.push_back(std::move(first));
  call.args.push_back(std::move(step));
  Require(OffsetPath(program, unit, Type{"test.Outer"}, call) == 8,
          "nested layout lost one record offset");
  call.args.front()->text = "missing";
  ClearThreadBail();
  OffsetPath(program, unit, Type{"test.Outer"}, call);
  const bool rejected = CurrentThreadBail() == ThreadBailKind::kStop;
  ClearThreadBail();
  Require(rejected && unit.source->diagnostics.back().code == "E0834",
          "unknown field accepted in layout query");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestLookup();
    Agni::TestPath();
    Agni::TestLayout();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
