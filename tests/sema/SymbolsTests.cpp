#include "sema/body/Symbols.hpp"

#include <cstdint>
#include <exception>
#include <iostream>
#include <string>

#include "analysis/ResolutionIndex.hpp"
#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/BindingScopes.hpp"
#include "sema/body/ClosureScope.hpp"
#include "sema/body/FunctionContext.hpp"
#include "sema/body/Result.hpp"
#include "sema/body/WorkerContext.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::Require;
void TestBindings() {
  ResolutionIndex index;
  Program program;
  program.m_Resolutions = &index;
  auto unit = testing::ParseModule("", "test", false);
  FunctionContext local;
  Source source;
  source.m_Path = "buffer.agni";
  source.m_Text = "var value: u32";
  BodySymbols symbols(program, *unit, source, local.scopes);
  GlobalDeclaration foreign;
  foreign.m_Name = "imported";
  foreign.m_MutableBinding = true;
  foreign.m_Type = Type{"u32"};
  foreign.m_LinkName = "external";
  symbols.BindForeign(foreign);
  GlobalDeclaration global;
  global.m_Type = Type{"bool"};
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
  Require(id == 2 && declaration && declaration->m_Target == source.m_Path &&
              declaration->m_Declaration.m_Start == 4 &&
              declaration->m_Detail == "var value: u32",
          "local symbol had wrong span or hover detail");
  Require(index.m_References.size() == 1 &&
              index.m_References[0].m_File == source.m_Path &&
              index.m_References[0].m_Span.m_Start == 4,
          "reference did not use override buffer");
  ClearThreadBail();
  symbols.Bind("value", Type{"u32"}, false, {4, 9});
  const bool failed = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(failed && source.m_Diagnostics.at(0).m_Code == "E0101" &&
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
  const bool failed = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(failed && source.m_Diagnostics.at(0).m_Code == "E0002" &&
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
  const bool deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
  ClearThreadBail();
  Require(deferred && context.defer_non_instance &&
              result.symbol_budget_exhausted &&
              result.next_local_symbol == 21 && symbols.NextId() == INT32_MAX &&
              source.m_Diagnostics.size() == 1,
          "worker exhaustion touched the serial table");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestBindings();
    Agni::TestBudgets();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
