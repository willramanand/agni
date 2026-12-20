#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <vector>

#include "CheckedModule.hpp"
#include "model/BodySummaries.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/body/Schedule.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestBatches()
{
    BodySummaries summaries;
    Program program;
    for (size_t i = 0; i < 6; ++i)
    {
        program.m_Units.push_back(std::make_unique<Unit>());
    }
    program.m_Units[1]->m_Imports["a"] = 3;
    program.m_Units[4]->m_Imports["b"] = 2;
    program.m_Units[0]->m_Imports["c"] = 3;
    program.m_Units[0]->m_ImportedSymbols["f"].m_Unit = 4;
    program.m_Units[3]->m_Imports["self"] = 3;
    program.m_Units[3]->m_Imports["absent"] = 5;
    program.m_Units[2]->m_ImportedSymbols["omitted"].m_Unit = 5;
    program.m_Units[2]->m_ImportedSymbols["missing"].m_Unit = 6;
    const std::vector<size_t> k_Order{3, 2, 4, 1, 0};
    using Batches = std::vector<std::vector<size_t>>;
    Require(PlanBodyBatches(program, k_Order) == Batches{k_Order}, "no-summary pass changed loader order");
    program.m_BodySummaries = &summaries;
    Require(PlanBodyBatches(program, k_Order) == Batches{{3, 2}, {4, 1}, {0}}, "wrong level or unstable import order");
    Require(PlanBodyBatches(program, {}) == Batches{{}}, "empty order lost empty batch");
}
void TestCapture()
{
    Source source;
    source.m_Diagnostics.emplace_back().m_Code = "old";
    source.m_Warnings.emplace_back().m_Code = "early";
    source.m_Diagnostics.emplace_back().m_Code = "d1";
    source.m_Diagnostics.emplace_back().m_Code = "d2";
    source.m_Warnings.emplace_back().m_Code = "w1";
    UnitPrefixCapture prefix;
    prefix.m_Stopped = true;
    prefix.Detach(source, 1, 1);
    Require(source.m_Diagnostics.size() == 1 && source.m_Warnings.size() == 1 &&
                source.m_Diagnostics[0].m_Code == "old" && source.m_Warnings[0].m_Code == "early",
            "prefix consumed earlier diagnostics");
    source.m_Diagnostics.emplace_back().m_Code = "mid";
    prefix.Restore(source);
    Require(prefix.m_Stopped && !prefix.m_Entered && source.m_Diagnostics.size() == 4 &&
                source.m_Warnings.size() == 2 && source.m_Diagnostics[1].m_Code == "mid" &&
                source.m_Diagnostics[2].m_Code == "d1" && source.m_Diagnostics[3].m_Code == "d2" &&
                source.m_Warnings[1].m_Code == "w1",
            "prefix lost diagnostics or stop state");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestBatches();
        Agni::TestCapture();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
