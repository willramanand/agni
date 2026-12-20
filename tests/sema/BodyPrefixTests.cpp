#include <cstddef>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/CheckProgram.hpp"
namespace Agni
{
namespace
{
using Testing::Require;
// Force enough independent plain functions for the parallel configuration.
constexpr std::string_view k_Bodies = "fn a(x:i32):i32{return x;} fn b(x:i32):i32{return x;} fn "
                                      "c(x:i32):i32{return x;}";
void CheckPrefix(std::string_view fragment, std::string_view code = {}, size_t start = 0)
{
    Program program;
    program.m_Units.push_back(Testing::ParseModule(std::string(fragment) + std::string(k_Bodies), "test", false));
    program.m_Order = {0};
    ClearThreadBail();
    Check(program, false);
    const auto& source = *program.m_Units.at(0)->m_Source;
    const bool k_Stopped = !source.m_Diagnostics.empty();
    ClearThreadBail();
    Require(program.m_TypeParameters == nullptr && program.m_CheckingUnit == nullptr,
            "leaked declaration or unit scope");
    Require(source.m_Warnings.empty(), "unexpected prefix warning");
    Require(k_Stopped == !code.empty() && source.m_Diagnostics.size() == (k_Stopped ? 1u : 0u),
            "wrong number of prefix diagnostics");
    if (k_Stopped)
    {
        const auto& diag = source.m_Diagnostics.front();
        Require(diag.m_Code == code && diag.m_Span.m_Start == start, "wrong signature diagnostic or position");
    }
}
void TestPrefix()
{
    CheckPrefix("struct Values<linear T>{items:T[2];}", "E0901", 37);
    CheckPrefix("enum Values<linear T>{some{v:T[2]},none}", "E0901", 40);
    CheckPrefix("fn values<linear T>(items:T[2]):i32{return 0;}", "E0901", 33);
    CheckPrefix("enum E{bad} fn values(items:Result<i32,E>[2]):i32{return 0;}", "E0301", 35);
    CheckPrefix("struct Values{items:i32[2];}");
    CheckPrefix("enum E{bad} fn values(items:(fn():Result<i32,E>)[2]):i32{return 0;}");
    CheckPrefix("struct P<T:Copy>{field:T;} fn tuple(x:i32):i32{let "
                "y=(P<i32>{field:x},x);return y.0.field;}");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestPrefix();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
