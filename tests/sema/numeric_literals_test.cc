#include <cstddef>
#include <exception>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include "diagnostics/diagnostic.h"
#include "diagnostics/stop.h"
#include "model/ast.h"
#include "model/program.h"
#include "model/unit.h"
#include "model/wide_constant.h"
#include "sema/check_program.h"
#include "source/source_file.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"

namespace crux {
namespace {

void Require(bool value, const char* message) {
  if (!value) {
    throw std::runtime_error(message);
  }
}

Program CheckLiteral(std::string_view body, bool expect_error = false) {
  Program program;
  auto& unit = *program.units.emplace_back(std::make_unique<Unit>());
  unit.storage = std::make_unique<Source>();
  unit.source = unit.storage.get();
  unit.source->path = "test.agni";
  unit.source->text = "module test; " + std::string(body);
  program.order = {0};
  const auto tokens = lex(*unit.source);
  unit.module = parse(*unit.source, tokens);
  Require(unit.source->diagnostics.empty(), "fixture failed to parse");
  bool stopped = false;
  try {
    check(program, false);
  } catch (const Stop&) {
    stopped = true;
  }
  Require(stopped == expect_error &&
              unit.source->diagnostics.size() == (expect_error ? 1u : 0u),
          "unexpected literal diagnostic count");
  return program;
}

const Expr& Returned(const Program& program) {
  return *program.units[0]->module.functions.at(0).body->statements.at(0)->expr;
}

void Integer(std::string_view body, Wide value) {
  const auto program = CheckLiteral(body);
  const auto& returned = Returned(program);
  Require(returned.constant && *returned.constant == value,
          "integer value changed");
}

void Floating(std::string_view body, double value) {
  const auto program = CheckLiteral(body);
  const auto& returned = Returned(program);
  Require(returned.floating_constant == value,
          "literal was not rounded to its destination format");
}

void OutOfRange(std::string_view body, std::string_view message, size_t start,
                size_t end) {
  const auto program = CheckLiteral(body, true);
  const auto& error = program.units[0]->source->diagnostics.at(0);
  Require(error.code == "E0501" && error.message == message &&
              error.span.start == start && error.span.end == end,
          "out-of-range diagnostic changed");
}

void Alternatives(std::string_view literal,
                  std::initializer_list<std::string_view> expected) {
  const auto program = CheckLiteral(
      "enum A {t{v:f16}} enum B {t{v:f64}} fn f():A fails B{return .t{v:" +
          std::string(literal) + "};} fn main(){}",
      true);
  const Diagnostic& error = program.units[0]->source->diagnostics.at(0);
  Require(error.code == "E0102" && error.facts &&
              error.facts->rule == "result.constructor" &&
              error.facts->reviews.size() == expected.size(),
          "silent payload probe changed diagnostics");
  size_t i = 0;
  for (const auto name : expected) {
    Require(error.facts->reviews.at(i++).title ==
                "Wrap in '" + std::string(name) + "(...)'",
            "payload candidate order changed");
  }
}

void TestNumbers() {
  Integer("fn f():i8{return -128;}", -128);
  Integer("fn f():u8{return 0xff;}", 255);
  Integer("fn f():u16{return 0b1010_1100;}", 172);
  OutOfRange("fn f():i8{return 0xff;}",
             "integer literal is outside the range of i8", 30, 34);
  OutOfRange("fn f():u8{return -128;}",
             "integer literal is outside the range of u8", 31, 34);
  Floating("fn f():f16{return 65519;}", 65504);
  Floating("fn f():bf16{return 65520;}", 65536);
  Floating("fn f():f16{return 0b1010_1100;}", 172);
  Floating("fn f():f32{return 0x1000001;}", 16777216);
  // The decimal immediately above each midpoint rounds to the midpoint as
  // a double. The target format still needs the larger of the two neighbors.
  Floating("fn f():f16{return 1.00048828125;}", 1.0);
  Floating("fn f():f16{return 1.00048828125000000001;}", 1.0009765625);
  Floating("fn f():bf16{return 1.00390625000000000001;}", 1.0078125);
  Floating("fn f():f64{return 1e-999;}", 0.0);
  OutOfRange("fn f():f16{return 65520;}",
             "floating literal is out of range for f16", 31, 36);
  OutOfRange("fn f():f64{return 1e999;}", "floating literal is out of range",
             31, 36);
  Alternatives("65519", {"ok", "err"});
  Alternatives("65520", {"err"});
  Alternatives("0xfff0", {"err"});
  Alternatives("1e999", {});
}

}  // namespace
}  // namespace crux

int main() {
  try {
    crux::TestNumbers();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
