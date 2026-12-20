#include "ir/Reflection.hpp"

#include <cstdio>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "base/StringHash.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "target.hpp"

namespace
{

using Agni::Program;
using Agni::Structure;
using Agni::Type;

void Check(bool passed, const char* description)
{
    if (!passed)
    {
        throw std::runtime_error(description);
    }
}

void CheckFailure(const Program& program, const Type& type, std::string_view expected)
{
    std::string why;
    Check(!Agni::ReflectDescriptor(program, type, why) && why == expected, "unexpected descriptor diagnostic");
}

void CheckFields(Program& program, Structure& record, const Type& type)
{
    record.m_Fields.push_back({"private", Type("i32"), {}, false});
    record.m_Fields.push_back({"count", Type("u32"), {}, true});
    record.m_Fields.push_back(
        {"address", Type::Compose(Type::Form::Optional, Type::Compose(Type::Form::Pointer, Type("u8"))), {}, true});
    auto& link = record.m_Fields.back().m_Annotations.emplace_back();
    link.m_Space = "link";
    link.m_Name = "name";
    link.m_Text = "resolve_entry";

    CheckFailure(program, type, "Table is not a reflect struct; declare `reflect struct`");
    record.m_Reflect = true;
    // Private fields affect offsets but do not appear in the wire descriptor.
    constexpr char k_Descriptor[] = "Table\0"
                                    "16\0"
                                    "8\0"
                                    "count\0"
                                    "4\0"
                                    "4\0"
                                    "7\0"
                                    "0\0"
                                    "\0"
                                    "address\0"
                                    "8\0"
                                    "8\0"
                                    "15\0"
                                    "1\0"
                                    "resolve_entry\0";
    std::string why;
    Check(Agni::ReflectDescriptor(program, type, why) == std::string_view(k_Descriptor, sizeof(k_Descriptor) - 1),
          "descriptor wire spelling changed");
    link.m_Text = std::string("symbol\0extra", 12);
    CheckFailure(program, type,
                 "field `address` of reflect struct Table has `@link::name` text "
                 "that is not a plain ASCII C identifier");
    record.m_CUnion = true;
    CheckFailure(program, type,
                 "reflect struct Table has no byte offset per field (a `c union` "
                 "or bitfields); v1 reflects plain fields");
}

void CheckKinds(Program& program)
{
    auto target = Agni::host_target();
    program.m_Target = &target;
    target.pointer_bits = 32;
    Check(Agni::ReflectKind(program, Type("usize")) == 7 && Agni::ReflectKind(program, Type("isize")) == 3,
          "32-bit integer reflection");
    target.pointer_bits = 64;
    Check(Agni::ReflectKind(program, Type("usize")) == 8 && Agni::ReflectKind(program, Type("isize")) == 4,
          "64-bit integer reflection");
    program.m_Target = &Agni::host_target();
    Check(Agni::ReflectKind(program, Type("Table")) == 11, "record reflection");
    Check(Agni::ReflectTypeName(Type::Array(Type("pkg.Widget"), 3)) == "pkg::Widget[3]",
          "qualified names in composed types");
}

} // namespace

auto main() -> int
try
{
    Structure record;
    record.m_Name = "Table";
    Program program;
    program.m_Structures = std::make_unique<Agni::StringUnorderedMap<Structure*>>();
    program.m_Structures->emplace(record.m_Name, &record);
    CheckFields(program, record, Type("Table"));
    CheckKinds(program);

    // The lookup used by lowering requires an actual enum declaration.
    const Type k_Tag("Tag");
    Check(!program.IsConcreteEnum(k_Tag), "missing enumeration table");
    Agni::Enumeration enumeration;
    program.m_Enumerations = std::make_unique<Agni::StringUnorderedMap<Agni::Enumeration*>>();
    program.m_Enumerations->emplace("Tag", &enumeration);
    auto parameter = k_Tag;
    parameter.m_Form = Type::Form::Parameter;
    Check(program.IsConcreteEnum(k_Tag) && !program.IsConcreteEnum(parameter),
          "generic bound treated as a concrete declaration");
    return 0;
}
catch (const std::exception& e)
{
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
