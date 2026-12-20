#include <cstddef>
#include <exception>
#include <initializer_list>
#include <iostream>
#include <string>
#include <string_view>

#include "CheckedModule.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{

using Testing::CheckModule;
using Testing::Require;
using Testing::Returned;

void Integer(std::string_view body, Wide value)
{
    const auto k_Program = CheckModule(body);
    const auto& returned = Returned(k_Program);
    Require(returned.m_Constant && *returned.m_Constant == value, "integer value changed");
}

void Floating(std::string_view body, double value)
{
    const auto k_Program = CheckModule(body);
    const auto& returned = Returned(k_Program);
    Require(returned.m_FloatingConstant == value, "literal was not rounded to its destination format");
}

void OutOfRange(std::string_view body, std::string_view message, size_t start, size_t end)
{
    const auto k_Program = CheckModule(body, true);
    const auto& error = k_Program.m_Units[0]->m_Source->m_Diagnostics.at(0);
    Require(error.m_Code == "E0501" && error.m_Message == message && error.m_Span.m_Start == start &&
                error.m_Span.m_End == end,
            "out-of-range diagnostic changed");
}

void Alternatives(std::string_view literal, std::initializer_list<std::string_view> expected)
{
    const auto k_Program = CheckModule(
        "enum A {t{v:f16}} enum B {t{v:f64}} fn f():A fails B{return .t{v:" + std::string(literal) + "};} fn main(){}",
        true);
    const Diagnostic& error = k_Program.m_Units[0]->m_Source->m_Diagnostics.at(0);
    Require(error.m_Code == "E0102" && error.m_Facts && error.m_Facts->m_Rule == "result.constructor" &&
                error.m_Facts->m_Reviews.size() == expected.size(),
            "silent payload probe changed diagnostics");
    size_t i = 0;
    for (const auto k_Name : expected)
    {
        Require(error.m_Facts->m_Reviews.at(i++).m_Title == "Wrap in '" + std::string(k_Name) + "(...)'",
                "payload candidate order changed");
    }
}

void TestNumbers()
{
    Integer("fn f():i8{return -128;}", -128);
    Integer("fn f():u8{return 0xff;}", 255);
    Integer("fn f():u16{return 0b1010_1100;}", 172);
    OutOfRange("fn f():i8{return 0xff;}", "integer literal is outside the range of i8", 30, 34);
    OutOfRange("fn f():u8{return -128;}", "integer literal is outside the range of u8", 31, 34);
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
    OutOfRange("fn f():f16{return 65520;}", "floating literal is out of range for f16", 31, 36);
    OutOfRange("fn f():f64{return 1e999;}", "floating literal is out of range", 31, 36);
    Alternatives("65519", {"ok", "err"});
    Alternatives("65520", {"err"});
    Alternatives("0xfff0", {"err"});
    Alternatives("1e999", {});
}

} // namespace
} // namespace Agni

auto main() -> int
{
    try
    {
        Agni::TestNumbers();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
