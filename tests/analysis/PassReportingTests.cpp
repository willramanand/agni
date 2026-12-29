#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <streambuf>
#include <vector>
#include "analysis/PassReport.hpp"
#include "analysis/Recheck.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "base/OriginWork.hpp"
#include "borrow/Check.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "Progress.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "StageTimer.hpp"
#include "support/StageTimer.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "WorkCounts.hpp"

namespace
{
void AddUnit(Agni::Program& program, std::string_view text, bool shipped)
{
    auto& unit = *program.m_Units.emplace_back(std::make_unique<Agni::Unit>());
    unit.m_Storage = std::make_unique<Agni::Source>();
    unit.m_Source = unit.m_Storage.get();
    unit.m_Source->m_Text = text;
    std::vector<Agni::Token> tokens;
    (void)Agni::TryLex(*unit.m_Source, tokens);
    (void)Agni::TryParse(*unit.m_Source, tokens, unit.m_Module);
    unit.m_Source->m_Path = unit.m_Module.m_Name + ".agni";
    unit.m_ShippedStd = shipped;
}

struct Capture final
{
    Agni::StageMap* m_PreviousStages;
    std::streambuf* m_PreviousErrors;

    Capture(Agni::StageMap& stages, std::ostringstream& lines)
        : m_PreviousStages(Agni::g_ActiveStages), m_PreviousErrors(std::cerr.rdbuf(lines.rdbuf()))
    {
        Agni::g_ActiveStages = &stages;
        Agni::Progress::SetCaptureStderr(true);
    }
    Capture(const Capture&) = delete;
    auto operator=(const Capture&) -> Capture& = delete;
    ~Capture()
    {
        Agni::Progress::SetCaptureStderr(false);
        std::cerr.rdbuf(m_PreviousErrors);
        Agni::g_ActiveStages = m_PreviousStages;
    }
};

[[nodiscard]]
auto CheckRequest(std::size_t workers, bool reject) -> bool
{
    Agni::SetFrontendJobs(workers);
    Agni::Program program;
    AddUnit(program,
            reject ? "module app; import util as u; fn f():i32{var n:i32=1; let r=&n; n=2; return *r;}"
                   : "module app; import util as u; fn f():i32{return u::value();}",
            false);
    AddUnit(program, "module util; pub fn value():i32{return 2;}", true);
    program.m_Units.front()->m_Imports.emplace("u", 1);
    program.m_Order = {1, 0};

    Agni::BuildWork counters;
    const Agni::WorkScope k_WorkScope(&counters);
    Agni::StageMap stages;
    std::ostringstream lines;
    bool stopped = false;
    {
        const Capture k_Capture(stages, lines);
        const Agni::Progress::Session k_Session;
        if (!Agni::Progress::Start(Agni::Progress::Mode::Plain))
        {
            return false;
        }
        Agni::ClearThreadBail();
        const auto k_Report = Agni::Progress::CurrentPassReport();
        Agni::Check(program, false, nullptr, &k_Report);
        if (Agni::HasThreadBail())
        {
            Agni::ClearThreadBail();
            stopped = true;
        }
        else
        {
            std::uint64_t work = 0;
            stopped = !Agni::TryCheckBorrows(program, work, false, nullptr, &k_Report);
            Agni::ClearThreadBail();
        }
    }
    const auto k_Text = lines.str();
    const auto k_Borrow = k_Text.find("\nprogress: borrow 2/2 ");
    return stopped == reject && counters.m_User.m_BodiesChecked == 1 && counters.m_Standard.m_BodiesChecked == 1 &&
           counters.m_User.m_BorrowRuns == 1 && counters.m_Standard.m_BorrowRuns == 1 && stages.size() == 12 &&
           stages.contains("resolve_and_typecheck.bodies") && stages.contains("resolve_and_typecheck.surfaces") &&
           stages.contains("resolve_and_typecheck.diagnostics") && k_Text.starts_with("progress: check 2/2 ") &&
           k_Borrow != std::string::npos && k_Text.find('\n', k_Borrow + 1) == k_Text.size() - 1 &&
           !Agni::Progress::Enabled() && !Agni::Progress::g_State.m_Item && !Agni::Progress::g_State.m_Phase;
}

// A failed dependency reaches the file error limit before its importer is
// visited serially. A worker retry must not publish speculative importer work.
[[nodiscard]]
auto CheckRetry(std::size_t workers, std::uint64_t& work) -> bool
{
    Agni::SetFrontendJobs(workers);
    Agni::Program program;
    AddUnit(program, "module app; import util as u; fn f():i32{return u::value();}", false);
    AddUnit(program, "module util; pub fn value():i32{var n:i32=1; let r=&n; n=2; return *r;}", true);
    program.m_Units.front()->m_Imports.emplace("u", 1);
    program.m_Order = {1, 0};
    Agni::Check(program, false);

    Agni::BuildWork counters;
    const Agni::WorkScope k_WorkScope(&counters);
    Agni::StageMap stages;
    std::ostringstream lines;
    bool stopped = false;
    {
        const Capture k_Capture(stages, lines);
        const Agni::Progress::Session k_Session;
        if (!Agni::Progress::Start(Agni::Progress::Mode::Plain))
        {
            return false;
        }
        const auto k_Report = Agni::Progress::CurrentPassReport();
        const auto k_Limit = Agni::ErrorLimit();
        Agni::SetErrorLimit(1);
        stopped = !Agni::TryCheckBorrows(program, work, false, nullptr, &k_Report);
        Agni::SetErrorLimit(k_Limit);
    }
    const auto& errors = program.m_Units.front()->m_Source->m_Diagnostics;
    return stopped && !program.m_BorrowsChecked && counters.m_User.m_BorrowRuns == 0 &&
           counters.m_Standard.m_BorrowRuns == 1 && lines.str().starts_with("progress: borrow 1/2 ") &&
           errors.size() == 2 && errors[0].m_Code == "E0202" && errors[1].m_Code == "E0002" && work > 0;
}

[[nodiscard]]
auto CheckReentry() -> bool
{
    Agni::Program program;
    AddUnit(program, "module app; import util as u; fn main(){}", false);
    AddUnit(program, "module util; pub fn value():i32{return 1;}", false);
    program.m_Units.front()->m_Imports.emplace("u", 1);
    program.m_Order = {1, 0};
    Agni::BuildWork outer;
    const Agni::WorkScope k_WorkScope(&outer);
    Agni::StageMap stages;
    std::ostringstream lines;
    {
        const Capture k_Capture(stages, lines);
        const Agni::Progress::Session k_Session;
        if (!Agni::Progress::Start(Agni::Progress::Mode::Plain))
        {
            return false;
        }
        const Agni::Progress::Scope k_Stage(Agni::Progress::Stage::Check, 2);
        const auto k_Report = Agni::Progress::CurrentPassReport();
        Agni::Check(program, false, nullptr, &k_Report);
        // The nested check did not close the caller's stage.
        if (!lines.str().empty() || Agni::Progress::g_State.m_Done != 2)
        {
            return false;
        }
    }
    std::uint64_t work = 0;
    if (!Agni::TryCheckBorrows(program, work))
    {
        return false;
    }
    Agni::OriginWork inner;
    const Agni::PassReport k_Inner{{&inner, nullptr}};
    const Agni::DirtyUnitInput k_Edit{1, "module util; pub fn value():i32{return 2;}", {}};
    const auto k_Result = Agni::RecheckNonRootBodies(program, {k_Edit}, false, work, nullptr, nullptr, &k_Inner);
    if (!k_Result.m_Applied || inner.m_BodiesChecked != 1 || inner.m_BorrowRuns != 1)
    {
        return false;
    }
    const auto k_CheckInstance = Agni::TryInstanceBorrowChecker(program, &work, k_Inner.m_Work);
    if (!k_CheckInstance(1, program.m_Units[1]->m_Module.m_Functions.front()))
    {
        return false;
    }
    return inner.m_BorrowRuns == 2 && outer.m_User.m_BodiesChecked == 2 && outer.m_User.m_BorrowRuns == 0 &&
           lines.str().starts_with("progress: check 2/2 ");
}
} // namespace

auto main() -> int
{
    for (const auto k_Workers : {1u, 3u})
    {
        if (!CheckRequest(k_Workers, false) || !CheckRequest(k_Workers, true))
        {
            std::cerr << "Pass reporting failed with " << k_Workers << " workers\n";
            return 1;
        }
    }
    std::uint64_t serial = 0;
    std::uint64_t pooled = 0;
    if (!CheckRetry(1, serial) || !CheckRetry(3, pooled) || serial != pooled)
    {
        std::cerr << "Borrow retry retained speculative work\n";
        return 1;
    }
    if (!CheckReentry())
    {
        std::cerr << "A nested pass used its caller's reporting state\n";
        return 1;
    }
    return 0;
}