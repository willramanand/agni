#include "ir/Reflection.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "base/StringHash.hpp"
#include "ir/CheckedShape.hpp"
#include "ir/TypeShape.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "Target.hpp"

#include <cstddef>
#include <cstdint>
#include <set>
#include <vector>

namespace
{

using Agni::Program;
using Agni::Structure;
using Agni::Type;

void Check(bool passed, const char* description)
{
    if (!passed)
    {
        std::fprintf(stderr, "%s\n", description);
        std::exit(1);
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
    auto target = Agni::HostTarget();
    program.m_Target = &target;
    target.m_PointerBits = 32;
    Check(Agni::ReflectKind(program, Type("usize")) == 7 && Agni::ReflectKind(program, Type("isize")) == 3,
          "32-bit integer reflection");
    target.m_PointerBits = 64;
    Check(Agni::ReflectKind(program, Type("usize")) == 8 && Agni::ReflectKind(program, Type("isize")) == 4,
          "64-bit integer reflection");
    program.m_Target = &Agni::HostTarget();
    Check(Agni::ReflectKind(program, Type("Table")) == 11, "record reflection");
    Check(Agni::ReflectTypeName(Type::Array(Type("pkg.Widget"), 3)) == "pkg::Widget[3]",
          "qualified names in composed types");
}

void CheckPackedReflection()
{
    const auto k_Target = Agni::HostTarget();
    const auto k_MakePacked = [](std::uint64_t cap)
    {
        Agni::BuiltinAnnotation ann{};
        ann.m_Space = "layout";
        ann.m_Name = "packed";
        if (cap != 0)
        {
            ann.m_Number = cap;
        }
        return ann;
    };
    Structure unaligned;
    unaligned.m_Name = "PackedScalar";
    unaligned.m_Reflect = true;
    unaligned.m_Annotations = {k_MakePacked(0)};
    unaligned.m_Fields.push_back({"pad", Type("u8"), {}, false});
    unaligned.m_Fields.push_back({"val", Type("u32"), {}, true});

    Structure alignedOffsetStillPacked;
    alignedOffsetStillPacked.m_Name = "PackedU16";
    alignedOffsetStillPacked.m_Reflect = true;
    alignedOffsetStillPacked.m_Annotations = {k_MakePacked(0)};
    alignedOffsetStillPacked.m_Fields.push_back({"a", Type("u8"), {}, false});
    alignedOffsetStillPacked.m_Fields.push_back({"b", Type("u8"), {}, false});
    alignedOffsetStillPacked.m_Fields.push_back({"c", Type("u16"), {}, true});

    Structure naturalPacked;
    naturalPacked.m_Name = "PackedBytes";
    naturalPacked.m_Reflect = true;
    naturalPacked.m_Annotations = {k_MakePacked(0)};
    naturalPacked.m_Fields.push_back({"a", Type("u8"), {}, true});
    naturalPacked.m_Fields.push_back({"b", Type("u8"), {}, true});

    Structure packedFour;
    packedFour.m_Name = "PackedFour";
    packedFour.m_Reflect = true;
    packedFour.m_Annotations = {k_MakePacked(4)};
    packedFour.m_Fields.push_back({"a", Type("u32"), {}, true});
    packedFour.m_Fields.push_back({"b", Type("u32"), {}, true});

    Structure inner;
    inner.m_Name = "Inner";
    inner.m_Fields.push_back({"x", Type("u32"), {}, true});

    Structure packedNested;
    packedNested.m_Name = "PackedNested";
    packedNested.m_Reflect = true;
    packedNested.m_Annotations = {k_MakePacked(0)};
    packedNested.m_Fields.push_back({"pad", Type("u8"), {}, false});
    packedNested.m_Fields.push_back({"inner", Type("Inner"), {}, true});

    Structure privateUnaligned;
    privateUnaligned.m_Name = "PackedPrivate";
    privateUnaligned.m_Reflect = true;
    privateUnaligned.m_Annotations = {k_MakePacked(0)};
    privateUnaligned.m_Fields.push_back({"secret", Type("u32"), {}, false});
    privateUnaligned.m_Fields.push_back({"tag", Type("u8"), {}, true});

    Program program;
    program.m_Target = &k_Target;
    program.m_Structures = std::make_unique<Agni::StringUnorderedMap<Structure*>>();
    program.m_Structures->emplace("PackedScalar", &unaligned);
    program.m_Structures->emplace("PackedU16", &alignedOffsetStillPacked);
    program.m_Structures->emplace("PackedBytes", &naturalPacked);
    program.m_Structures->emplace("PackedFour", &packedFour);
    program.m_Structures->emplace("Inner", &inner);
    program.m_Structures->emplace("PackedNested", &packedNested);
    program.m_Structures->emplace("PackedPrivate", &privateUnaligned);

    std::string why;
    Check(!Agni::ReflectDescriptor(program, Type("PackedScalar"), why) &&
              why.find("unaligned field `val`") != std::string::npos,
          "packed unaligned scalar must be refused");
    why.clear();
    Check(!Agni::ReflectDescriptor(program, Type("PackedU16"), why) &&
              why.find("unaligned field `c`") != std::string::npos,
          "packed u16 with reduced alignment must be refused");
    why.clear();
    Check(Agni::ReflectDescriptor(program, Type("PackedBytes"), why).has_value(),
          "naturally aligned packed byte struct must be accepted");
    why.clear();
    Check(Agni::ReflectDescriptor(program, Type("PackedFour"), why).has_value(),
          "packed(4) struct with u32 fields must be accepted");
    why.clear();
    Check(!Agni::ReflectDescriptor(program, Type("PackedNested"), why) &&
              why.find("unaligned field `inner`") != std::string::npos,
          "packed unaligned nested record must be refused");
    why.clear();
    Check(Agni::ReflectDescriptor(program, Type("PackedPrivate"), why).has_value(),
          "packed struct with only private unaligned field and pub aligned u8 must be accepted");
}

// CR-252: offset_of through packed nested structs must compute exact offsets without aborting.
void CheckPackedNestedOffsets()
{
    const auto k_MakePacked = [](std::uint64_t cap)
    {
        Agni::BuiltinAnnotation ann{};
        ann.m_Space = "layout";
        ann.m_Name = "packed";
        if (cap != 0)
        {
            ann.m_Number = cap;
        }
        return ann;
    };
    Structure inner;
    inner.m_Name = "Inner";
    inner.m_Fields.push_back({"x", Type("u8"), {}, true});
    inner.m_Fields.push_back({"y", Type("u32"), {}, true});

    Structure packed1;
    packed1.m_Name = "Packed1";
    packed1.m_Annotations = {k_MakePacked(0)};
    packed1.m_Fields.push_back({"a", Type("u8"), {}, true});
    packed1.m_Fields.push_back({"inner", Type("Inner"), {}, true});

    Structure packed2;
    packed2.m_Name = "Packed2";
    packed2.m_Annotations = {k_MakePacked(2)};
    packed2.m_Fields.push_back({"a", Type("u8"), {}, true});
    packed2.m_Fields.push_back({"inner", Type("Inner"), {}, true});

    Structure outer;
    outer.m_Name = "Outer";
    outer.m_Fields.push_back({"lead", Type("u8"), {}, true});
    outer.m_Fields.push_back({"packed", Type("Packed1"), {}, true});

    Structure ordinary;
    ordinary.m_Name = "Ordinary";
    ordinary.m_Fields.push_back({"a", Type("u8"), {}, true});
    ordinary.m_Fields.push_back({"inner", Type("Inner"), {}, true});

    for (const char* abi : {"itanium", "msvc"})
    {
        auto target = Agni::HostTarget();
        target.m_Abi = abi;
        Program program;
        program.m_Target = &target;
        program.m_Structures = std::make_unique<Agni::StringUnorderedMap<Structure*>>();
        program.m_Structures->emplace("Inner", &inner);
        program.m_Structures->emplace("Packed1", &packed1);
        program.m_Structures->emplace("Packed2", &packed2);
        program.m_Structures->emplace("Outer", &outer);
        program.m_Structures->emplace("Ordinary", &ordinary);

        Agni::Lowering::IrTypes types;
        std::set<std::string> open;
        const auto k_P1 = Agni::CheckedIrShape(types, program, Type("Packed1"), open);
        Check(k_P1.has_value() && types.AllocSize(*k_P1) == 9 && types.Alignment(*k_P1) == 1,
              "packed(1) nested size/align mismatch");
        if (k_P1.has_value())
        {
            Check(Agni::Lowering::FieldOffset(types, *k_P1, {1, 0}) == 1 &&
                      Agni::Lowering::FieldOffset(types, *k_P1, {1, 1}) == 5 && !types.HasError(),
                  "packed(1) nested field offset mismatch");
        }

        open.clear();
        const auto k_P2 = Agni::CheckedIrShape(types, program, Type("Packed2"), open);
        Check(k_P2.has_value() && types.AllocSize(*k_P2) == 10 && types.Alignment(*k_P2) == 2,
              "packed(2) nested size/align mismatch");
        if (k_P2.has_value())
        {
            Check(Agni::Lowering::FieldOffset(types, *k_P2, {1, 0}) == 2 &&
                      Agni::Lowering::FieldOffset(types, *k_P2, {1, 1}) == 6 && !types.HasError(),
                  "packed(2) nested field offset mismatch");
        }

        open.clear();
        const auto k_Outer = Agni::CheckedIrShape(types, program, Type("Outer"), open);
        Check(k_Outer.has_value() && Agni::Lowering::FieldOffset(types, *k_Outer, {1, 1, 1}) == 6 && !types.HasError(),
              "outer->packed->inner nested offset mismatch");

        open.clear();
        const auto k_Ord = Agni::CheckedIrShape(types, program, Type("Ordinary"), open);
        Check(k_Ord.has_value() && Agni::Lowering::FieldOffset(types, *k_Ord, {1, 1}) == 8 && !types.HasError(),
              "ordinary nested offset mismatch");
    }
}

// CR-254: CheckedIrShape preserves nominal sharing on repeated-child DAGs and keeps distinct types/targets separate.
void CheckNominalSharingDag()
{
    constexpr std::size_t k_Levels = 40;
    std::vector<Structure> nodes(k_Levels + 1);
    nodes[0].m_Name = "L0";
    nodes[0].m_Fields.push_back({"a", Type("i64"), {}, true});
    nodes[0].m_Fields.push_back({"b", Type("i64"), {}, true});
    for (std::size_t i = 1; i <= k_Levels; ++i)
    {
        nodes[i].m_Name = "L" + std::to_string(i);
        const std::string k_Child = "L" + std::to_string(i - 1);
        nodes[i].m_Fields.push_back({"left", Type(k_Child), {}, true});
        nodes[i].m_Fields.push_back({"right", Type(k_Child), {}, true});
    }
    Structure distinctA;
    distinctA.m_Name = "DistinctA";
    distinctA.m_Fields.push_back({"x", Type("i32"), {}, true});
    distinctA.m_Fields.push_back({"y", Type("i32"), {}, true});
    Structure distinctB;
    distinctB.m_Name = "DistinctB";
    distinctB.m_Fields.push_back({"x", Type("i32"), {}, true});
    distinctB.m_Fields.push_back({"y", Type("i32"), {}, true});

    auto targetA = Agni::HostTarget();
    targetA.m_LlvmTriple = "x86_64-unknown-linux-gnu";
    targetA.m_Abi = "itanium";
    auto targetB = Agni::HostTarget();
    targetB.m_LlvmTriple = "x86_64-pc-windows-msvc";
    targetB.m_Abi = "msvc";

    Program programA;
    programA.m_Target = &targetA;
    programA.m_Structures = std::make_unique<Agni::StringUnorderedMap<Structure*>>();
    for (auto& node : nodes)
    {
        programA.m_Structures->emplace(node.m_Name, &node);
    }
    programA.m_Structures->emplace("DistinctA", &distinctA);
    programA.m_Structures->emplace("DistinctB", &distinctB);

    Program programB;
    programB.m_Target = &targetB;
    programB.m_Structures = std::make_unique<Agni::StringUnorderedMap<Structure*>>();
    for (auto& node : nodes)
    {
        programB.m_Structures->emplace(node.m_Name, &node);
    }
    programB.m_Structures->emplace("DistinctA", &distinctA);
    programB.m_Structures->emplace("DistinctB", &distinctB);

    Agni::Lowering::IrTypes types;
    std::set<std::string> open;
    const auto k_Root = Agni::CheckedIrShape(types, programA, Type("L40"), open);
    Check(k_Root.has_value() && !types.HasError(), "DAG shape failed");
    const uint64_t k_ExpectedSize = uint64_t{16} << k_Levels;
    if (k_Root.has_value())
    {
        Check(types.AllocSize(*k_Root) == k_ExpectedSize && types.Alignment(*k_Root) == 8, "DAG layout mismatch");
        const auto* rootFields = types.Fields(*k_Root);
        Check(rootFields && rootFields->size() == 2 && (*rootFields)[0] == (*rootFields)[1],
              "repeated DAG children must share the same nominal node");
    }

    open.clear();
    const auto k_A = Agni::CheckedIrShape(types, programA, Type("DistinctA"), open);
    open.clear();
    const auto k_B = Agni::CheckedIrShape(types, programA, Type("DistinctB"), open);
    Check(k_A.has_value() && k_B.has_value() && *k_A != *k_B && types.AllocSize(*k_A) == 8 &&
              types.AllocSize(*k_B) == 8,
          "distinct nominals with identical fields must remain distinct");

    open.clear();
    const auto k_AMsvc = Agni::CheckedIrShape(types, programB, Type("DistinctA"), open);
    Check(k_AMsvc.has_value() && k_A.has_value() && *k_AMsvc != *k_A,
          "distinct target contexts must not share cached nominal entry");
}

} // namespace

auto main() -> int
{
    Structure record;
    record.m_Name = "Table";
    Program program;
    program.m_Structures = std::make_unique<Agni::StringUnorderedMap<Structure*>>();
    program.m_Structures->emplace(record.m_Name, &record);
    CheckFields(program, record, Type("Table"));
    CheckKinds(program);
    CheckPackedReflection();
    CheckPackedNestedOffsets();
    CheckNominalSharingDag();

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
