#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "checked_module.h"
#include "model/body_effects.h"
#include "model/body_summaries.h"
#include "model/body_summary.h"
#include "model/program.h"
#include "model/summary_stale.h"
#include "model/unit.h"
#include "sema/check_program.h"

namespace crux {
namespace {
using testing::Require;

constexpr std::string_view kBody =
    "fn id<T:Copy>(x:T):T{return x;} struct P<T:Copy>{a:T;} fn "
    "f(x:u64):u64{let p=P<u64>{a:x};let t=(p,x+1);return id(t).0.a;}";
Program Fresh(BodySummaries& summaries) {
  Program program;
  program.units.push_back(testing::ParseModule(kBody, "test", false));
  program.order = {0};
  summaries.Begin(program);
  program.body_summaries = &summaries;
  return program;
}
UnitSummary Record() {
  BodySummaries summaries;
  summaries.read = false;
  auto program = Fresh(summaries);
  check(program, false);
  UnitSummary entry;
  entry.predict = summaries.predict.at(0);
  entry.effects = summaries.recorded.at(0);
  SummaryFunction function;
  function.index = 1;
  function.name = program.units[0]->module.functions[1].link_name;
  entry.functions.push_back(std::move(function));
  Require(entry.effects.size() == 3, "fixture did not capture all effects");
  return entry;
}
void Replay(const UnitSummary& entry, bool expect_stale) {
  BodySummaries summaries;
  summaries.loaded.units.push_back(entry);
  summaries.Index();
  auto program = Fresh(summaries);
  bool stale = false;
  try {
    check(program, false);
  } catch (const SummaryStale&) {
    stale = true;
  }
  Require(stale == expect_stale, "wrong replay result");
  Require(!summaries.replay_effect && !summaries.replaying_effects,
          "escaped replay hook");
  const auto& functions = program.units[0]->module.functions;
  Require(functions.at(1).summary_skipped == !expect_stale, "wrong body skip");
  if (!expect_stale) {
    Require(summaries.recorded.at(0) == entry.effects,
            "replay changed record order or duplicated effects");
    const auto& calls =
        summaries.replayed_fn_instance_calls.at(&functions.at(1));
    Require(calls.size() == 1 && calls[0]->generic == &functions.at(0) &&
                calls[0]->args.size() == 1 && calls[0]->args[0].is_tuple_type(),
            "generic call owner or argument changed");
  }
}
void TestReplay() {
  const auto entry = Record();
  Replay(entry, false);
  auto changed = entry;
  changed.effects.at(2).args[0] = "N3:u64junk";
  Replay(changed, true);
  changed = entry;
  changed.effects.at(2).member = "missing";
  Replay(changed, true);
  changed = entry;
  changed.effects.at(2).args[0] = "N2:00";
  Replay(changed, true);
  changed = entry;
  changed.effects.at(1).args[1] = "N5:ghost";
  Replay(changed, true);
  changed = entry;
  changed.effects.at(1).args[0] =
      std::string(kSummaryEffectDepthLimit + 1, 'P') + "N3:u64";
  Replay(changed, true);
  changed = entry;
  changed.effects.at(0).member = "test.Unknown";
  Replay(changed, true);
  changed = entry;
  changed.effects.at(0).args.clear();
  Replay(changed, true);
}
}  // namespace
}  // namespace crux
int main() {
  try {
    crux::TestReplay();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
