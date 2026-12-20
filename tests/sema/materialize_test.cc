#include "sema/body/materialize.h"

#include <exception>
#include <iostream>
#include <memory>

#include "base/StringHash.hpp"
#include "checked_module.h"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/instance_request.h"
#include "sema/passes/units.h"

namespace Agni {
namespace {
using testing::Require;
void TestMaterialization() {
  Program program;
  program.units.push_back(testing::ParseModule("", "test", false));
  program.units.push_back(testing::ParseModule("", "lib", false));
  program.structures = std::make_unique<StringUnorderedMap<Structure*>>();
  program.enumerations = std::make_unique<StringUnorderedMap<Enumeration*>>();
  auto& unit = *program.units[1];
  const ScopedUnitVisit visit(program, &unit);
  unit.source->m_Diagnostics.emplace_back().m_Code = "before";
  unit.source->m_Warnings.emplace_back().m_Code = "earlier";
  program.units[0]->source->m_Diagnostics.emplace_back().m_Code = "other";
  DeferredInstanceRequest tuple;
  tuple.kind = DeferredInstanceRequest::Kind::kTuple;
  tuple.args = {Type{"i32"}, Type{"i32"}};
  InstanceMaterializer materializer(program);
  program.type_name_budget = 0;
  Require(!materializer.Try(unit, tuple), "speculation accepted failing tuple");
  Require(unit.source->m_Diagnostics.size() == 1 &&
              unit.source->m_Diagnostics.front().m_Code == "before" &&
              unit.source->m_Warnings.size() == 1 &&
              unit.source->m_Warnings.front().m_Code == "earlier" &&
              program.units[0]->source->m_Diagnostics.size() == 1,
          "failed speculation damaged existing diagnostics");
  Require(program.tuple_structures.empty() && program.structures->empty() &&
              program.unsettled_instances.empty(),
          "failed tuple escaped speculation");
  program.type_name_budget = Program::minimum_type_name_budget;
  Require(materializer.Try(unit, tuple) && materializer.Try(unit, tuple),
          "tuple retry failed");
  Require(program.tuple_structures.size() == 1 &&
              program.structures->at("(i32, i32)") ==
                  program.tuple_structures[0].get(),
          "retry did not reuse instance");
  // Only retained instances count. With nine bytes remaining, a ten-byte
  // name must fail every time while a nine-byte name still fits exactly.
  Require(program.instance_name_bytes == 10,
          "retry charged a discarded or duplicate tuple");
  program.type_name_budget = 19;
  tuple.args[1] = Type{"u64"};
  for (int attempt = 0; attempt < 3; ++attempt) {
    Require(!materializer.Try(unit, tuple), "accepted an over-budget name");
    Require(program.instance_name_bytes == 10 &&
                program.tuple_structures.size() == 1 &&
                unit.source->m_Diagnostics.size() == 1 &&
                unit.source->m_Warnings.size() == 1,
            "discard changed retained name bytes or diagnostics");
  }
  tuple.args[1] = Type{"u8"};
  Require(materializer.Try(unit, tuple) &&
              program.instance_name_bytes == program.type_name_budget &&
              program.tuple_structures.size() == 2,
          "discarded charges prevented an exact-budget tuple");
  Require(materializer.Try(unit, tuple) && program.instance_name_bytes == 19,
          "duplicate tuple was charged twice");
  program.type_name_budget = Program::minimum_type_name_budget;
  program.navigating = true;
  tuple.args[1] = Type{"u64"};
  Require(
      !materializer.Try(unit, tuple) && program.tuple_structures.size() == 2,
      "non-diagnostic failure escaped speculation");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestMaterialization();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
