#include <cstddef>
#include <exception>
#include <iostream>
#include <string_view>

#include "checked_module.h"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::Require;
Program CheckClosure(std::string_view body, std::string_view code = {},
                     std::string_view message = {}, size_t start = 0,
                     size_t end = 0) {
  auto program = testing::CheckModule(body, !code.empty(), "closures");
  if (!code.empty()) {
    const auto& error = program.units[0]->source->m_Diagnostics.at(0);
    Require(error.m_Code == code && error.m_Message == message &&
                error.m_Span.m_Start == start && error.m_Span.m_End == end,
            "closure diagnostic changed");
  }
  return program;
}
const Function::Capture& Capture(const Structure& env) {
  const auto& closure = *env.closure;
  Require(closure.closure_scanned && closure.closure_rewritten &&
              closure.closure_captures.size() == 1,
          "expected one rewritten capture");
  return closure.closure_captures.front();
}
void TestNested() {
  const auto program = CheckClosure(
      "fn main() { var k = 1; var o = fn() { var i = fn() { k += 1; }; i(); }; "
      "o(); }");
  Require(program.closure_environments.size() == 2,
          "nested assignment lost an environment");
  for (const auto& env : program.closure_environments) {
    const auto& capture = Capture(*env);
    Require(capture.name == "k" && capture.assigned && env->closure_mutable &&
                !env->closure_once,
            "nested assignment did not propagate through outer closure");
  }
  CheckClosure(
      "fn main() { var k = 1; let o = fn() { var i = fn() { k += 1; }; i(); }; "
      "o(); }",
      "E0104", "an exclusive borrow requires a mutable place", 89, 90);
  const auto shadow = CheckClosure(
      "fn main() { let k = 1; let o = fn(): i32 { let k = 2; let i = fn(): i32 "
      "=> k; return i(); }; o(); }");
  Require(shadow.closure_environments.size() == 1 &&
              Capture(*shadow.closure_environments.front()).name == "k",
          "outer closure kept an inner-only capture hidden by a local");
  CheckClosure(
      "fn main() { let k = 1; let f = fn(): i32 { let k = 2; return k; }; }",
      "E0901",
      "closure rebinds captured name 'k' in its body; rename the inner binding",
      48, 82);
}
void TestMoves() {
  const auto moved = CheckClosure(
      "fn moved<T>(x:T):T{let f=fn [move x]():T=>move x;return f();}");
  const auto& once = *moved.closure_environments.at(0);
  Require(once.closure_once && Capture(once).moved && Capture(once).consumed,
          "owned capture did not require a consuming call");
  const auto projected = CheckClosure(
      "struct Res {id:i32;} fn main(){let x=Res{id:1};let f=fn [move "
      "x]():i32=>x.id;f();f();}");
  const auto& reusable = *projected.closure_environments.at(0);
  Require(!reusable.closure_once && Capture(reusable).moved &&
              !Capture(reusable).consumed,
          "copyable projection consumed an owned capture");
}
void TestReturns() {
  const auto implicit =
      CheckClosure("fn pass<T>(x:T):T{let f=fn [move x]()=>x;return f();}");
  Require(implicit.closure_environments.at(0)->closure_once,
          "implicit return did not consume its generic capture");
  const auto conditional = CheckClosure(
      "struct Item{value:i32;} struct Pair{a:own Item;b:own Item;} "
      "struct Wrapper{pair:Pair;} fn pass(p:Wrapper):own Item{let f=fn [move "
      "p](c:bool):own Item=>"
      "if c{(p.pair).a}else{p.pair.b};return f(true);}");
  Require(conditional.closure_environments.at(0)->closure_once,
          "conditional owned projection remained reusable");
  const auto result = CheckClosure(
      "struct Item{value:i32;} struct Pair{a:own Item;b:own Item;} "
      "enum E{bad} fn pass(p:Pair):own Item fails E{let f=fn [move p]():own "
      "Item fails E{return ok(p.a);};return f();}");
  Require(result.closure_environments.at(0)->closure_once,
          "result payload lost its consuming return context");
  const auto projected = CheckClosure(
      "struct Item{value:i32;} struct Pair{a:own Item;b:own Item;} "
      "fn pass(p:Pair):i32{let f=fn [move p]()=>p.a.value;return f()+f();}");
  Require(!projected.closure_environments.at(0)->closure_once,
          "read through an owner consumed its capture");
}
void TestReborrows() {
  const auto receiver = CheckClosure(
      "struct Item{value:i32;} fn Item.bump(self:&mut Item){self.value+=1;} "
      "fn main(){var x=Item{value:0};let r=&mut x;var f=fn(){r.bump();};f();}");
  const auto& method = Capture(*receiver.closure_environments.at(0));
  Require(method.reborrow == 2 && method.methods.size() == 1 &&
              method.methods.front() == "bump",
          "exclusive method receiver was not reborrowed");

  const auto mutable_ref = CheckClosure(
      "fn bump(r:&mut i32){*r+=1;} fn main(){var x=1;let r=&mut x;var "
      "f=fn(){bump(r);};f();}");
  const auto& exclusive = *mutable_ref.closure_environments.at(0);
  const auto& argument = Capture(exclusive);
  Require(exclusive.closure_mutable && argument.reborrow == 2 &&
              argument.passed.size() == 1 &&
              argument.passed.front().first == "bump" &&
              argument.passed.front().second == 0,
          "exclusive argument was not reborrowed in place");
  const auto shared_ref =
      CheckClosure("fn main(){let x=1;let r=&x;let f=fn():i32=>*r;f();}");
  const auto& shared = *shared_ref.closure_environments.at(0);
  Require(!shared.closure_mutable && Capture(shared).by_copy &&
              !Capture(shared).reborrow,
          "shared reference was not captured by copy");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestNested();
    Agni::TestMoves();
    Agni::TestReturns();
    Agni::TestReborrows();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
