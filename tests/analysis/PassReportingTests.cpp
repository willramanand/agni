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
#include "analysis/recheck.h"
#include "base/concurrency/worker_limits.h"
#include "base/origin_work.h"
#include "borrow/check.h"
#include "diagnostics/diagnostic.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "model/function.h"
#include "model/module.h"
#include "model/program.h"
#include "model/unit.h"
#include "progress.hpp"
#include "sema/check_program.h"
#include "source/source_file.h"
#include "source/source_limits.h"
#include "stage_timer.hpp"
#include "support/stage_timer.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "work_counts.hpp"

namespace
{
void AddUnit(crux::Program& program, std::string_view text, bool shipped)
{
    auto& unit = *program.units.emplace_back(std::make_unique<crux::Unit>());
    unit.storage = std::make_unique<crux::Source>();
    unit.source = unit.storage.get();
    unit.source->text = text;
    std::vector<crux::Token> tokens;
    (void)crux::TryLex(*unit.source, tokens);
    (void)crux::TryParse(*unit.source, tokens, unit.module);
    unit.source->path = unit.module.name + ".agni";
    unit.shipped_std = shipped;
}

struct Capture final
{
    crux::StageMap* m_PreviousStages;
    std::streambuf* m_PreviousErrors;

    Capture(crux::StageMap& stages, std::ostringstream& lines)
        : m_PreviousStages(crux::active_stages), m_PreviousErrors(std::cerr.rdbuf(lines.rdbuf()))
    {
        crux::active_stages = &stages;
        crux::progress::set_capture_stderr(true);
    }
    Capture(const Capture&) = delete;
    auto operator=(const Capture&) -> Capture& = delete;
    ~Capture()
    {
        crux::progress::set_capture_stderr(false);
        std::cerr.rdbuf(m_PreviousErrors);
        crux::active_stages = m_PreviousStages;
    }
};

[[nodiscard]]
auto CheckRequest(std::size_t workers, bool reject) -> bool
{
    crux::SetFrontendJobs(workers);
    crux::Program program;
    AddUnit(program,
            reject ? "module app; import util as u; fn f():i32{var n:i32=1; let r=&n; n=2; return *r;}"
                   : "module app; import util as u; fn f():i32{return u::value();}",
            false);
    AddUnit(program, "module util; pub fn value():i32{return 2;}", true);
    program.units.front()->imports.emplace("u", 1);
    program.order = {1, 0};

    crux::BuildWork counters;
    const crux::WorkScope k_WorkScope(&counters);
    crux::StageMap stages;
    std::ostringstream lines;
    bool stopped = false;
    {
        const Capture k_Capture(stages, lines);
        const crux::progress::Session k_Session;
        if (!crux::progress::start(crux::progress::Mode::plain))
        {
            return false;
        }
        crux::ClearThreadBail();
#if defined(__cpp_exceptions)
        // Wave R6g-final: auto-eliminated under -fno-exceptions
        try
        {
#endif
            const auto k_Report = crux::progress::CurrentPassReport();
            crux::check(program, false, nullptr, &k_Report);
            if (crux::HasThreadBail())
            {
                crux::ClearThreadBail();
                stopped = true;
            }
            else
            {
                std::uint64_t work = 0;
                stopped = !crux::TryCheckBorrows(program, work, false, nullptr, &k_Report);
                crux::ClearThreadBail();
            }
#if defined(__cpp_exceptions)
        }
        catch (const crux::Stop&)
        {
            crux::ClearThreadBail();
            stopped = true;
        }
#endif
    }
    const auto k_Text = lines.str();
    const auto k_Borrow = k_Text.find("\nprogress: borrow 2/2 ");
    return stopped == reject && counters.user.bodies_checked == 1 && counters.standard.bodies_checked == 1 &&
           counters.user.borrow_runs == 1 && counters.standard.borrow_runs == 1 && stages.size() == 10 &&
           stages.contains("resolve_and_typecheck.bodies") && k_Text.starts_with("progress: check 2/2 ") &&
           k_Borrow != std::string::npos && k_Text.find('\n', k_Borrow + 1) == k_Text.size() - 1 &&
           !crux::progress::enabled() && !crux::progress::state.item && !crux::progress::state.phase;
}

// A failed dependency reaches the file error limit before its importer is
// visited serially. A worker retry must not publish speculative importer work.
[[nodiscard]]
auto CheckRetry(std::size_t workers, std::uint64_t& work) -> bool
{
    crux::SetFrontendJobs(workers);
    crux::Program program;
    AddUnit(program, "module app; import util as u; fn f():i32{return u::value();}", false);
    AddUnit(program, "module util; pub fn value():i32{var n:i32=1; let r=&n; n=2; return *r;}", true);
    program.units.front()->imports.emplace("u", 1);
    program.order = {1, 0};
    crux::check(program, false);

    crux::BuildWork counters;
    const crux::WorkScope k_WorkScope(&counters);
    crux::StageMap stages;
    std::ostringstream lines;
    bool stopped = false;
    {
        const Capture k_Capture(stages, lines);
        const crux::progress::Session k_Session;
        if (!crux::progress::start(crux::progress::Mode::plain))
        {
            return false;
        }
        const auto k_Report = crux::progress::CurrentPassReport();
        const auto k_Limit = crux::error_limit();
        crux::set_error_limit(1);
        stopped = !crux::TryCheckBorrows(program, work, false, nullptr, &k_Report);
        crux::set_error_limit(k_Limit);
    }
    const auto& errors = program.units.front()->source->diagnostics;
    return stopped && !program.borrows_checked && counters.user.borrow_runs == 0 &&
           counters.standard.borrow_runs == 1 && lines.str().starts_with("progress: borrow 1/2 ") &&
           errors.size() == 2 && errors[0].code == "E0202" && errors[1].code == "E0002" && work > 0;
}

[[nodiscard]]
auto CheckReentry() -> bool
{
    crux::Program program;
    AddUnit(program, "module app; import util as u; fn main(){}", false);
    AddUnit(program, "module util; pub fn value():i32{return 1;}", false);
    program.units.front()->imports.emplace("u", 1);
    program.order = {1, 0};
    crux::BuildWork outer;
    const crux::WorkScope k_WorkScope(&outer);
    crux::StageMap stages;
    std::ostringstream lines;
    {
        const Capture k_Capture(stages, lines);
        const crux::progress::Session k_Session;
        if (!crux::progress::start(crux::progress::Mode::plain))
        {
            return false;
        }
        const crux::progress::Scope k_Stage(crux::progress::Stage::check, 2);
        const auto k_Report = crux::progress::CurrentPassReport();
        crux::check(program, false, nullptr, &k_Report);
        // The nested check did not close the caller's stage.
        if (!lines.str().empty() || crux::progress::state.done != 2)
        {
            return false;
        }
    }
    std::uint64_t work = 0;
    if (!crux::TryCheckBorrows(program, work))
    {
        return false;
    }
    crux::OriginWork inner;
    const crux::PassReport k_Inner{{&inner, nullptr}};
    const crux::DirtyUnitInput k_Edit{1, "module util; pub fn value():i32{return 2;}", {}};
    const auto k_Result = crux::recheck_non_root_bodies(program, {k_Edit}, false, work, nullptr, nullptr, &k_Inner);
    if (!k_Result.applied || inner.bodies_checked != 1 || inner.borrow_runs != 1)
    {
        return false;
    }
    const auto k_CheckInstance = crux::TryInstanceBorrowChecker(program, &work, k_Inner.m_Work);
    if (!k_CheckInstance(1, program.units[1]->module.functions.front()))
    {
        return false;
    }
    return inner.borrow_runs == 2 && outer.user.bodies_checked == 2 && outer.user.borrow_runs == 0 &&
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