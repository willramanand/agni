#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <streambuf>
#include "analysis/PassReport.hpp"
#include "base/concurrency/worker_limits.h"
#include "borrow/check.h"
#include "diagnostics/stop.h"
#include "model/module.h"
#include "model/program.h"
#include "model/unit.h"
#include "progress.hpp"
#include "sema/check_program.h"
#include "source/source_file.h"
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
    unit.module = crux::Parse(*unit.source, crux::Lex(*unit.source));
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
        try
        {
            const auto k_Report = crux::progress::CurrentPassReport();
            crux::check(program, false, nullptr, &k_Report);
            std::uint64_t work = 0;
            crux::check_borrows(program, work, false, nullptr, &k_Report);
        }
        catch (const crux::Stop&)
        {
            stopped = true;
        }
    }
    const auto k_Text = lines.str();
    const auto k_Borrow = k_Text.find("\nprogress: borrow 2/2 ");
    return stopped == reject && counters.user.bodies_checked == 1 && counters.standard.bodies_checked == 1 &&
           counters.user.borrow_runs == 1 && counters.standard.borrow_runs == 1 && stages.size() == 10 &&
           stages.contains("resolve_and_typecheck.bodies") && k_Text.starts_with("progress: check 2/2 ") &&
           k_Borrow != std::string::npos && k_Text.find('\n', k_Borrow + 1) == k_Text.size() - 1 &&
           !crux::progress::enabled() && !crux::progress::state.item && !crux::progress::state.phase;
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
    return 0;
}