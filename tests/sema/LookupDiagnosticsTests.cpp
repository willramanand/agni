#include "sema/LookupDiagnostics.hpp"

#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <utility>

#include "CheckedModule.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/Context.hpp"
#include "sema/types/LayoutQueries.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {
namespace {
using testing::Require;
void TestLookup() {
  auto program = testing::CheckModule("");
  auto& unit = *program.m_Units.front();
  auto& source = *unit.m_Source;
  source.m_Text = "module test;\r\nArrayList String Vec";
  const CheckIndex index(program);
  const auto diagnose = [&](const std::string& name,
                            const std::string& written) -> const Diagnostic& {
    const auto at = source.m_Text.find(name);
    ClearThreadBail();
    FailLookup(program, unit, name, {at, at + name.size()},
               MissingLookup::kType, written);
    Require(CurrentThreadBail() == ThreadBailKind::Stop,
            "lookup did not record stop bail");
    ClearThreadBail();
    return source.m_Diagnostics.back();
  };
  const auto& unknown = diagnose("ArrayList", "");
  Require(unknown.m_Code == "E0100" && unknown.m_Facts &&
              unknown.m_Facts->m_Place == "ArrayList" &&
              unknown.m_Facts->m_Rule == "resolution.unknown-type" &&
              unknown.m_Facts->m_Origin.at(0).m_Location.m_Bytes.m_Start == 7,
          "lookup lost name or module origin");
  const auto& fix = unknown.m_Facts->m_Reviews.at(0);
  Require(
      fix.m_File == source.m_Path &&
          fix.m_OriginalSha256 == index.EditHash(source) &&
          fix.m_Edits.at(0).first.m_Start == 12 &&
          fix.m_Edits.at(0).second == "\r\nimport std::collection::ArrayList;",
      "reviewed facade edit changed its snapshot, scope or line ending");
  const auto& qualified = diagnose("String", "other.String");
  Require(qualified.m_Facts && qualified.m_Facts->m_Place == "other.String" &&
              qualified.m_Facts->m_Reviews.empty(),
          "qualified lookup offered an unrelated import");
  const auto& foreign = diagnose("Vec", "");
  Require(foreign.m_Related.size() == 1 &&
              foreign.m_Related[0].second.find("ArrayList") != std::string::npos,
          "foreign language spelling did not suggest the Agni type");
}
void TestPath() {
  Source source;
  source.m_Text = "m::Box<u32>.make";
  Expr call;
  call.m_Text = "m.Box.make";
  call.m_Span = {0, source.m_Text.size()};
  call.m_TypeArgsOnType = true;
  auto arguments = std::make_shared<TypeArguments>(1);
  arguments->front().m_Span = {7, 10};
  call.m_TypeArgs = arguments;
  const Span name = GenericNameSpan(source, call);
  Require(GenericPath(call) == "m.Box" && name.m_Start == 3 && name.m_End == 6,
          "generic call diagnostic did not isolate the type identifier");
  arguments->front().m_Resolved = true;
  Require(GenericNameSpan(source, call).m_End == source.m_Text.size(),
          "synthesized argument used a written span");
  Require(!BuiltinArgumentError(call, 1, 0) &&
              std::string(BuiltinArgumentError(call, 2)) == "E0127",
          "builtin arity changed");
  arguments->front().m_Value = std::make_shared<Expr>();
  Require(std::string(BuiltinArgumentError(call, 1)) == "E0102",
          "a value in a type slot was accepted");
}
void TestLayout() {
  auto program = testing::CheckModule(
      "struct Inner{a:u32;b:u32;} struct Outer{pad:u32;inner:Inner;} fn "
      "size_of(){}");
  auto& unit = *program.m_Units.front();
  Expr call;
  call.m_Kind = Expr::Kind::Call;
  call.m_Text = "size_of";
  Require(ModuleShadowsName(unit, call.m_Text) &&
              !LayoutQueryName(program, unit, call),
          "local function was interpreted as an implicit builtin");
  auto first = MakeExpr();
  first->m_Kind = Expr::Kind::Variant;
  first->m_Text = ".inner";
  auto step = MakeExpr();
  step->m_Kind = Expr::Kind::Member;
  step->m_Text = "b";
  step->m_Args.push_back(std::move(first));
  call.m_Args.push_back(std::move(step));
  Require(OffsetPath(program, unit, Type{"test.Outer"}, call) == 8,
          "nested layout lost one record offset");
  call.m_Args.front()->m_Text = "missing";
  ClearThreadBail();
  OffsetPath(program, unit, Type{"test.Outer"}, call);
  const bool rejected = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(rejected && unit.m_Source->m_Diagnostics.back().m_Code == "E0834",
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
