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
namespace Agni
{
namespace
{
using Exhaustive::Pat;
using Exhaustive::Row;
using Exhaustive::Space;
using Testing::Require;
auto Range(Wide first, Wide last) -> Pat
{
    return Pat{Pat::Kind::Range, 0, {{first, last}}, {}};
}
void TestScalarBoundaries()
{
    const Program k_Program;
    const Space k_Space(k_Program);
    const std::array k_Byte = {Type{"u8"}};
    const std::vector<Row> k_Hole = {{Range(0, 126)}, {Range(128, 255)}};
    const auto k_Missing = k_Space.Missing(k_Hole, k_Byte);
    Require(k_Missing && k_Missing->at(0) == "127", "range gap lost");
    Require(!k_Space.Missing({{Range(0, 127)}, {Range(127, 255)}}, k_Byte), "overlapping ranges lost coverage");
    const std::array k_Character = {Type{"char"}};
    Require(!k_Space.Missing({{Range(0, 0xd7ff)}, {Range(0xe000, 0x10ffff)}}, k_Character),
            "surrogate gap treated as valid");
    const auto k_After = k_Space.Missing({{Range(0, 0xd7ff)}}, k_Character);
    Require(k_After && k_After->at(0) == "'\\u{e000}'", "wrong scalar after surrogate gap");
    const std::array k_Wide = {Type{"u64"}};
    const Wide k_Max = (Wide{1} << 64) - 1;
    const auto k_Edge = k_Space.Missing({{Range(0, k_Max - 1)}}, k_Wide);
    Require(k_Edge && k_Edge->at(0) == "18446744073709551615" && WideDecimal(-k_Max) == "-18446744073709551615",
            "wide bound narrowed");
}
void TestProduct()
{
    const auto k_Program = Testing::CheckModule("struct Pair{a:bool;b:bool;}");
    const auto& type = k_Program.m_Units[0]->m_Module.m_Structures[0].m_Type;
    const Space k_Space(k_Program);
    MatchPattern pattern;
    pattern.m_Kind = MatchPattern::Kind::Struct;
    const auto k_Flag = std::make_shared<MatchPattern>();
    k_Flag->m_Kind = MatchPattern::Kind::Bool;
    k_Flag->m_BoolVal = true;
    pattern.m_Entries.push_back({"b", {}, k_Flag});
    const Pat k_Yes = k_Space.Lower(pattern, type);
    const std::array k_Columns = {type};
    const auto k_Missing = k_Space.Missing({{k_Yes}}, k_Columns);
    Require(k_Missing && k_Missing->at(0) == "Pair { b: false, .. }", "missing product fields rendered incorrectly");
    k_Flag->m_BoolVal = false;
    const Pat k_No = k_Space.Lower(pattern, type);
    Require(!k_Space.Missing({{k_Yes}, {k_No}}, k_Columns), "two disjoint product rows did not cover");
}
void TestVariants()
{
    auto program = Testing::CheckModule("enum Mode{off,on,gone}");
    auto& sum = program.m_Units[0]->m_Module.m_Enumerations[0];
    sum.m_Variants[2].m_Inactive = true;
    const Space k_Space(program);
    const std::array k_Columns = {sum.m_Type};
    MatchPattern pat;
    pat.m_Kind = MatchPattern::Kind::Variant;
    pat.m_Name = ".off";
    const Pat k_Off = k_Space.Lower(pat, sum.m_Type);
    const auto k_Missing = k_Space.Missing({{k_Off}}, k_Columns);
    Require(k_Missing && k_Missing->at(0) == ".on", "wrong missing variant");
    pat.m_Name = ".on";
    Require(!k_Space.Missing({{k_Off}, {k_Space.Lower(pat, sum.m_Type)}}, k_Columns), "inactive variant required");
    Require(!k_Space.Missing({{Pat{}}}, k_Columns), "wildcard did not cover");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestScalarBoundaries();
        Agni::TestProduct();
        Agni::TestVariants();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
