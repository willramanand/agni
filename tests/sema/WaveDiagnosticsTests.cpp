#include "sema/body/WaveDiagnostics.hpp"

#include <exception>
#include <iostream>
#include <memory>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerOutcome.hpp"
#include "source/SourceFile.hpp"
namespace Agni
{
namespace
{
using Testing::Require;
void TestWave()
{
    Program program;
    program.m_Units.push_back(Testing::ParseModule("", "root", false));
    program.m_Units.push_back(Testing::ParseModule("", "lib", false));
    program.m_Units.push_back(std::make_unique<Unit>());
    program.m_Units.emplace_back();
    auto& root = *program.m_Units[0]->m_Source;
    auto& lib = *program.m_Units[1]->m_Source;
    root.m_Diagnostics.emplace_back().m_Code = "baseline";
    lib.m_Warnings.emplace_back().m_Code = "earlier";
    WaveDiagnostics wave(program);
    root.m_Diagnostics.emplace_back().m_Code = "first";
    root.m_Diagnostics.emplace_back().m_Code = "second";
    root.m_Diagnostics.emplace_back().m_Code = "third";
    root.m_Warnings.emplace_back().m_Code = "warn";
    lib.m_Diagnostics.emplace_back().m_Code = "other";
    lib.m_Warnings.emplace_back().m_Code = "extra";
    std::vector<Diagnostic> diagnostics;
    std::vector<Diagnostic> warnings;
    WorkerOutcome slot;
    slot.m_DiagCount = 2;
    wave.AssignSlot(0, slot, diagnostics, warnings);
    Require(diagnostics.size() == 2 && diagnostics[0].m_Code == "first" && diagnostics[1].m_Code == "second" &&
                warnings.empty(),
            "first slot lost order");
    slot.m_DiagCount = 1;
    slot.m_WarnCount = 1;
    wave.AssignSlot(1, slot, diagnostics, warnings);
    Require(diagnostics.size() == 1 && diagnostics.front().m_Code == "other" && warnings.size() == 1 &&
                warnings.front().m_Code == "extra",
            "unit cursors interfered");
    wave.AssignSlot(0, slot, diagnostics, warnings);
    Require(diagnostics.front().m_Code == "third" && warnings.front().m_Code == "warn", "second slot lost offset");
    wave.AssignSlot(0, slot, diagnostics, warnings);
    wave.AssignSlot(2, slot, diagnostics, warnings);
    Require(diagnostics.front().m_Code == "third" && warnings.front().m_Code == "warn", "empty range changed slot");
    wave.RestoreSources();
    Require(root.m_Diagnostics.size() == 1 && root.m_Diagnostics.front().m_Code == "baseline" &&
                root.m_Warnings.empty() && lib.m_Diagnostics.empty() && lib.m_Warnings.size() == 1 &&
                lib.m_Warnings.front().m_Code == "earlier",
            "wave retained or discarded diagnostics");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestWave();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
