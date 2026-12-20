// Cooperative cancellation polls (D212, D240): every declaration in
// recover(), every module step of the loader. The LSP tests stop analyses inside the test stall
// hook, so these polls are guarded here: each case fails when its poll is removed.
#include "base/cancellation.h"
#include "diagnostics/recovery.h"
#include "model/module.h"
#include "modules/load.h"
#include "sema/check_program.h"
#include "source/source_file.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace crux;
void require(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "Analysis cancellation test failed: %s\n", message);
        std::fflush(stderr);
        std::exit(1);
    }
}
// A module without imports: the loader visits one module and calls recover() never, so only the
// loader's own module-step poll can stop it.
constexpr const char* entry_text = "module main;\n"
                                   "fn helper(): i32 { return 1; }\n"
                                   "fn main(): i32 { return helper(); }\n";
Module parsed(Source& source) {
    require(source.try_validate(), "the fixture validates");
    std::vector<Token> tokens;
    Module module;
    require(TryLex(source, tokens) && TryParse(source, tokens, module), "the fixture parses");
    require(source.diagnostics.empty(), "the fixture parses");
    return module;
}
void non_throwing_polls() {
    std::atomic<bool> set{true};
    {
        const CancellationScope scope(&set);
        require(PollCancellationNonThrowing(), "PollCancellationNonThrowing detects set flag");
    }
    require(!PollCancellationNonThrowing(), "unbound thread never cancels");
    std::atomic<bool> clear{false};
    const CancellationScope scope(&clear);
    require(!PollCancellationNonThrowing(), "bound unset flag never cancels");
}
template <typename Body> bool cancels(Body&& body) {
    ClearThreadBail();
#if defined(__cpp_exceptions)
    // Wave R6g-final: auto-eliminated under -fno-exceptions
    try {
        body();
    } catch (const AnalysisCancelled&) {
        ClearThreadBail();
        return true;
    }
#else
    body();
#endif
    const bool cancelled = CurrentThreadBail() == ThreadBailKind::kCancelled;
    ClearThreadBail();
    return cancelled;
}
#if defined(__cpp_exceptions)
void recover_polls() {
    std::atomic<bool> set{true};
    Source source{"cancel.agni", entry_text, {}};
    bool ran = false;
    {
        const CancellationScope scope(&set);
        require(cancels([&] { (void)recover(source, [&] { ran = true; }); }),
                "recover() stops a cancelled analysis at the declaration boundary");
    }
    require(!ran, "a cancelled declaration never runs");
    // The scope is gone: this thread is unbound again and never stops (the CLI's case).
    require(recover(source, [&] { ran = true; }) && ran, "an unbound thread runs every body");
    std::atomic<bool> clear{false};
    ran = false;
    const CancellationScope scope(&clear);
    require(recover(source, [&] { ran = true; }) && ran, "a bound, unset flag runs the body");
}
#endif
void loader_polls() {
    std::atomic<bool> set{true};
    Source source{"cancel.agni", entry_text, {}};
    auto module = parsed(source);
    const CancellationScope scope(&set);
    require(cancels([&] { (void)LoadProgram(source, std::move(module), "."); }),
            "the loader stops a cancelled analysis at its module step");
}
void checker_polls() {
    std::atomic<bool> flag{false};
    Source source{"cancel.agni", entry_text, {}};
    auto module = parsed(source);
    const CancellationScope scope(&flag);
    ClearThreadBail();
    auto program = LoadProgram(source, std::move(module), ".");
    require(!HasThreadBail(), "loader must not cancel while flag is clear");
    flag.store(true);
    require(cancels([&] { check(program, false); }),
            "checking stops a cancelled analysis at its first declaration");
    require(source.diagnostics.empty(), "cancellation reports nothing");
}
} // namespace
int main() {
    non_throwing_polls();
#if defined(__cpp_exceptions)
    recover_polls();
#endif
    loader_polls();
    checker_polls();
    std::puts("Analysis cancellation tests passed.");
    return 0;
}
