#include <cstddef>
#include <exception>
#include <iostream>
#include <string>

#include "checked_module.h"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/callable_bounds.h"
#include "sema/generics/interface_bounds.h"
#include "sema/types/enum_backing.h"

namespace Agni {
namespace {
using testing::Require;
void TestConditionalConformance() {
  Interface order;
  order.name = "Order";
  Interface conditional;
  conditional.name = "Conditional";
  auto program = testing::CheckModule("");
  program.lang_interfaces[static_cast<size_t>(LangItem::Order)] = &order;
  const Type integer{"u32"};
  const Type real{"f32"};
  const Type ordered = Type::compose(Type::Optional, integer);
  const Type unordered = Type::compose(Type::Optional, real);
  Require(IsBackingInteger(integer) && !IsBackingInteger(real) &&
              !BackedEnumeration(program, integer),
          "invalid backing rules");
  Require(ConformanceKey(program, ordered) == "Option" &&
              ConformanceKey(program, unordered) == "Option",
          "instance did not use template key");
  program.conformances.emplace(&conditional, "Option");
  auto& heads = program.conformance_conditions[{&conditional, "Option"}];
  heads[""] = {{{&order, {}}}};
  Require(SatisfiesBound(program, ordered, &conditional, {}) &&
              !SatisfiesBound(program, unordered, &conditional, {}),
          "conditional head did not inspect argument");
  conditional.generics.emplace_back();
  conditional.generics[0].default_type = Type{"Self"};
  const auto self = bound_arguments_text(conditional, {}, ordered);
  const auto other = bound_arguments_text(conditional, {real}, ordered);
  Require(!self.empty() && self != other &&
              self == bound_arguments_text(conditional, {ordered}, ordered),
          "omitted Self substitution changed identity");
  program.conformance_homes[{&conditional, "Option", self}] = nullptr;
  Require(SatisfiesBound(program, ordered, &conditional, {}) &&
              !SatisfiesBound(program, ordered, &conditional, {real}),
          "specialization key did not select exact operand");
}
void TestCallableKind() {
  auto program = testing::CheckModule("");
  const Type value{"u32"};
  const Type signature = Type::function_pointer({value}, value);
  GenericParam p;
  Require(SatisfiesFnBound(program, p, signature, signature) &&
              !SatisfiesFnBound(program, p, signature,
                                Type::function_pointer({value}, value, true)) &&
              !SatisfiesFnBound(program, p, signature,
                                Type::function_pointer({}, value)),
          "callable ABI or arity mismatch");
  const Type fn = Type::fn_interface_type("FnMut", {value}, value);
  const Type shared = Type::compose(Type::SharedReference, fn);
  const Type exclusive = Type::compose(Type::MutableReference, fn);
  p.fn_bound_mutable = true;
  Require(!SatisfiesFnBound(program, p, signature, shared) &&
              SatisfiesFnBound(program, p, signature, exclusive),
          "shared view acquired exclusive access");
  p.fn_bound_lending = true;
  Require(!SatisfiesFnBound(program, p, signature, exclusive),
          "interface view admitted as lending");
}
void TestClosure() {
  Function closure;
  auto program = testing::CheckModule("struct Environment{value:u32;}");
  auto& env = program.units[0]->module.structures[0];
  const Type value{"u32"};
  const Type signature = Type::function_pointer({}, value);
  closure.parameters.emplace_back();
  closure.parameters[0].name = "$env";
  closure.parameters[0].type = Type::compose(Type::SharedReference, env.type);
  closure.borrow_source = 0;
  closure.result = value;
  env.closure = &closure;
  env.closure_once = true;
  GenericParam p;
  p.fn_bound_once = true;
  Require(!SatisfiesFnBound(program, p, signature, env.type),
          "non-lending callback admitted environment borrow");
  p.fn_bound_lending = true;
  Require(SatisfiesFnBound(program, p, signature, env.type),
          "lending once callback rejected");
  p.fn_bound_once = false;
  Require(!SatisfiesFnBound(program, p, signature, env.type),
          "once closure admitted repeated calls");
  const auto result = ClosureFnConformance(program, env.type);
  Require(result && result->signature == signature &&
              result->literal == &closure && result->once_body,
          "closure signature leaked environment");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestConditionalConformance();
    Agni::TestCallableKind();
    Agni::TestClosure();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
