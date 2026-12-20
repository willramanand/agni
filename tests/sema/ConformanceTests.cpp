#include <cstddef>
#include <exception>
#include <iostream>
#include <string>

#include "CheckedModule.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/CallableBounds.hpp"
#include "sema/generics/InterfaceBounds.hpp"
#include "sema/types/EnumBacking.hpp"

namespace Agni {
namespace {
using testing::Require;
void TestConditionalConformance() {
  Interface order;
  order.m_Name = "Order";
  Interface conditional;
  conditional.m_Name = "Conditional";
  auto program = testing::CheckModule("");
  program.m_LangInterfaces[static_cast<size_t>(LangItem::Order)] = &order;
  const Type integer{"u32"};
  const Type real{"f32"};
  const Type ordered = Type::Compose(Type::Form::Optional, integer);
  const Type unordered = Type::Compose(Type::Form::Optional, real);
  Require(IsBackingInteger(integer) && !IsBackingInteger(real) &&
              !BackedEnumeration(program, integer),
          "invalid backing rules");
  Require(ConformanceKey(program, ordered) == "Option" &&
              ConformanceKey(program, unordered) == "Option",
          "instance did not use template key");
  program.m_Conformances.emplace(&conditional, "Option");
  auto& heads = program.m_ConformanceConditions[{&conditional, "Option"}];
  heads[""] = {{{&order, {}}}};
  Require(SatisfiesBound(program, ordered, &conditional, {}) &&
              !SatisfiesBound(program, unordered, &conditional, {}),
          "conditional head did not inspect argument");
  conditional.m_Generics.emplace_back();
  conditional.m_Generics[0].m_DefaultType = Type{"Self"};
  const auto self = BoundArgumentsText(conditional, {}, ordered);
  const auto other = BoundArgumentsText(conditional, {real}, ordered);
  Require(!self.empty() && self != other &&
              self == BoundArgumentsText(conditional, {ordered}, ordered),
          "omitted Self substitution changed identity");
  program.m_ConformanceHomes[{&conditional, "Option", self}] = nullptr;
  Require(SatisfiesBound(program, ordered, &conditional, {}) &&
              !SatisfiesBound(program, ordered, &conditional, {real}),
          "specialization key did not select exact operand");
}
void TestCallableKind() {
  auto program = testing::CheckModule("");
  const Type value{"u32"};
  const Type signature = Type::FunctionPointer({value}, value);
  GenericParam p;
  Require(SatisfiesFnBound(program, p, signature, signature) &&
              !SatisfiesFnBound(program, p, signature,
                                Type::FunctionPointer({value}, value, true)) &&
              !SatisfiesFnBound(program, p, signature,
                                Type::FunctionPointer({}, value)),
          "callable ABI or arity mismatch");
  const Type fn = Type::FnInterfaceType("FnMut", {value}, value);
  const Type shared = Type::Compose(Type::Form::SharedReference, fn);
  const Type exclusive = Type::Compose(Type::Form::MutableReference, fn);
  p.m_FnBoundMutable = true;
  Require(!SatisfiesFnBound(program, p, signature, shared) &&
              SatisfiesFnBound(program, p, signature, exclusive),
          "shared view acquired exclusive access");
  p.m_FnBoundLending = true;
  Require(!SatisfiesFnBound(program, p, signature, exclusive),
          "interface view admitted as lending");
}
void TestClosure() {
  Function closure;
  auto program = testing::CheckModule("struct Environment{value:u32;}");
  auto& env = program.m_Units[0]->m_Module.m_Structures[0];
  const Type value{"u32"};
  const Type signature = Type::FunctionPointer({}, value);
  closure.m_Parameters.emplace_back();
  closure.m_Parameters[0].m_Name = "$env";
  closure.m_Parameters[0].m_Type = Type::Compose(Type::Form::SharedReference, env.m_Type);
  closure.m_BorrowSource = 0;
  closure.m_Result = value;
  env.m_Closure = &closure;
  env.m_ClosureOnce = true;
  GenericParam p;
  p.m_FnBoundOnce = true;
  Require(!SatisfiesFnBound(program, p, signature, env.m_Type),
          "non-lending callback admitted environment borrow");
  p.m_FnBoundLending = true;
  Require(SatisfiesFnBound(program, p, signature, env.m_Type),
          "lending once callback rejected");
  p.m_FnBoundOnce = false;
  Require(!SatisfiesFnBound(program, p, signature, env.m_Type),
          "once closure admitted repeated calls");
  const auto result = ClosureFnConformance(program, env.m_Type);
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
