// Cooperative cancellation polls (D212, D240): every declaration in
// recover(), every module step of the loader. The LSP tests stop analyses inside the test stall
// hook, so these polls are guarded here: each case fails when its poll is removed.
#include "base/Cancellation.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Module.hpp"
#include "modules/Load.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace
{
using namespace Agni;
void Require(bool condition, const char* message)
{
    if (!condition)
    {
        std::fprintf(stderr, "Analysis cancellation test failed: %s\n", message);
        std::fflush(stderr);
        std::exit(1);
    }
}
// A module without imports: the loader visits one module and calls recover() never, so only the
// loader's own module-step poll can stop it.
constexpr const char* k_EntryText = "module main;\n"
                                    "fn helper(): i32 { return 1; }\n"
                                    "fn main(): i32 { return helper(); }\n";
auto Parsed(Source& source) -> Module
{
    Require(source.TryValidate(), "the fixture validates");
    std::vector<Token> tokens;
    Module module;
    Require(TryLex(source, tokens) && TryParse(source, tokens, module), "the fixture parses");
    Require(source.m_Diagnostics.empty(), "the fixture parses");
    return module;
}
void NonThrowingPolls()
{
    const std::atomic<bool> k_Set{true};
    {
        const CancellationScope k_Scope(&k_Set);
        Require(PollCancellationNonThrowing(), "PollCancellationNonThrowing detects set flag");
    }
    Require(!PollCancellationNonThrowing(), "unbound thread never cancels");
    const std::atomic<bool> k_Clear{false};
    const CancellationScope k_Scope(&k_Clear);
    Require(!PollCancellationNonThrowing(), "bound unset flag never cancels");
}
template <typename Body>
auto Cancels(Body&& body) -> bool
{
    ClearThreadBail();
    body();
    const bool k_Cancelled = CurrentThreadBail() == ThreadBailKind::Cancelled;
    ClearThreadBail();
    return k_Cancelled;
}
void LoaderPolls()
{
    const std::atomic<bool> k_Set{true};
    Source source{"cancel.agni", k_EntryText, {}};
    auto module = Parsed(source);
    const CancellationScope k_Scope(&k_Set);
    Require(Cancels(
                [&]
                {
                    (void)LoadProgram(source, std::move(module), ".");
                }),
            "the loader stops a cancelled analysis at its module step");
}
void CheckerPolls()
{
    std::atomic<bool> flag{false};
    Source source{"cancel.agni", k_EntryText, {}};
    auto module = Parsed(source);
    const CancellationScope k_Scope(&flag);
    ClearThreadBail();
    auto program = LoadProgram(source, std::move(module), ".");
    Require(!HasThreadBail(), "loader must not cancel while flag is clear");
    flag.store(true);
    Require(Cancels(
                [&]
                {
                    Check(program, false);
                }),
            "checking stops a cancelled analysis at its first declaration");
    Require(source.m_Diagnostics.empty(), "cancellation reports nothing");
}
} // namespace
auto main() -> int
{
    NonThrowingPolls();
    LoaderPolls();
    CheckerPolls();
    std::puts("Analysis cancellation tests passed.");
    return 0;
}
