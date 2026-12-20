#include <cstddef>
#include <exception>
#include <iostream>
#include <string_view>

#include "checked_module.h"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::CheckModule;
using testing::Require;

void Reject(std::string_view body, std::string_view code,
            std::string_view message, size_t start, size_t end,
            std::string_view rule = {}) {
  const auto program = CheckModule(body, true);
  const auto& error = program.units[0]->source->m_Diagnostics.at(0);
  Require(error.m_Code == code && error.m_Message == message &&
              error.m_Span.m_Start == start && error.m_Span.m_End == end,
          "conformance diagnostic changed");
  Require(rule.empty() || (error.m_Facts && error.m_Facts->m_Rule == rule),
          "marker diagnostic rule changed");
}
void TestRejections() {
  Reject("struct H<T>{v:T;} fn H<T>.m(self:&Self) {}", "E0419",
         "parameters come from `struct H<T>`; write `fn H.m`", 35, 38);
  Reject("struct P impl Share{a:i32;}", "E0863",
         "'Share' is inferred from the type's parts; a type whose invariant "
         "makes it safe anyway writes `impl unsafe Share` with a `///` comment "
         "stating that invariant",
         27, 32, "marker.inferred");
  Reject("struct P impl unsafe Transfer{p:u8*;}", "E0863",
         "`impl unsafe Transfer` on 'P' needs a `///` comment directly above "
         "the declaration stating the invariant that makes it Transfer",
         27, 42, "marker.missing-invariant");
  Reject("struct A<T>{p:T*?;}\n/// Invariant.\nA<T:Copy> impl unsafe Share;",
         "E0863",
         "a marker statement bounds its parameters by `Share` / `Transfer` / "
         "`ReloadSafe` only; 'T: Copy' is not a marker condition",
         50, 51, "marker.invalid-condition");
  Reject("struct A<T>{p:T*?;}\n/// Invariant.\nA<i32> impl unsafe Share;",
         "E0863",
         "a capability statement names the type's parameters as declared: 'T', "
         "not 'i32' (a head is every instance, not one type argument)",
         50, 53, "marker.parameter-name");
  Reject("struct A<T>{p:T*?;}\n/// Invariant.\nA<u8*> impl unsafe Share;",
         "E0863",
         "a capability statement names the type's parameters (`Wrap<T: Copy> "
         "impl Copy;`), not type arguments",
         48, 54, "marker.concrete-arguments");
  Reject("struct P {a:i32;} P impl Plain;", "E0832",
         "'P' is private; `Plain` is inferred privately and only `pub` types "
         "declare `impl Plain`",
         38, 43);
  Reject("interface Shape {} struct P {} P impl Shape;", "E0415",
         "conformance statement for P in its own module; list it on the "
         "declaration: `struct P impl Shape { .. }`",
         51, 56);
}
void TestConditionalMarker() {
  const auto guarded = CheckModule(
      "struct A<T>{p:T*?;}\n/// Invariant.\nA<T:Share> impl unsafe Share;");
  const auto& record = guarded.units[0]->module.structures.at(0);
  Require(record.unsafe_share && record.share_needs.size() == 1 &&
              record.share_needs.at(0) == marker_need_share,
          "marker condition lost its parameter");
  const auto plain = CheckModule("pub struct P impl Plain {pub a:u32;}");
  Require(plain.units[0]->module.structures.at(0).promised_plain,
          "Plain promise was lost");
}
void TestStatementMethods() {
  const auto shared = CheckModule(
      "interface Score {fn score(self:&Self):i32;} interface Other {fn "
      "score(self:&Self):i32;} bool impl Score; bool impl Other; fn "
      "bool.score(self:&bool):i32{return 1;}");
  const auto& module = shared.units[0]->module;
  const auto& method = module.functions.at(0);
  Require(module.statement_records.size() == 2 &&
              method.conformance_statement == 0 &&
              method.also_implements.size() == 1 &&
              method.also_implements.at(0) == 1,
          "unqualified method should meet both requirements");
  const auto explicit_methods = CheckModule(
      "interface Score {fn score(self:&Self):i32;} interface Other {fn "
      "score(self:&Self):i32;} bool impl Score; bool impl Other; fn "
      "bool.Score.score(self:&bool):i32{return 1;} fn "
      "bool.Other.score(self:&bool):i32{return 2;}");
  const auto& functions = explicit_methods.units[0]->module.functions;
  Require(functions.at(0).conformance_statement == 0 &&
              functions.at(1).conformance_statement == 1 &&
              functions.at(0).also_implements.empty() &&
              functions.at(1).also_implements.empty(),
          "qualified methods claimed the same requirement");
  const auto alias = CheckModule(
      "interface Score {fn score(self:&Self):i32;} type X = bool; bool impl "
      "Score; fn X.Score.score(self:&bool):i32{return 2;}");
  Require(alias.units[0]->module.functions.at(0).conformance_statement == 0,
          "alias owner did not match canonical target");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestRejections();
    Agni::TestConditionalMarker();
    Agni::TestStatementMethods();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
