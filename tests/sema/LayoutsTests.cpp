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

namespace Agni {
namespace {
using testing::CheckModule;
using testing::Require;

constexpr std::string_view kNested =
    "struct Leaf{a:u8;b:u32;} struct Outer{tag:u8;value:Leaf;tail:u16[3];}";

void TestNested() {
  const auto program = CheckModule(kNested);
  const auto& outer = program.m_Units[0]->m_Module.m_Structures.at(1);
  const auto record = record_layout(program, outer);
  Require(record.whole.m_Size == 20 && record.whole.m_Align == 4 &&
              record.fields.size() == 3 && record.fields.at(0).offset == 0 &&
              record.fields.at(1).offset == 4 &&
              record.fields.at(2).offset == 12 &&
              record.fields.at(2).storage.m_Size == 6 &&
              program.m_NominalDepths->at("test.Outer") == 2,
          "nested record offsets or aggregate depth changed");
  const auto storage = storage_layout(program, outer.m_Type);
  Require(
      storage.m_Size == record.whole.m_Size && storage.m_Align == record.whole.m_Align,
      "stored and reported layouts disagree");
}

void TestRecordRules() {
  const auto program = CheckModule(
      "c union U{a:u8;b:u64;} @layout::packed(1) c struct P{a:u8;b:u64;} "
      "@layout::align(16) struct A{x:u8;}");
  const auto& declarations = program.m_Units[0]->m_Module.m_Structures;
  const auto overlap = record_layout(program, declarations.at(0));
  Require(overlap.whole.m_Size == 8 && overlap.whole.m_Align == 8 &&
              overlap.fields.at(1).offset == 0,
          "union alternatives stopped overlapping");
  const auto packed = record_layout(program, declarations.at(1));
  Require(packed.whole.m_Size == 9 && packed.whole.m_Align == 1 &&
              packed.fields.at(1).offset == 1,
          "packed field alignment changed");
  const auto aligned = record_layout(program, declarations.at(2));
  Require(aligned.whole.m_Size == 16 && aligned.whole.m_Align == 16,
          "record alignment did not round up total size");
}

void TestInstances() {
  const auto program = CheckModule(
      "struct Box<T>{value:T;} struct Outer{a:Box<u64>;b:Box<u8>;}");
  Require(program.m_NominalLayouts->at("test.Box<u64>").m_Size == 8 &&
              program.m_NominalLayouts->at("test.Box<u8>").m_Size == 1 &&
              program.m_NominalLayouts->at("test.Outer").m_Size == 16 &&
              !program.m_NominalLayouts->contains("test.Box"),
          "generic layouts were merged or the template was measured");
  const auto recursive = CheckModule("struct List{next:own List?;}");
  Require(recursive.m_NominalLayouts->at("test.List").m_Size == 16,
          "owning indirection did not terminate layout");
  const auto sizes =
      CheckModule("struct Optional{value:i32?;} struct Vector{v:f32x4;}");
  Require(sizes.m_NominalLayouts->at("test.Optional").m_Size == 8 &&
              sizes.m_NominalLayouts->at("test.Vector").m_Size == 16,
          "optional or vector storage changed");
}

void TestWorkerLayouts() {
  auto program = CheckModule(kNested);
  const auto& unit = *program.m_Units[0];
  const auto& outer = unit.m_Module.m_Structures.at(1);
  program.m_NominalLayouts->erase("test.Outer");
  program.m_NominalDepths->erase("test.Outer");
  WorkerLayouts worker;
  std::set<std::string> active;
  const auto [layout, depth] = MeasureLayout(
      program, &worker, active, outer.m_Type, *unit.m_Source, outer.m_Span);
  Require(active.empty() && layout.m_Size == 20 && depth == 2 &&
              worker.layouts.size() == 1 &&
              worker.layouts.at("test.Outer").m_Size == 20 &&
              worker.depths.at("test.Outer") == 2 &&
              !program.m_NominalLayouts->contains("test.Outer") &&
              !program.m_NominalDepths->contains("test.Outer"),
          "worker bypassed shared measurements or wrote into program state");
  const auto [shared, shared_depth] = MeasureLayout(
      program, nullptr, active, outer.m_Type, *unit.m_Source, outer.m_Span);
  Require(shared.m_Size == layout.m_Size && shared_depth == depth &&
              program.m_NominalLayouts->at("test.Outer").m_Size == 20 &&
              program.m_NominalDepths->at("test.Outer") == 2,
          "serial measurement failed to publish the nominal layout");
}

void TestLimit() {
  const auto program = CheckModule("struct Big{data:u64[131073];}", true);
  const auto& error = program.m_Units[0]->m_Source->m_Diagnostics.at(0);
  Require(error.m_Code == "E0002" &&
              error.m_Message == "aggregate layout exceeds 1 MiB" &&
              error.m_Span.m_Start == 13 && error.m_Span.m_End == 42,
          "oversized aggregate diagnostic changed");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestNested();
    Agni::TestRecordRules();
    Agni::TestInstances();
    Agni::TestLimit();
    Agni::TestWorkerLayouts();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
