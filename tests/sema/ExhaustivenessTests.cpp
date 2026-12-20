#include "sema/body/Exhaustiveness.hpp"

#include <array>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "CheckedModule.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"
namespace Agni {
namespace {
using exhaustive::Pat;
using exhaustive::Row;
using exhaustive::Space;
using testing::Require;
Pat Range(Wide first, Wide last) {
  return Pat{Pat::Kind::kRange, 0, {{first, last}}, {}};
}
void TestScalarBoundaries() {
  const Program program;
  const Space space(program);
  const std::array byte = {Type{"u8"}};
  const std::vector<Row> hole = {{Range(0, 126)}, {Range(128, 255)}};
  const auto missing = space.Missing(hole, byte);
  Require(missing && missing->at(0) == "127", "range gap lost");
  Require(!space.Missing({{Range(0, 127)}, {Range(127, 255)}}, byte),
          "overlapping ranges lost coverage");
  const std::array character = {Type{"char"}};
  Require(!space.Missing({{Range(0, 0xd7ff)}, {Range(0xe000, 0x10ffff)}},
                         character),
          "surrogate gap treated as valid");
  const auto after = space.Missing({{Range(0, 0xd7ff)}}, character);
  Require(after && after->at(0) == "'\\u{e000}'",
          "wrong scalar after surrogate gap");
  const std::array wide = {Type{"u64"}};
  const Wide max = (Wide{1} << 64) - 1;
  const auto edge = space.Missing({{Range(0, max - 1)}}, wide);
  Require(edge && edge->at(0) == "18446744073709551615" &&
              WideDecimal(-max) == "-18446744073709551615",
          "wide bound narrowed");
}
void TestProduct() {
  const auto program = testing::CheckModule("struct Pair{a:bool;b:bool;}");
  const auto& type = program.m_Units[0]->m_Module.m_Structures[0].m_Type;
  const Space space(program);
  MatchPattern pattern;
  pattern.m_Kind = MatchPattern::Kind::Struct;
  auto flag = std::make_shared<MatchPattern>();
  flag->m_Kind = MatchPattern::Kind::Bool;
  flag->m_BoolVal = true;
  pattern.m_Entries.push_back({"b", {}, flag});
  const Pat yes = space.Lower(pattern, type);
  const std::array columns = {type};
  const auto missing = space.Missing({{yes}}, columns);
  Require(missing && missing->at(0) == "Pair { b: false, .. }",
          "missing product fields rendered incorrectly");
  flag->m_BoolVal = false;
  const Pat no = space.Lower(pattern, type);
  Require(!space.Missing({{yes}, {no}}, columns),
          "two disjoint product rows did not cover");
}
void TestVariants() {
  auto program = testing::CheckModule("enum Mode{off,on,gone}");
  auto& sum = program.m_Units[0]->m_Module.m_Enumerations[0];
  sum.m_Variants[2].m_Inactive = true;
  const Space space(program);
  const std::array columns = {sum.m_Type};
  MatchPattern pat;
  pat.m_Kind = MatchPattern::Kind::Variant;
  pat.m_Name = ".off";
  const Pat off = space.Lower(pat, sum.m_Type);
  const auto missing = space.Missing({{off}}, columns);
  Require(missing && missing->at(0) == ".on", "wrong missing variant");
  pat.m_Name = ".on";
  Require(!space.Missing({{off}, {space.Lower(pat, sum.m_Type)}}, columns),
          "inactive variant required");
  Require(!space.Missing({{Pat{}}}, columns), "wildcard did not cover");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestScalarBoundaries();
    Agni::TestProduct();
    Agni::TestVariants();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
