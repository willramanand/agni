#include "sema/body/destructure.h"

#include <exception>
#include <iostream>
#include <memory>
#include <string>

#include "analysis/ResolutionIndex.hpp"
#include "checked_module.h"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/binding_scopes.h"
#include "sema/body/linear_use.h"
#include "sema/body/local_types.h"
#include "sema/body/references.h"
#include "sema/linear.h"
#include "source/SourceFile.hpp"
namespace Agni {
namespace {
using testing::Require;
void TestLocalTypes() {
  BindingScopes scopes;
  scopes.ModuleScope()["count"].id = 0;
  const auto local = LocalBindingNames(scopes);
  Require(!local("count"), "module constant hidden from array length");
  scopes.Push();
  scopes.Current()["count"].id = 1;
  scopes.Push();
  Require(local("count"), "outer local not visible");
  scopes.Pop();
  scopes.Pop();
  Require(!local("count"), "retired scope leaked");
}
void TestDestructure() {
  ResolutionIndex index;
  auto program = testing::CheckModule("struct Pair{a:u32;b:u32;}");
  auto& unit = *program.units.at(0);
  auto& source = *unit.source;
  auto& pair = unit.module.structures.at(0);
  Require(FindUnitByModule(program, "test") == &unit &&
              !FindUnitByModule(program, "none"),
          "wrong module owner");
  BindingScopes scopes;
  Stmt stmt{};
  stmt.expr = make_expr();
  stmt.span = {1, 8};
  stmt.type = pair.type;
  auto pattern = std::make_shared<Stmt::Destructure>();
  pattern->fields = {"a", "b"};
  pattern->names = {"other", "b"};
  pattern->spans = {{1, 2}, {5, 6}};
  stmt.destructure = pattern;
  CheckDestructure(program, unit, source, scopes, stmt);
  program.resolutions = &index;
  CheckDestructure(program, unit, source, scopes, stmt);
  Require(index.references.size() == 1 &&
              index.references[0].kind == SymbolReference::Field &&
              index.references[0].span.m_Start == 1 &&
              index.references[0].target == source.m_Path,
          "renamed field reference lost");
  Require(
      !IndexLink(program, source, {3, 3}, {}) && index.references.size() == 1,
      "empty reference indexed");
  pattern->fields = {"a", "a"};
  ClearThreadBail();
  CheckDestructure(program, unit, source, scopes, stmt);
  const bool failed = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(failed && source.m_Diagnostics.back().m_Code == "E0102" &&
              source.m_Diagnostics.back().m_Span.m_Start == 5,
          "duplicate field diagnostic moved");
}
void TestLinearUse() {
  auto program = testing::CheckModule("linear struct Ticket{n:i32;}");
  auto& unit = *program.units.at(0);
  auto& ticket = unit.module.structures.at(0);
  ticket.linear_consumers = {"finish", "release"};
  Require(LinearConsumeHint(program, ticket.type)
              .ends_with(" or with finish / release"),
          "consumer list changed");
  auto& source = *unit.source;
  ClearThreadBail();
  FailUnconsumed(program, source, ticket.type, "missing input", {1, 4});
  const bool failed = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(failed && source.m_Diagnostics.back().m_Facts &&
              source.m_Diagnostics.back().m_Facts->m_Rule == "linear.pattern",
          "linear violation changed");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestLocalTypes();
    Agni::TestDestructure();
    Agni::TestLinearUse();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
