#include "sema/body/completion.h"

#include <exception>
#include <iostream>
#include <string>

#include "analysis/ResolutionIndex.hpp"
#include "checked_module.h"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/binding_scopes.h"
#include "sema/body/symbols.h"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::Require;
void TestProbeScope() {
  ResolutionIndex index;
  auto program = testing::CheckModule("");
  auto& unit = *program.units.front();
  Unit other;
  Source source;
  source.m_Text = "value";
  BindingScopes scopes;
  BodySymbols symbols(program, unit, source, scopes);
  const std::string probe(probe_identifier);
  Require(!OpenProbe(program, unit, probe), "probe without an editor index");
  program.resolutions = &index;
  Require(!OpenProbe(program, unit, probe), "probe during ordinary checking");
  index.probing = true;
  Require(!OpenProbe(program, other, probe) &&
              !OpenProbe(program, unit, probe + ".part") &&
              OpenProbe(program, unit, "prefix." + probe),
          "probe admitted a non-root or non-final segment");
  symbols.Bind("module_level", Type{"u32"}, false, {});
  scopes.Push();
  symbols.Bind("value", Type{"u32"}, false, {0, 5});
  symbols.Bind("outer", Type{"u32"}, false, {});
  scopes.Push();
  symbols.Bind("value", Type{"bool"}, true, {0, 5});
  symbols.Bind("alpha", Type{"bool"}, false, {});
  ProbeName(program, unit, scopes, symbols, probe);
  const auto& locals = index.probe.locals;
  Require(index.probe.kind == CompletionProbe::Scope && locals.size() == 3 &&
              locals[0].name == "alpha" &&
              locals[1].detail == "var value: bool" &&
              locals[2].name == "outer",
          "completion lost lexical shadowing, sorting or declaration details");
  ProbeMember(program, unit, Type{"u32"}, probe);
  Require(index.probe.kind == CompletionProbe::Scope,
          "a later failure replaced the first result");
}
void TestProbeKinds() {
  ResolutionIndex index;
  auto program = testing::CheckModule("");
  auto& unit = *program.units.front();
  program.resolutions = &index;
  index.probing = true;
  const std::string probe(probe_identifier);
  ProbeMember(program, unit, Type::compose(Type::SharedReference, Type{"u32"}),
              probe);
  Require(index.probe.kind == CompletionProbe::Member && !index.probe.array &&
              index.probe.type == "u32",
          "member probe retained a reference wrapper");
  index.probe = {};
  Enumeration enumeration;
  enumeration.type = Type{"demo.State"};
  ProbeVariant(program, unit, enumeration, probe);
  Require(index.probe.kind == CompletionProbe::Variant &&
              index.probe.type == "demo.State",
          "variant probe lost the nominal key");
  index.probe = {};
  Expr initializer;
  initializer.type = Type{"demo.Pair"};
  initializer.field_names = {"beta", probe, "alpha"};
  ProbeInitializer(program, unit, initializer, 1);
  const auto& result = index.probe;
  Require(result.kind == CompletionProbe::InitializerField &&
              result.type == "demo.Pair" && result.given.size() == 2 &&
              result.given[0] == "beta" && result.given[1] == "alpha",
          "initializer probe lost field order");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestProbeScope();
    Agni::TestProbeKinds();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
