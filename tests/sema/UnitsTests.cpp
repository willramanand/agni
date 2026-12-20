#include "sema/passes/Units.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

#include "model/Arena.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/passes/Prepare.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
void Require(bool value, const char* message)
{
    if (!value)
    {
        throw std::runtime_error(message);
    }
}

auto MakeProgram() -> Program
{
    Program program;
    for (size_t i = 0; i < 4; ++i)
    {
        auto& unit = *program.m_Units.emplace_back(std::make_unique<Unit>());
        unit.m_Storage = std::make_unique<Source>();
        unit.m_Source = unit.m_Storage.get();
        unit.m_Source->m_Text = "module example;";
    }
    program.m_Order = {3, 1, 2, 0};
    return program;
}

void TestOrders()
{
    auto program = MakeProgram();
    {
        const PhaseUnits k_Full(program, CheckScope::Full);
        Require(std::ranges::equal(k_Full.DeclarationOrder(), std::vector<size_t>{0, 1, 2, 3}) &&
                    &k_Full.DependencyOrder() == &program.m_Order && !k_Full.HasHydrated() &&
                    !k_Full.RetainEntryChecks(),
                "ordinary check changed loader order");
        PrepareCheck(program, k_Full);
        Require(program.m_Structures && program.m_Enumerations && program.m_TypeNameBytesPrior == 0,
                "full check did not create fresh nominal tables");
    }
    program.m_Units[1]->m_SnapshotHydrated = true;
    program.m_Units[3]->m_SnapshotHydrated = true;
    program.m_TypeNameBytesFull = 41;
    const auto* structures = program.m_Structures.get();
    const auto* enumerations = program.m_Enumerations.get();
    {
        const PhaseUnits k_Snapshot(program, CheckScope::DependencySnapshot);
        Require(k_Snapshot.HasHydrated() && k_Snapshot.RetainEntryChecks() &&
                    std::ranges::equal(k_Snapshot.DeclarationOrder(), std::vector<size_t>{0, 2}) &&
                    k_Snapshot.DependencyOrder() == std::vector<size_t>{2, 0},
                "snapshot filtering or entry retention changed");
        PrepareCheck(program, k_Snapshot);
        Require(program.m_Structures.get() == structures && program.m_Enumerations.get() == enumerations &&
                    program.m_TypeNameBytesPrior == 41,
                "snapshot state was discarded");
    }
    const PhaseUnits k_Root(program, CheckScope::RootOnly);
    Require(k_Root.RootOnly() && !k_Root.HasHydrated() &&
                std::ranges::equal(k_Root.DeclarationOrder(), std::vector<size_t>{0}) &&
                k_Root.DependencyOrder() == std::vector<size_t>{0},
            "root-only check visited dependencies");
    program.m_TypeNameBudget = Program::k_MinimumTypeNameBudget + 1;
    program.m_AliasResultBudget = Program::k_MinimumAliasResultBudget + 1;
    PrepareCheck(program, k_Root);
    Require(program.m_RootRechecking && program.m_TypeNameBytesPrior == 41 &&
                program.m_TypeNameBudget == Program::k_MinimumTypeNameBudget &&
                program.m_AliasResultBudget == Program::k_MinimumAliasResultBudget,
            "root check did not reset budgets");
}

void TestNestedVisits()
{
    auto program = MakeProgram();
    auto& first = *program.m_Units[0];
    const auto& second = *program.m_Units[1];
    const auto* initial = g_CurrentAstArena;
    Module edited;
    {
        const ScopedUnitVisit k_Outer(program, &first);
        Require(program.m_CheckingUnit == &first && g_CurrentAstArena &&
                    g_CurrentAstArena == first.m_Module.m_Arena.get(),
                "normal visit selected the wrong arena");
        struct Interrupted : std::exception
        {
        };
        try
        {
            const ScopedUnitVisit k_Inner(program, &second, EnsureArena(edited).get());
            Require(program.m_CheckingUnit == &second && g_CurrentAstArena == edited.m_Arena.get() &&
                        !second.m_Module.m_Arena,
                    "dirty visit allocated in the old body");
            throw Interrupted{};
        }
        catch (const Interrupted&)
        {
            Require(program.m_CheckingUnit == &first && g_CurrentAstArena == first.m_Module.m_Arena.get(),
                    "interrupted visit failed to restore the parent");
        }
    }
    Require(!program.m_CheckingUnit && g_CurrentAstArena == initial, "visit escaped the check");
}
} // namespace
} // namespace Agni

auto main() -> int
{
    try
    {
        Agni::TestOrders();
        Agni::TestNestedVisits();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
