#include "sema/generics/bound_diagnostics.h"

#include <exception>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "checked_module.h"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/instance_bounds.h"
#include "sema/generics/marker_bounds.h"
#include "sema/generics/parameter_lookup.h"
#include "sema/generics/parameters.h"
#include "sema/generics/plain_bounds.h"
#include "sema/generics/type_parameters.h"
#include "source/SourceFile.hpp"
namespace Agni {
namespace {
using testing::Require;
void TestScope() {
  Program program;
  const auto unit = testing::ParseModule("", "scope", false);
  std::vector<GenericParam> params(2);
  auto& first = params[0];
  auto& last = params[1];
  first.name = last.name = "T";
  first.type = ScopedParameter(*unit, {1, 2}, "T");
  last.type = ScopedParameter(*unit, {3, 4}, "T");
  last.plain_bound = true;
  first.projections.emplace_back();
  auto& projection = first.projections[0];
  projection.name = "T.Item";
  projection.type = ScopedParameter(*unit, {1, 2}, "T.Item");
  const TypeParameters active(program, params);
  Require(ScopeTypeParameter(program, first.type) == &first &&
              ScopeTypeParameter(program, last.type) == &last,
          "collapsed same-name parameters");
  Require(ScopeTypeParameter(program, projection.type) == &projection,
          "projection not in scope");
  Type bare{"T"};
  bare.form = Type::Parameter;
  Require(ScopeTypeParameter(program, bare) == &last,
          "last declaration did not shadow");
  std::vector<const GenericParam*> visits;
  EachNamedParameter(&params, "T",
                     [&](const GenericParam& p) { visits.push_back(&p); });
  EachNamedParameter(&params, "T.Item",
                     [&](const GenericParam& p) { visits.push_back(&p); });
  Require(
      visits == std::vector<const GenericParam*>({&first, &last, &projection}),
      "parameter order changed");
}
void TestPlain() {
  auto program = testing::CheckModule(
      "struct Filled{a:u32;b:u32;} struct Padded{a:u8;b:u32;}");
  auto& structs = program.units[0]->module.structures;
  Require(PlainType(program, structs[0].type) &&
              PlainFailure(program, structs[0].type).empty(),
          "valid Plain rejected");
  Require(!PlainType(program, structs[1].type) &&
              !PlainFailure(program, structs[1].type).empty(),
          "padding accepted");
  const Type flag{"bool"};
  std::set<std::string> open;
  Require(ZeroValidFailure(program, flag, open).empty() &&
              BoundFailureTail(program, "Plain", flag) ==
                  ": " + PlainFailure(program, flag) &&
              !PlainFailure(program, flag).empty(),
          "Plain/zero validity conflated");
}
void TestOriginOrder() {
  auto program = testing::CheckModule(
      "struct Inner{pointer:u32*?;} struct Outer{child:Inner;}", false,
      "values");
  program.units.push_back(testing::ParseModule("struct Box<T: Share>{value:T;}",
                                               "contract", false));
  auto& unit = *program.units[0];
  auto& params = program.units[1]->module.structures[0].generics;
  // The second module supplies declaration spans without running a new
  // signature pass.
  params.at(0).share_bound = true;
  const Type& outer = unit.module.structures[1].type;
  Require(BoundOwner(program, params) == program.units[1].get() &&
              !MarkerType(program, outer, MarkerKind::kShare),
          "bound declaration or marker mismatch");
  ClearThreadBail();
  CheckInstanceBounds(program, params, {outer}, "Box", unit, {2, 3});
  const bool failed = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(failed && unit.source->m_Diagnostics.size() == 1,
          "missing marker error");
  const auto& diagnostic = unit.source->m_Diagnostics[0];
  Require(diagnostic.m_Code == "E0863" && diagnostic.m_Facts &&
              diagnostic.m_Facts->m_Operation == "instantiate-type",
          "marker diagnostic changed");
  const auto& origins = diagnostic.m_Facts->m_Origin;
  Require(origins.size() == 3 && origins[0].m_Role == "contract" &&
              origins[0].m_Location.m_File == "contract.agni" &&
              origins[1].m_Role == "field" &&
              origins[1].m_Location.m_File == "values.agni" &&
              origins[1].m_Message.find("child") != std::string::npos &&
              origins[2].m_Message.find("pointer") != std::string::npos,
          "wrong origin chain");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestScope();
    Agni::TestPlain();
    Agni::TestOriginOrder();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
