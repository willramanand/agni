#include <exception>
#include <iostream>
#include <string_view>
#include <vector>

#include "checked_module.h"
#include "diagnostics/Recovery.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/check_program.h"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::Require;

void CheckEffects(std::string_view body,
                  const std::vector<RecordedEffect>& expected, bool tainted,
                  bool error = false) {
  BodySummaries summaries;
  Program program;
  program.units.push_back(testing::ParseModule(body, "test", false));
  program.order = {0};
  summaries.trace = true;
  summaries.read = false;
  summaries.Begin(program);
  program.body_summaries = &summaries;
  ClearThreadBail();
  check(program, false);
  const auto& diagnostics = program.units.at(0)->source->m_Diagnostics;
  const bool stopped = !diagnostics.empty();
  ClearThreadBail();
  Require(stopped == error && diagnostics.size() == (error ? 1u : 0u),
          "unexpected diagnostics during effect recording");
  Require(!error || diagnostics.front().m_Code == "E0100",
          "failed body had wrong error");
  Require(summaries.recorded.at(0) == expected,
          "effect order or type encoding changed");
  Require((summaries.tainted.at(0) != 0) == tainted,
          "summary eligibility changed");
  Require(!summaries.recording_plain && !summaries.replaying_effects &&
              !summaries.replay_effect && summaries.effect_scope_depth == 0 &&
              summaries.pending_effects.empty(),
          "effect scope escaped a body check");
}

void TestBodies() {
  CheckEffects("fn f(x:u64):u64{return x+1;}", {}, false);
  CheckEffects(
      "struct P<T:Copy>{a:T;} fn f(x:u64):u64{let p=P<u64>{a:x};return p.a;}",
      {{SummaryEffect::kTypeInstance, "S", "test.P", {"N3:u64"}}}, false);
  CheckEffects("fn f(x:u64):u64{let t=(x,x+1);return t.0+t.1;}",
               {{SummaryEffect::kTuple, "", "", {"N3:u64", "N3:u64"}}}, false);
  CheckEffects("fn f(x:u64):u64{let g=fn(y:u64):u64=>y+x;return g(1)+0;}", {},
               true);
  CheckEffects(
      "fn id<T:Copy>(x:T):T{return x;} struct P<T:Copy>{a:T;} fn "
      "f(x:u64):u64{let p=P<u64>{a:x};let t=(p,x+1);return id(t).0.a;}",
      {{SummaryEffect::kTypeInstance, "S", "test.P", {"N3:u64"}},
       {SummaryEffect::kTuple, "", "", {"GS6:test.P1:1N3:u64", "N3:u64"}},
       {SummaryEffect::kGenericCall,
        "crux_fn_test$id",
        "crux_fn_test$f",
        {"T1:2GS6:test.P1:1N3:u64N3:u64"}}},
      false);
  CheckEffects(
      "fn id<T:Copy>(x:T):T{return x;} fn f(x:u64):u64{let p=id(x);return "
      "missing;}",
      {}, true, true);
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestBodies();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
