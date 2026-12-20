#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <vector>

#include "checked_module.h"
#include "model/body_summaries.h"
#include "model/program.h"
#include "model/unit.h"
#include "sema/body/schedule.h"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::Require;
void TestBatches() {
  BodySummaries summaries;
  Program program;
  for (size_t i = 0; i < 6; ++i) {
    program.units.push_back(std::make_unique<Unit>());
  }
  program.units[1]->imports["a"] = 3;
  program.units[4]->imports["b"] = 2;
  program.units[0]->imports["c"] = 3;
  program.units[0]->imported_symbols["f"].unit = 4;
  program.units[3]->imports["self"] = 3;
  program.units[3]->imports["absent"] = 5;
  program.units[2]->imported_symbols["omitted"].unit = 5;
  program.units[2]->imported_symbols["missing"].unit = 6;
  const std::vector<size_t> order{3, 2, 4, 1, 0};
  using Batches = std::vector<std::vector<size_t>>;
  Require(PlanBodyBatches(program, order) == Batches{order},
          "no-summary pass changed loader order");
  program.body_summaries = &summaries;
  Require(PlanBodyBatches(program, order) == Batches{{3, 2}, {4, 1}, {0}},
          "wrong level or unstable import order");
  Require(PlanBodyBatches(program, {}) == Batches{{}},
          "empty order lost empty batch");
}
void TestCapture() {
  Source source;
  source.diagnostics.emplace_back().code = "old";
  source.warnings.emplace_back().code = "early";
  source.diagnostics.emplace_back().code = "d1";
  source.diagnostics.emplace_back().code = "d2";
  source.warnings.emplace_back().code = "w1";
  UnitPrefixCapture prefix;
  prefix.stopped = true;
  prefix.Detach(source, 1, 1);
  Require(source.diagnostics.size() == 1 && source.warnings.size() == 1 &&
              source.diagnostics[0].code == "old" &&
              source.warnings[0].code == "early",
          "prefix consumed earlier diagnostics");
  source.diagnostics.emplace_back().code = "mid";
  prefix.Restore(source);
  Require(
      prefix.stopped && !prefix.entered && source.diagnostics.size() == 4 &&
          source.warnings.size() == 2 && source.diagnostics[1].code == "mid" &&
          source.diagnostics[2].code == "d1" &&
          source.diagnostics[3].code == "d2" && source.warnings[1].code == "w1",
      "prefix lost diagnostics or stop state");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestBatches();
    Agni::TestCapture();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
