#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include "diagnostics/diagnostic.h"
#include "diagnostics/stop.h"
#include "model/ast.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/check_program.h"
#include "sema/name_lookup.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"

namespace crux {
namespace {
void AddUnit(Program& program, std::string_view text) {
  auto& unit = *program.units.emplace_back(std::make_unique<Unit>());
  unit.storage = std::make_unique<Source>();
  unit.source = unit.storage.get();
  unit.source->text = text;
  const auto tokens = lex(*unit.source);
  unit.module = parse(*unit.source, tokens);
  unit.source->path = unit.module.name + ".agni";
  program.order.push_back(program.units.size() - 1);
}
void Require(bool value, const char* message) {
  if (!value) {
    throw std::runtime_error(message);
  }
}

void Reject(std::string_view text, std::string_view code, size_t begin,
            size_t end, std::string_view message, std::string_view other = {}) {
  Program program;
  AddUnit(program, text);
  if (!other.empty()) {
    AddUnit(program, other);
  }
  try {
    check(program, false);
  } catch (const Stop&) {
    const auto& errors = program.units.front()->source->diagnostics;
    Require(errors.size() == 1, "unexpected signature diagnostic count");
    const auto& error = errors.front();
    Require(error.code == code && error.span.start == begin &&
                error.span.end == end && error.message == message,
            "signature diagnostic or declaration span changed");
    return;
  }
  throw std::runtime_error("invalid declaration accepted");
}

void TestCSymbols() {
  constexpr std::string_view kFirst = "module one; extern C fn shared(p: u8*);";
  Program pointers;
  AddUnit(pointers, kFirst);
  AddUnit(pointers, "module two; extern C fn shared(p: void*?);");
  check(pointers, false);
  Reject(
      kFirst, "E0611", 12, 39,
      "C symbol 'shared' is declared with a different signature in module one "
      "(identical `extern C fn` declarations share one symbol)",
      "module two; extern C fn shared(p: i32);");

  Program aliases;
  AddUnit(aliases, R"(module one; @link::name("same") extern C fn first();)");
  AddUnit(aliases, R"(module two; @link::name("same") extern C fn second();)");
  check(aliases, false);
  for (const auto& unit : aliases.units) {
    Require(unit->module.functions.front().link_name == "same",
            "explicit link name lost");
  }
  Reject(
      R"(module one; @link::name("same") extern C fn first(); @link::name("same") extern C fn second();)",
      "E0611", 53, 94,
      "duplicate C symbol 'same' (also declared in module one)");
  Reject("module one; extern C fn crux_rt_secret();", "E0611", 12, 41,
         "C symbol 'crux_rt_secret' conflicts with the Agni runtime "
         "(`main`, `crux_*` reserved)");
}

void TestBinders() {
  Program independent;
  AddUnit(independent,
          "module one; fn first<T>(a:T):T{return a;} fn "
          "second<T>(b:T):T{return b;}");
  check(independent, false);
  const auto& functions = independent.units.front()->module.functions;
  Require(
      functions[0].generics.front().type.parameter_scope.str() == "one:21" &&
          functions[1].generics.front().type.parameter_scope.str() == "one:52",
      "unrelated generic functions share a binder");
  Program inherited;
  AddUnit(inherited,
          "module one; struct Cell<T> { item:T; } fn "
          "Cell.view(self:&Cell<T>):&T from self{return &self.item;}");
  check(inherited, false);
  const auto& member = inherited.units.front()->module.functions.front();
  Require(member.generics.front().type.parameter_scope.str() == "one:24",
          "member lost its owner's binder");
  Reject("module one; fn f<T,T>(a:T):T{return a;}", "E0101", 19, 20,
         "duplicate type parameter 'T'");
  Reject("module one; type Bytes<const N: usize> = u8[N];", "E0901", 29, 30,
         "const parameters on generic aliases are not checked yet");
  Reject("module one; fn f<const N: f32>() {}", "E0102", 23, 24,
         "const parameter 'N' needs an integer type (`const N: usize`)");
  Reject(
      "module one; struct Cell<T> { item:T; } fn Cell<U>.view(self:&Self):&T "
      "from self{return &self.item;}",
      "E0419", 46, 49,
      "parameters come from `struct Cell<T>`; write `fn Cell.view`");
}
void TestOwners() {
  Program associated;
  AddUnit(associated, R"(module one;
interface Get { type Item; fn get(self:&Self):Self.Item; }
struct First impl Get { item:i32; }
type First.Item=i32;
fn First.get(self:&Self):Self.Item{return self.item;}
struct Second impl Get { item:u32; }
type Second.Item=u32;
fn Second.get(self:&Self):Self.Item{return self.item;}
)");
  check(associated, false);
  const auto& methods = associated.units.front()->module.functions;
  Require(methods.at(0).result.name.str() == "i32" &&
              methods.at(1).result.name.str() == "u32",
          "associated type escaped its method owner");

  Program generic;
  AddUnit(generic, R"(module one;
struct Cell<T>{item:T;}
fn Cell.make(value:T):Self{return Self{item:value};}
fn mk():Cell<i32>{return Cell<i32>.make(42);}
)");
  check(generic, false);
  const auto& functions = generic.units.front()->module.functions;
  const auto& factory = functions.at(0);
  Require(factory.body && factory.body->statements.at(0)->expr &&
              factory.body->statements.front()->expr->text == "Cell" &&
              functions.at(1).result.name.str() == "one.Cell<i32>",
          "generic Self initializer lost its owner");
}

void TestLookupOrder() {
  Program program;
  AddUnit(program, "module here;");
  AddUnit(program, "module remote;");
  auto& local = *program.units.front();
  local.package_id = "pkg";
  local.module.name = "pkg.here";
  local.imports = {{"here", 1}, {"alias", 1}};
  local.import_paths = {{"alias", 0}, {"pkg.remote", 1}};
  const auto* remote = program.units.back().get();
  Require(exact_unit(program, local, "here") == &local &&
              exact_unit(program, local, "alias") == remote &&
              exact_unit(program, local, "pkg.remote") == remote &&
              exact_unit(program, local, "missing") == nullptr,
          "logical name, alias or path precedence changed");
  // An imported type alias can refer to its target's defining module without a
  // user-visible alias. Only a valid hidden index can name it this way.
  Require(exact_unit(program, local, "\0011") == remote &&
              !exact_unit(program, local, "\0012") &&
              !exact_unit(program, local, "\001x"),
          "hidden module prefix accepted an invalid index");
}

}  // namespace
}  // namespace crux

int main() {
  try {
    crux::TestCSymbols();
    crux::TestBinders();
    crux::TestOwners();
    crux::TestLookupOrder();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
