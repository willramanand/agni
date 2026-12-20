#include "sema/body/Materialize.hpp"

#include <exception>
#include <iostream>
#include <memory>

#include "base/StringHash.hpp"
#include "CheckedModule.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/InstanceRequest.hpp"
#include "sema/passes/Units.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestMaterialization()
{
    Program program;
    program.m_Units.push_back(Testing::ParseModule("", "test", false));
    program.m_Units.push_back(Testing::ParseModule("", "lib", false));
    program.m_Structures = std::make_unique<StringUnorderedMap<Structure*>>();
    program.m_Enumerations = std::make_unique<StringUnorderedMap<Enumeration*>>();
    auto& unit = *program.m_Units[1];
    const ScopedUnitVisit k_Visit(program, &unit);
    unit.m_Source->m_Diagnostics.emplace_back().m_Code = "before";
    unit.m_Source->m_Warnings.emplace_back().m_Code = "earlier";
    program.m_Units[0]->m_Source->m_Diagnostics.emplace_back().m_Code = "other";
    DeferredInstanceRequest tuple;
    tuple.m_Kind = DeferredInstanceRequest::Kind::Tuple;
    tuple.m_Args = {Type{"i32"}, Type{"i32"}};
    InstanceMaterializer materializer(program);
    program.m_TypeNameBudget = 0;
    Require(!materializer.Try(unit, tuple), "speculation accepted failing tuple");
    Require(unit.m_Source->m_Diagnostics.size() == 1 && unit.m_Source->m_Diagnostics.front().m_Code == "before" &&
                unit.m_Source->m_Warnings.size() == 1 && unit.m_Source->m_Warnings.front().m_Code == "earlier" &&
                program.m_Units[0]->m_Source->m_Diagnostics.size() == 1,
            "failed speculation damaged existing diagnostics");
    Require(program.m_TupleStructures.empty() && program.m_Structures->empty() && program.m_UnsettledInstances.empty(),
            "failed tuple escaped speculation");
    program.m_TypeNameBudget = Program::k_MinimumTypeNameBudget;
    Require(materializer.Try(unit, tuple) && materializer.Try(unit, tuple), "tuple retry failed");
    Require(program.m_TupleStructures.size() == 1 &&
                program.m_Structures->at("(i32, i32)") == program.m_TupleStructures[0].get(),
            "retry did not reuse instance");
    // Only retained instances count. With nine bytes remaining, a ten-byte
    // name must fail every time while a nine-byte name still fits exactly.
    Require(program.m_InstanceNameBytes == 10, "retry charged a discarded or duplicate tuple");
    program.m_TypeNameBudget = 19;
    tuple.m_Args[1] = Type{"u64"};
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        Require(!materializer.Try(unit, tuple), "accepted an over-budget name");
        Require(program.m_InstanceNameBytes == 10 && program.m_TupleStructures.size() == 1 &&
                    unit.m_Source->m_Diagnostics.size() == 1 && unit.m_Source->m_Warnings.size() == 1,
                "discard changed retained name bytes or diagnostics");
    }
    tuple.m_Args[1] = Type{"u8"};
    Require(materializer.Try(unit, tuple) && program.m_InstanceNameBytes == program.m_TypeNameBudget &&
                program.m_TupleStructures.size() == 2,
            "discarded charges prevented an exact-budget tuple");
    Require(materializer.Try(unit, tuple) && program.m_InstanceNameBytes == 19, "duplicate tuple was charged twice");
    program.m_TypeNameBudget = Program::k_MinimumTypeNameBudget;
    program.m_Navigating = true;
    tuple.m_Args[1] = Type{"u64"};
    Require(!materializer.Try(unit, tuple) && program.m_TupleStructures.size() == 2,
            "non-diagnostic failure escaped speculation");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestMaterialization();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
