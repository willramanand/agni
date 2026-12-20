#include "sema/types/length_folding.h"

#include <exception>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "checked_module.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/generics/bindings.h"
#include "sema/generics/const_arguments.h"
#include "sema/generics/parameters.h"
#include "sema/generics/type_parameters.h"
#include "sema/substitution.h"
#include "source/source_file.h"

namespace crux {
namespace {
using testing::Require;
E Leaf(Expr::Kind kind, std::string text) {
  auto expr = make_expr();
  expr->kind = kind;
  expr->text = std::move(text);
  expr->span = {0, 1};
  return expr;
}
E Binary(E left, std::string op, E right) {
  auto expr = Leaf(Expr::Binary, std::move(op));
  expr->args.push_back(std::move(left));
  expr->args.push_back(std::move(right));
  return expr;
}
void TestArithmetic() {
  auto program = testing::CheckModule("");
  auto& unit = *program.units.front();
  auto valid =
      Binary(Leaf(Expr::Integer, "0x1_0"), "*", Leaf(Expr::Integer, "0b10"));
  Require(FoldLength(program, unit, *valid, nullptr) == 32,
          "binary and hex literal folding changed");
  auto reject = [&](E expr, const char* code) {
    ClearThreadBail();
    FoldLength(program, unit, *expr, nullptr);
    const bool stopped = CurrentThreadBail() == ThreadBailKind::kStop;
    ClearThreadBail();
    Require(stopped && unit.source->diagnostics.back().code == code,
            "wrong length diagnostic");
  };
  reject(Leaf(Expr::Integer, "1__2"), "E0003");
  reject(Leaf(Expr::Integer, "18446744073709551616"), "E0501");
  reject(Leaf(Expr::Integer, "9223372036854775808"), "E0002");
  reject(Binary(Leaf(Expr::Integer, "3"), "/", Leaf(Expr::Integer, "0")),
         "E0501");
  reject(Binary(Leaf(Expr::Integer, "1"), "-", Leaf(Expr::Integer, "2")),
         "E0501");
  Require(FoldLength(program, unit, *valid, nullptr) == 32,
          "a failed fold poisoned subsequent work");
}
void TestSubstitution() {
  auto program = testing::CheckModule("");
  auto& unit = *program.units.front();
  Function function;
  auto& param = function.generics.emplace_back();
  param.name = "N";
  param.const_type = Type{"u32"};
  param.type = ScopedParameter(unit, {0, 1}, "N");
  Type array;
  {
    AstArena arena;
    const AstArenaScope active(&arena);
    const TypeParameters params(program, function);
    const auto count =
        Binary(Leaf(Expr::Name, "N"), "-", Leaf(Expr::Integer, "2"));
    array = ResolveArrayType(program, unit, Type{"u8"}, *count, nullptr);
    Require(
        current_ast_arena == &arena && array.length_expr && array.length == 1,
        "parametric fold lost active arena or placeholder");
  }
  Require(canonical_length_text(*array.length_expr) == "(N - 2)",
          "retained expression depended on a released arena");
  Bindings args(1);
  const auto pending = SubstituteGeneric(program, function, array, args);
  Require(pending.length_expr &&
              canonical_length_text(*pending.length_expr) == "(N - 2)",
          "unbound parameter was folded");
  args[0] = Type{"7"};
  const auto concrete = SubstituteGeneric(program, function, array, args);
  Require(!concrete.length_expr && concrete.length == 5 &&
              concrete.element->name == "u8",
          "partial substitution lost array length");
  const auto final_type =
      substitute_type_params(program, function.generics, {Type{"9"}}, array);
  Require(!final_type.length_expr && final_type.length == 7,
          "full substitution missed the length binding");
  args[0] = Type{"1"};
  ClearThreadBail();
  SubstituteGeneric(program, function, array, args);
  const bool rejected = CurrentThreadBail() == ThreadBailKind::kStop;
  ClearThreadBail();
  Require(rejected && unit.source->diagnostics.back().code == "E0501",
          "negative instantiated array size accepted");
}
void TestConstRange() {
  Source source;
  source.text = "N";
  GenericParam p;
  p.name = "N";
  p.const_type = Type{"i8"};
  Require(ConstArgRangeCheck(source, p, "Box", -128, {0, 1}).name == "-128" &&
              ConstArgRangeCheck(source, p, "Box", 127, {0, 1}).name == "127",
          "signed const boundaries changed");
  ClearThreadBail();
  ConstArgRangeCheck(source, p, "Box", 128, {0, 1});
  const bool rejected = CurrentThreadBail() == ThreadBailKind::kStop;
  ClearThreadBail();
  Require(rejected && source.diagnostics.at(0).code == "E0102",
          "unrepresentable constant admitted");
}
}  // namespace
}  // namespace crux
int main() {
  try {
    crux::TestArithmetic();
    crux::TestSubstitution();
    crux::TestConstRange();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
