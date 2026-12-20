#include <cstddef>
#include <exception>
#include <iostream>
#include <string_view>

#include "checked_module.h"
#include "model/unit.h"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::CheckModule;
using testing::Require;

void TestPropagation() {
  const auto program = CheckModule(
      "struct Top{field:Middle;} struct Middle{field:Base;} "
      "enum Base{bad{value:Missing}} type Alias=Top; fn use(x:Alias){} fn "
      "clean(){}",
      true);
  const auto& unit = *program.units[0];
  const auto& error = unit.source->diagnostics.at(0);
  Require(error.code == "E0100" && error.message == "unknown type 'Missing'" &&
              error.span.start == 80 && error.span.end == 85 && error.facts &&
              error.facts->rule == "resolution.unknown-type",
          "failed type reported a cascade or lost its origin");
  const auto& module = unit.module;
  Require(
      module.structures.at(0).poisoned && module.structures.at(1).poisoned &&
          module.enumerations.at(0).poisoned && module.aliases.at(0).poisoned &&
          module.functions.at(0).poisoned && !module.functions.at(1).poisoned,
      "poison did not follow the declaration dependency chain");
}

void TestLayoutCycle() {
  const auto program = CheckModule(
      "struct A {b:B;} struct B {a:A;} fn use(a:A):B{return a.b;} fn clean(){}",
      true);
  const auto& unit = *program.units[0];
  const auto& error = unit.source->diagnostics.at(0);
  Require(error.code == "E0102" &&
              error.message ==
                  "recursive by-value struct layout involving test::A" &&
              error.span.start == 13 && error.span.end == 28,
          "layout cycle changed primary diagnostic");
  Require(unit.module.structures.at(0).poisoned &&
              unit.module.structures.at(1).poisoned &&
              unit.module.functions.at(0).poisoned &&
              !unit.module.functions.at(1).poisoned,
          "failed layout did not invalidate active declarations only");
}

void TestDuplicate() {
  const auto program =
      CheckModule("struct A{x:i32;} struct A{x:i32;} fn clean(){}", true);
  const auto& unit = *program.units[0];
  const auto& error = unit.source->diagnostics.at(0);
  Require(error.code == "E0101" && error.span.start == 30 &&
              error.span.end == 46 && !unit.module.structures.at(0).poisoned &&
              unit.module.structures.at(1).poisoned &&
              !unit.module.functions.at(0).poisoned,
          "duplicate invalidated the original declaration");
}

void RejectWrap(std::string_view body, std::string_view code,
                std::string_view message, size_t start) {
  const auto program = CheckModule(body, true);
  const auto& unit = *program.units[0];
  const auto& error = unit.source->diagnostics.at(0);
  Require(error.code == code && error.message == message &&
              error.span.start == start && error.span.end == start + 5 &&
              !unit.module.enumerations.at(0).poisoned &&
              unit.module.enumerations.at(1).poisoned,
          "wrap diagnostic target or recovery changed");
}

void TestWraps() {
  CheckModule(
      "enum IoError{bad} enum H<T>{inner wraps T,} enum L{a wraps IoError,}");
  RejectWrap("enum IoError{bad} enum L{a wraps IoError,b wraps IoError,}",
             "E0304", "variants 'a' and 'b' both wrap test::IoError", 56);
  RejectWrap(
      "enum IoError{bad} enum L{a wraps IoError?,}", "E0305",
      "`wraps` needs a nominal error type; test::IoError? (tuple, optional, "
      "reference, owner, pointer, array or Result) cannot be wrapped",
      40);
  RejectWrap("enum IoError{bad} enum H<T>{inner wraps T,io wraps IoError,}",
             "E0304",
             "a variant wrapping type parameter T must be the enum's only "
             "`wraps` variant (an instance could wrap one type twice)",
             47);
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestPropagation();
    Agni::TestLayoutCycle();
    Agni::TestDuplicate();
    Agni::TestWraps();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
