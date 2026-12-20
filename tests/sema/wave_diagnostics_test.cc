#include "sema/body/wave_diagnostics.h"

#include <exception>
#include <iostream>
#include <memory>
#include <vector>

#include "checked_module.h"
#include "diagnostics/Diagnostic.hpp"
#include "model/program.h"
#include "model/unit.h"
#include "sema/body/worker_outcome.h"
#include "source/SourceFile.hpp"
namespace Agni {
namespace {
using testing::Require;
void TestWave() {
  Program program;
  program.units.push_back(testing::ParseModule("", "root", false));
  program.units.push_back(testing::ParseModule("", "lib", false));
  program.units.push_back(std::make_unique<Unit>());
  program.units.emplace_back();
  auto& root = *program.units[0]->source;
  auto& lib = *program.units[1]->source;
  root.diagnostics.emplace_back().code = "baseline";
  lib.warnings.emplace_back().code = "earlier";
  WaveDiagnostics wave(program);
  root.diagnostics.emplace_back().code = "first";
  root.diagnostics.emplace_back().code = "second";
  root.diagnostics.emplace_back().code = "third";
  root.warnings.emplace_back().code = "warn";
  lib.diagnostics.emplace_back().code = "other";
  lib.warnings.emplace_back().code = "extra";
  std::vector<Diagnostic> diagnostics;
  std::vector<Diagnostic> warnings;
  WorkerOutcome slot;
  slot.diag_count = 2;
  wave.AssignSlot(0, slot, diagnostics, warnings);
  Require(diagnostics.size() == 2 && diagnostics[0].code == "first" &&
              diagnostics[1].code == "second" && warnings.empty(),
          "first slot lost order");
  slot.diag_count = 1;
  slot.warn_count = 1;
  wave.AssignSlot(1, slot, diagnostics, warnings);
  Require(diagnostics.size() == 1 && diagnostics.front().code == "other" &&
              warnings.size() == 1 && warnings.front().code == "extra",
          "unit cursors interfered");
  wave.AssignSlot(0, slot, diagnostics, warnings);
  Require(
      diagnostics.front().code == "third" && warnings.front().code == "warn",
      "second slot lost offset");
  wave.AssignSlot(0, slot, diagnostics, warnings);
  wave.AssignSlot(2, slot, diagnostics, warnings);
  Require(
      diagnostics.front().code == "third" && warnings.front().code == "warn",
      "empty range changed slot");
  wave.RestoreSources();
  Require(root.diagnostics.size() == 1 &&
              root.diagnostics.front().code == "baseline" &&
              root.warnings.empty() && lib.diagnostics.empty() &&
              lib.warnings.size() == 1 &&
              lib.warnings.front().code == "earlier",
          "wave retained or discarded diagnostics");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestWave();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
