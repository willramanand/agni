#include <exception>
#include <iostream>
#include <set>
#include <string>
#include <string_view>

#include "checked_module.h"
#include "ir/data_layout.h"
#include "model/Unit.hpp"
#include "sema/types/nominal_layout.h"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::CheckModule;
using testing::Require;

constexpr std::string_view kNested =
    "struct Leaf{a:u8;b:u32;} struct Outer{tag:u8;value:Leaf;tail:u16[3];}";

void TestNested() {
  const auto program = CheckModule(kNested);
  const auto& outer = program.units[0]->module.structures.at(1);
  const auto record = record_layout(program, outer);
  Require(record.whole.size == 20 && record.whole.align == 4 &&
              record.fields.size() == 3 && record.fields.at(0).offset == 0 &&
              record.fields.at(1).offset == 4 &&
              record.fields.at(2).offset == 12 &&
              record.fields.at(2).storage.size == 6 &&
              program.nominal_depths->at("test.Outer") == 2,
          "nested record offsets or aggregate depth changed");
  const auto storage = storage_layout(program, outer.type);
  Require(
      storage.size == record.whole.size && storage.align == record.whole.align,
      "stored and reported layouts disagree");
}

void TestRecordRules() {
  const auto program = CheckModule(
      "c union U{a:u8;b:u64;} @layout::packed(1) c struct P{a:u8;b:u64;} "
      "@layout::align(16) struct A{x:u8;}");
  const auto& declarations = program.units[0]->module.structures;
  const auto overlap = record_layout(program, declarations.at(0));
  Require(overlap.whole.size == 8 && overlap.whole.align == 8 &&
              overlap.fields.at(1).offset == 0,
          "union alternatives stopped overlapping");
  const auto packed = record_layout(program, declarations.at(1));
  Require(packed.whole.size == 9 && packed.whole.align == 1 &&
              packed.fields.at(1).offset == 1,
          "packed field alignment changed");
  const auto aligned = record_layout(program, declarations.at(2));
  Require(aligned.whole.size == 16 && aligned.whole.align == 16,
          "record alignment did not round up total size");
}

void TestInstances() {
  const auto program = CheckModule(
      "struct Box<T>{value:T;} struct Outer{a:Box<u64>;b:Box<u8>;}");
  Require(program.nominal_layouts->at("test.Box<u64>").size == 8 &&
              program.nominal_layouts->at("test.Box<u8>").size == 1 &&
              program.nominal_layouts->at("test.Outer").size == 16 &&
              !program.nominal_layouts->contains("test.Box"),
          "generic layouts were merged or the template was measured");
  const auto recursive = CheckModule("struct List{next:own List?;}");
  Require(recursive.nominal_layouts->at("test.List").size == 16,
          "owning indirection did not terminate layout");
  const auto sizes =
      CheckModule("struct Optional{value:i32?;} struct Vector{v:f32x4;}");
  Require(sizes.nominal_layouts->at("test.Optional").size == 8 &&
              sizes.nominal_layouts->at("test.Vector").size == 16,
          "optional or vector storage changed");
}

void TestWorkerLayouts() {
  auto program = CheckModule(kNested);
  const auto& unit = *program.units[0];
  const auto& outer = unit.module.structures.at(1);
  program.nominal_layouts->erase("test.Outer");
  program.nominal_depths->erase("test.Outer");
  WorkerLayouts worker;
  std::set<std::string> active;
  const auto [layout, depth] = MeasureLayout(
      program, &worker, active, outer.type, *unit.source, outer.span);
  Require(active.empty() && layout.size == 20 && depth == 2 &&
              worker.layouts.size() == 1 &&
              worker.layouts.at("test.Outer").size == 20 &&
              worker.depths.at("test.Outer") == 2 &&
              !program.nominal_layouts->contains("test.Outer") &&
              !program.nominal_depths->contains("test.Outer"),
          "worker bypassed shared measurements or wrote into program state");
  const auto [shared, shared_depth] = MeasureLayout(
      program, nullptr, active, outer.type, *unit.source, outer.span);
  Require(shared.size == layout.size && shared_depth == depth &&
              program.nominal_layouts->at("test.Outer").size == 20 &&
              program.nominal_depths->at("test.Outer") == 2,
          "serial measurement failed to publish the nominal layout");
}

void TestLimit() {
  const auto program = CheckModule("struct Big{data:u64[131073];}", true);
  const auto& error = program.units[0]->source->m_Diagnostics.at(0);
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
