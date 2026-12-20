#include <cstddef>
#include <exception>
#include <iostream>
#include <string_view>

#include "CheckedModule.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::CheckModule;
using Testing::Require;

void TestPropagation()
{
    const auto k_Program = CheckModule("struct Top{field:Middle;} struct Middle{field:Base;} "
                                       "enum Base{bad{value:Missing}} type Alias=Top; fn use(x:Alias){} fn "
                                       "clean(){}",
                                       true);
    const auto& unit = *k_Program.m_Units[0];
    const auto& error = unit.m_Source->m_Diagnostics.at(0);
    Require(error.m_Code == "E0100" && error.m_Message == "unknown type 'Missing'" && error.m_Span.m_Start == 80 &&
                error.m_Span.m_End == 85 && error.m_Facts && error.m_Facts->m_Rule == "resolution.unknown-type",
            "failed type reported a cascade or lost its origin");
    const auto& module = unit.m_Module;
    Require(module.m_Structures.at(0).m_Poisoned && module.m_Structures.at(1).m_Poisoned &&
                module.m_Enumerations.at(0).m_Poisoned && module.m_Aliases.at(0).m_Poisoned &&
                module.m_Functions.at(0).m_Poisoned && !module.m_Functions.at(1).m_Poisoned,
            "poison did not follow the declaration dependency chain");
}

void TestLayoutCycle()
{
    const auto k_Program = CheckModule("struct A {b:B;} struct B {a:A;} fn use(a:A):B{return a.b;} fn clean(){}", true);
    const auto& unit = *k_Program.m_Units[0];
    const auto& error = unit.m_Source->m_Diagnostics.at(0);
    Require(error.m_Code == "E0102" && error.m_Message == "recursive by-value struct layout involving test::A" &&
                error.m_Span.m_Start == 13 && error.m_Span.m_End == 28,
            "layout cycle changed primary diagnostic");
    Require(unit.m_Module.m_Structures.at(0).m_Poisoned && unit.m_Module.m_Structures.at(1).m_Poisoned &&
                unit.m_Module.m_Functions.at(0).m_Poisoned && !unit.m_Module.m_Functions.at(1).m_Poisoned,
            "failed layout did not invalidate active declarations only");
}

void TestDuplicate()
{
    const auto k_Program = CheckModule("struct A{x:i32;} struct A{x:i32;} fn clean(){}", true);
    const auto& unit = *k_Program.m_Units[0];
    const auto& error = unit.m_Source->m_Diagnostics.at(0);
    Require(error.m_Code == "E0101" && error.m_Span.m_Start == 30 && error.m_Span.m_End == 46 &&
                !unit.m_Module.m_Structures.at(0).m_Poisoned && unit.m_Module.m_Structures.at(1).m_Poisoned &&
                !unit.m_Module.m_Functions.at(0).m_Poisoned,
            "duplicate invalidated the original declaration");
}

void RejectWrap(std::string_view body, std::string_view code, std::string_view message, size_t start)
{
    const auto k_Program = CheckModule(body, true);
    const auto& unit = *k_Program.m_Units[0];
    const auto& error = unit.m_Source->m_Diagnostics.at(0);
    Require(error.m_Code == code && error.m_Message == message && error.m_Span.m_Start == start &&
                error.m_Span.m_End == start + 5 && !unit.m_Module.m_Enumerations.at(0).m_Poisoned &&
                unit.m_Module.m_Enumerations.at(1).m_Poisoned,
            "wrap diagnostic target or recovery changed");
}

void TestWraps()
{
    CheckModule("enum IoError{bad} enum H<T>{inner wraps T,} enum L{a wraps IoError,}");
    RejectWrap("enum IoError{bad} enum L{a wraps IoError,b wraps IoError,}", "E0304",
               "variants 'a' and 'b' both wrap test::IoError", 56);
    RejectWrap("enum IoError{bad} enum L{a wraps IoError?,}", "E0305",
               "`wraps` needs a nominal error type; test::IoError? (tuple, optional, "
               "reference, owner, pointer, array or Result) cannot be wrapped",
               40);
    RejectWrap("enum IoError{bad} enum H<T>{inner wraps T,io wraps IoError,}", "E0304",
               "a variant wrapping type parameter T must be the enum's only "
               "`wraps` variant (an instance could wrap one type twice)",
               47);
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestPropagation();
        Agni::TestLayoutCycle();
        Agni::TestDuplicate();
        Agni::TestWraps();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
