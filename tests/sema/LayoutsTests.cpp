#include <exception>
#include <iostream>
#include <set>
#include <string>
#include <string_view>

#include "CheckedModule.hpp"
#include "ir/data_layout.h"
#include "model/Unit.hpp"
#include "sema/types/NominalLayout.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::CheckModule;
using Testing::Require;

constexpr std::string_view k_Nested = "struct Leaf{a:u8;b:u32;} struct Outer{tag:u8;value:Leaf;tail:u16[3];}";

void TestNested()
{
    const auto k_Program = CheckModule(k_Nested);
    const auto& outer = k_Program.m_Units[0]->m_Module.m_Structures.at(1);
    const auto k_Record = record_layout(k_Program, outer);
    Require(k_Record.whole.m_Size == 20 && k_Record.whole.m_Align == 4 && k_Record.fields.size() == 3 &&
                k_Record.fields.at(0).offset == 0 && k_Record.fields.at(1).offset == 4 &&
                k_Record.fields.at(2).offset == 12 && k_Record.fields.at(2).storage.m_Size == 6 &&
                k_Program.m_NominalDepths->at("test.Outer") == 2,
            "nested record offsets or aggregate depth changed");
    const auto k_Storage = storage_layout(k_Program, outer.m_Type);
    Require(k_Storage.m_Size == k_Record.whole.m_Size && k_Storage.m_Align == k_Record.whole.m_Align,
            "stored and reported layouts disagree");
}

void TestRecordRules()
{
    const auto k_Program = CheckModule("c union U{a:u8;b:u64;} @Layout::packed(1) c struct P{a:u8;b:u64;} "
                                       "@Layout::align(16) struct A{x:u8;}");
    const auto& declarations = k_Program.m_Units[0]->m_Module.m_Structures;
    const auto k_Overlap = record_layout(k_Program, declarations.at(0));
    Require(k_Overlap.whole.m_Size == 8 && k_Overlap.whole.m_Align == 8 && k_Overlap.fields.at(1).offset == 0,
            "union alternatives stopped overlapping");
    const auto k_Packed = record_layout(k_Program, declarations.at(1));
    Require(k_Packed.whole.m_Size == 9 && k_Packed.whole.m_Align == 1 && k_Packed.fields.at(1).offset == 1,
            "packed field alignment changed");
    const auto k_Aligned = record_layout(k_Program, declarations.at(2));
    Require(k_Aligned.whole.m_Size == 16 && k_Aligned.whole.m_Align == 16,
            "record alignment did not round up total size");
}

void TestInstances()
{
    const auto k_Program = CheckModule("struct Box<T>{value:T;} struct Outer{a:Box<u64>;b:Box<u8>;}");
    Require(k_Program.m_NominalLayouts->at("test.Box<u64>").m_Size == 8 &&
                k_Program.m_NominalLayouts->at("test.Box<u8>").m_Size == 1 &&
                k_Program.m_NominalLayouts->at("test.Outer").m_Size == 16 &&
                !k_Program.m_NominalLayouts->contains("test.Box"),
            "generic layouts were merged or the template was measured");
    const auto k_Recursive = CheckModule("struct List{next:own List?;}");
    Require(k_Recursive.m_NominalLayouts->at("test.List").m_Size == 16, "owning indirection did not terminate layout");
    const auto k_Sizes = CheckModule("struct Optional{value:i32?;} struct Vector{v:f32x4;}");
    Require(k_Sizes.m_NominalLayouts->at("test.Optional").m_Size == 8 &&
                k_Sizes.m_NominalLayouts->at("test.Vector").m_Size == 16,
            "optional or vector storage changed");
}

void TestWorkerLayouts()
{
    auto program = CheckModule(k_Nested);
    const auto& unit = *program.m_Units[0];
    const auto& outer = unit.m_Module.m_Structures.at(1);
    program.m_NominalLayouts->erase("test.Outer");
    program.m_NominalDepths->erase("test.Outer");
    WorkerLayouts worker;
    std::set<std::string> active;
    const auto [k_Layout, k_Depth] =
        MeasureLayout(program, &worker, active, outer.m_Type, *unit.m_Source, outer.m_Span);
    Require(active.empty() && k_Layout.m_Size == 20 && k_Depth == 2 && worker.m_Layouts.size() == 1 &&
                worker.m_Layouts.at("test.Outer").m_Size == 20 && worker.m_Depths.at("test.Outer") == 2 &&
                !program.m_NominalLayouts->contains("test.Outer") && !program.m_NominalDepths->contains("test.Outer"),
            "worker bypassed shared measurements or wrote into program state");
    const auto [k_Shared, k_SharedDepth] =
        MeasureLayout(program, nullptr, active, outer.m_Type, *unit.m_Source, outer.m_Span);
    Require(k_Shared.m_Size == k_Layout.m_Size && k_SharedDepth == k_Depth &&
                program.m_NominalLayouts->at("test.Outer").m_Size == 20 &&
                program.m_NominalDepths->at("test.Outer") == 2,
            "serial measurement failed to publish the nominal layout");
}

void TestLimit()
{
    const auto k_Program = CheckModule("struct Big{data:u64[131073];}", true);
    const auto& error = k_Program.m_Units[0]->m_Source->m_Diagnostics.at(0);
    Require(error.m_Code == "E0002" && error.m_Message == "aggregate layout exceeds 1 MiB" &&
                error.m_Span.m_Start == 13 && error.m_Span.m_End == 42,
            "oversized aggregate diagnostic changed");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestNested();
        Agni::TestRecordRules();
        Agni::TestInstances();
        Agni::TestLimit();
        Agni::TestWorkerLayouts();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
