#include <cstddef>
#include <cstdint>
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

void TestAnnotationTargets()
{
    const auto k_Program = CheckModule(
        R"(enum Color {red,blue,} struct Inner{a:u8;} @meta::annotation("struct","enum","field","variant","fn") struct Tag {flags:u8[3];inner:Inner;color:Color;})");
    const auto& records = k_Program.m_Units[0]->m_Module.m_Structures;
    Require(records.at(0).m_MetaAnnotationTargets == 0 && records.at(1).m_MetaAnnotationTargets == 31 &&
                !records.at(1).m_Poisoned,
            "annotation target mask or nested field representation changed");
    const auto k_Field = CheckModule(R"(@meta::annotation("field") struct Tag {bits:u8;})");
    Require(k_Field.m_Units[0]->m_Module.m_Structures.at(0).m_MetaAnnotationTargets == 4,
            "field annotation target changed");
}

void Reject(std::string_view body, std::string_view code, std::string_view message, size_t start, size_t end,
            uint8_t targets)
{
    const auto k_Program = CheckModule(body, true);
    const auto& unit = *k_Program.m_Units[0];
    const auto& error = unit.m_Source->m_Diagnostics.at(0);
    Require(error.m_Code == code && error.m_Message == message && error.m_Span.m_Start == start &&
                error.m_Span.m_End == end,
            "annotation diagnostic changed");
    const auto& tag = unit.m_Module.m_Structures.at(0);
    Require(tag.m_Poisoned && tag.m_MetaAnnotationTargets == targets,
            "target registration moved across declaration failure");
}

void TestRejections()
{
    Reject(R"(@meta::annotation("field") pub struct Tag {bits:u8;})", "E0807",
           "@meta::annotation struct 'Tag' must be Copy", 13, 65, 4);
    Reject(R"(@meta::annotation("field") struct Tag<T> {bits:T;})", "E0901",
           "generic `@meta::annotation` structs are not supported", 13, 63, 4);
    Reject(R"(enum Color {red{a:u8},blue,} @meta::annotation("enum") struct Tag {color:Color;})", "E0807",
           "@meta::annotation struct 'Tag' field 'color' has "
           "non-const-representable type `test::Color (payload-carrying enum)`",
           80, 92, 2);
    Reject(R"(@meta::annotation("field","fn") struct Tag {bits:u8?;})", "E0807",
           "@meta::annotation struct 'Tag' field 'bits' has "
           "non-const-representable type `u8?`",
           57, 66, 20);
    Reject(R"(@meta::annotation("field") struct Broken {bits:Missing;})", "E0100", "unknown type 'Missing'", 55, 68, 0);
}
} // namespace
} // namespace Agni

auto main() -> int
{
    try
    {
        Agni::TestAnnotationTargets();
        Agni::TestRejections();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
