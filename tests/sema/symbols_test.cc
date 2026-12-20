#include "sema/body/symbols.h"

#include <cstdint>
#include <exception>
#include <iostream>
#include <string>

#include "analysis/resolution_index.h"
#include "checked_module.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "model/declarations.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/body/binding_scopes.h"
#include "sema/body/closure_scope.h"
#include "sema/body/function_context.h"
#include "sema/body/result.h"
#include "sema/body/worker_context.h"
#include "source/source_file.h"

namespace crux {
namespace {
using testing::Require;
void TestBindings() {
  ResolutionIndex index;
  Program program;
  program.resolutions = &index;
  auto unit = testing::ParseModule("", "test", false);
  FunctionContext local;
  Source source;
  source.path = "buffer.agni";
  source.text = "var value: u32";
  BodySymbols symbols(program, *unit, source, local.scopes);
  GlobalDeclaration foreign;
  foreign.name = "imported";
  foreign.mutable_binding = true;
  foreign.type = Type{"u32"};
  foreign.link_name = "external";
  symbols.BindForeign(foreign);
  GlobalDeclaration global;
  global.type = Type{"bool"};
  symbols.BindStatic(global, "alias", {});
  Require(symbols.IsForeign(0) && !symbols.IsForeign(1) &&
              symbols.GlobalFor(0) == &foreign &&
              symbols.GlobalFor(1) == &global,
          "module bindings lost their declarations");
  Require(local.scopes.ModuleScope().at("imported").mut &&
              !local.scopes.ModuleScope().at("alias").mut,
          "incorrect mutability");
  local.scopes.Push();
  const int id = symbols.Bind("value", Type{"u32"}, true, {0, 14});
  const auto* declaration = symbols.DeclarationFor(id);
  Require(id == 2 && declaration && declaration->target == source.path &&
              declaration->declaration.start == 4 &&
              declaration->detail == "var value: u32",
          "local symbol had wrong span or hover detail");
  Require(index.references.size() == 1 &&
              index.references[0].file == source.path &&
              index.references[0].span.start == 4,
          "reference did not use override buffer");
  ClearThreadBail();
  symbols.Bind("value", Type{"u32"}, false, {4, 9});
  const bool failed = CurrentThreadBail() == ThreadBailKind::kStop;
  ClearThreadBail();
  Require(failed && source.diagnostics.at(0).code == "E0101" &&
              symbols.NextId() == 3 &&
              local.scopes.Current().at("value").id == id,
          "duplicate binding replaced original or consumed ID");
  {
    const ClosureScope nested(local);
    local.scopes.Push();
    Require(symbols.Bind("value", Type{"bool"}, false, {4, 9}) == 3,
            "closure reused module ID");
  }
  Require(local.scopes.Current().at("value").id == 2 &&
              symbols.DeclarationFor(3) && symbols.NextId() == 4,
          "outer locals or module allocation cursor changed");
  BindingScopes worker_scopes;
  Source worker_source;
  BodySymbols worker(program, *unit, worker_source, worker_scopes);
  worker.InitializeWorkerFrom(symbols);
  Require(worker.NextId() == 4 && worker.GlobalFor(0) == &foreign &&
              worker.IsForeign(0) && !worker.DeclarationFor(id),
          "worker copied local declarations or missed a module symbol");
}
void TestBudgets() {
  Program program;
  Unit unit;
  Source source;
  BindingScopes scopes;
  BodySymbols symbols(program, unit, source, scopes);
  symbols.SerialCursor() = INT32_MAX - 1;
  Require(symbols.FreshId({}) == INT32_MAX - 1, "last serial ID rejected");
  ClearThreadBail();
  (void)symbols.FreshId({});
  const bool failed = CurrentThreadBail() == ThreadBailKind::kStop;
  ClearThreadBail();
  Require(failed && source.diagnostics.at(0).code == "E0002" &&
              symbols.NextId() == INT32_MAX,
          "serial exhaustion wrapped");
  BodyResult result;
  result.key.base_symbol = 20;
  result.key.symbol_stride = 1;
  result.next_local_symbol = 20;
  BodyCheckContext context;
  context.result = &result;
  ClearThreadBail();
  {
    const ScopedWorkerContext worker(context);
    Require(symbols.FreshId({}) == 20, "worker ignored private interval");
    Require(symbols.FreshId({}) == -1, "worker exhaustion returned valid id");
  }
  const bool deferred = CurrentThreadBail() == ThreadBailKind::kDeferred;
  ClearThreadBail();
  Require(deferred && context.defer_non_instance &&
              result.symbol_budget_exhausted &&
              result.next_local_symbol == 21 && symbols.NextId() == INT32_MAX &&
              source.diagnostics.size() == 1,
          "worker exhaustion touched the serial table");
}
}  // namespace
}  // namespace crux
int main() {
  try {
    crux::TestBindings();
    crux::TestBudgets();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
