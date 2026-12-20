// Frontend fuzz harness. CRUX_FUZZ_STAGE selects how far one input travels:
// 0 lexer, 1 parser, 2 checker, 3 borrow checker, 4 formatter.
// With CRUX_LIBFUZZER the libFuzzer runtime supplies main(); otherwise a replay main runs the
// harness over files and directories so the corpus doubles as a portable regression test.
#include "borrow/check.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "format/formatter.h"
#include "model/type.h"
#include "modules/load.h"
#include "platform/files.h"
#include "sema/check_program.h"
#include "source/source_file.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#if defined(__cpp_exceptions)
#include <exception>
#endif
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifndef CRUX_FUZZ_STAGE
#error "define CRUX_FUZZ_STAGE"
#endif

namespace {
const std::filesystem::path& empty_module_root() {
    // Imports must resolve nowhere: the harness never reads files named by fuzz input.
    static const std::filesystem::path root = [] {
        auto path = std::filesystem::temp_directory_path() / "crux-fuzz-empty-root";
        std::filesystem::create_directories(path);
        return path;
    }();
    return root;
}
// A harness-detected bug. libFuzzer records abort() as a crash with its input; the replay main
// exits non-zero instead, which never opens a Windows abort dialog under ctest. Only the
// formatter stage uses it.
[[noreturn, maybe_unused]] void crash() {
#ifdef CRUX_LIBFUZZER
    std::abort();
#else
    std::fflush(stderr);
    std::_Exit(3);
#endif
}
// Stage 5 (history.md#borrow-sparse sp6j, D424): one input through the borrow pass with one engine.
// The borrow diagnostics (code, primary span start), or nothing when an earlier stage diagnosed it.
using BorrowOutcome = std::vector<std::pair<std::string, size_t>>;
[[maybe_unused]] std::optional<BorrowOutcome> borrow_outcome(const std::string& text, bool dense) {
    using namespace crux;
    struct Engine {
        explicit Engine(bool dense) {
            set_borrow_engine_for_testing(dense);
        }
        Engine(const Engine&) = delete;
        Engine& operator=(const Engine&) = delete;
        ~Engine() {
            set_borrow_engine_for_testing(std::nullopt);
            reset_type_interning();
        }
    } engine(dense);
    Source source{"fuzz.agni", text, {}};
    size_t first = 0;
    bool borrowing = false;
    ClearThreadBail();
#if defined(__cpp_exceptions)
    // Wave R6g-final: auto-eliminated under -fno-exceptions
    try {
#endif
        if (!source.try_validate()) {
            return std::nullopt;
        }
        std::vector<Token> tokens;
        Module module;
        if (!TryLex(source, tokens) || !TryParse(source, tokens, module)) {
            return std::nullopt;
        }
        const bool syntax_failed = !source.diagnostics.empty();
        auto program = LoadProgram(source, std::move(module), empty_module_root());
        if (HasThreadBail()) {
            ClearThreadBail();
            return std::nullopt;
        }
        check(program, false);
        if (HasThreadBail()) {
            ClearThreadBail();
            return std::nullopt;
        }
        if (syntax_failed) {
            return std::nullopt;
        }
        first = source.diagnostics.size();
        borrowing = true;
        uint64_t work = 0;
        (void)TryCheckBorrows(program, work);
        ClearThreadBail();
#if defined(__cpp_exceptions)
    } catch (const Stop&) {
        ClearThreadBail();
        if (!borrowing) {
            return std::nullopt;
        }
    }
#endif
    (void)borrowing;
    BorrowOutcome outcome;
    for (size_t i = first; i < source.diagnostics.size(); ++i) {
        outcome.emplace_back(source.diagnostics[i].code, source.diagnostics[i].span.start);
    }
    return outcome;
}
bool run_stage(crux::Source& source) {
    using namespace crux;
    ClearThreadBail();
    if constexpr (CRUX_FUZZ_STAGE == 5) {
        // The default (sparse) engine against the dense oracle (D176): same diagnostics, except
        // a budget refusal (E0002) on either side (D169: units differ by design). E9000 on
        // either side is a finding too.
        const auto sparse = borrow_outcome(source.text, false);
        const auto dense = borrow_outcome(source.text, true);
        const auto has = [](const std::optional<BorrowOutcome>& outcome, const char* code) {
            return outcome && std::any_of(outcome->begin(), outcome->end(),
                                          [&](const auto& entry) { return entry.first == code; });
        };
        if (has(sparse, "E9000") || has(dense, "E9000") ||
            (!has(sparse, "E0002") && !has(dense, "E0002") && sparse != dense)) {
            const auto show = [](const char* side, const std::optional<BorrowOutcome>& outcome) {
                std::fprintf(stderr, "%s:", side);
                if (!outcome) {
                    std::fprintf(stderr, " (not borrow-checked)");
                } else {
                    for (const auto& [code, start] : *outcome) {
                        std::fprintf(stderr, " %s@%zu", code.c_str(), start);
                    }
                }
                std::fprintf(stderr, "\n");
            };
            // Equal outcomes get here only with E9000 on both sides; named apart so the fault
            // test (a sparse-only E9000) proves the dense side really ran.
            std::fprintf(stderr, sparse != dense
                                     ? "borrow differential: sparse != dense oracle\n"
                                     : "borrow differential: both engines raise E9000\n");
            show("sparse", sparse);
            show("dense", dense);
            crash();
        }
        return sparse && sparse->empty();
    }
    if (!source.try_validate()) {
        return false;
    }
    if constexpr (CRUX_FUZZ_STAGE == 4) {
#ifdef CRUX_FUZZ_INJECT_F0001
        // Self-test build: proves a self-check failure fails the harness.
        RecordFailure(source, {"F0001", "injected formatter self-check failure", {0, 0},
                               std::nullopt});
        std::fprintf(stderr, "formatter self-check failed: %s\n",
                     source.diagnostics.back().message.c_str());
        crash();
#else
        const auto formatted = FormatSource(source);
        if (!formatted) {
            if (formatted.error().code == "FMT0002") {
                std::fprintf(stderr, "formatter internal error: %s\n",
                             formatted.error().message.c_str());
                crash();
            }
            for (const auto& diagnostic : source.diagnostics) {
                if (diagnostic.code == "F0001") {
                    std::fprintf(stderr, "formatter self-check failed: %s\n",
                                 diagnostic.message.c_str());
                    crash();
                }
            }
            return false;
        }
#endif
        return true;
    }
    std::vector<Token> tokens;
    if (!TryLex(source, tokens)) {
        return false;
    }
    if constexpr (CRUX_FUZZ_STAGE == 0) {
        return true;
    }
    Module module;
    if (!TryParse(source, tokens, module)) {
        return false;
    }
    if (CRUX_FUZZ_STAGE == 1) {
        return true;
    }
    // Recovered syntax errors still load and check, as in the driver and the editor (D227).
    const bool syntax_failed = !source.diagnostics.empty();
#if defined(__cpp_exceptions)
    // Wave R6g-final: auto-eliminated under -fno-exceptions
    try {
#endif
        auto program = LoadProgram(source, std::move(module), empty_module_root());
        if (HasThreadBail()) {
            ClearThreadBail();
            return false;
        }
        check(program, false);
        if (HasThreadBail()) {
            ClearThreadBail();
            return false;
        }
        if (syntax_failed) {
            return false; // a diagnosed input; never borrow-checked
        }
        if constexpr (CRUX_FUZZ_STAGE == 3) {
            uint64_t work = 0;
            if (!TryCheckBorrows(program, work)) {
                ClearThreadBail();
                return false;
            }
        }
#if defined(__cpp_exceptions)
    } catch (const Stop&) {
        ClearThreadBail();
        return false;
    }
#endif
    return true;
}
} // namespace

namespace {
// Inputs that ended in a diagnosis rather than running every stage (reported by the replay main).
// Only the replay main reads it; libFuzzer builds just count.
[[maybe_unused]] size_t diagnosed_inputs = 0;
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    crux::Source source{"fuzz.agni", std::string(reinterpret_cast<const char*>(data), size), {}};
    if (!run_stage(source)) {
        // Diagnosed input: the expected outcome for most mutations.
        ++diagnosed_inputs;
    }
    // Inputs are independent compilations: drop this one's interned types (the parser stages
    // never reach check(), which resets too).
    crux::reset_type_interning();
    // Any other exception escapes: libFuzzer reports it as a crash (an internal compiler error).
    return 0;
}

#ifndef CRUX_LIBFUZZER
int main(int argc, char** argv) {
    size_t inputs = 0;
    auto replay = [&](const std::filesystem::path& path) -> bool {
        const auto text = crux::TryReadWholeFile(path);
        if (!text) {
            std::fprintf(stderr, "input %zu failed to read: %s\n", inputs + 1,
                         text.error().c_str());
            return false;
        }
        LLVMFuzzerTestOneInput(reinterpret_cast<const uint8_t*>(text->data()), text->size());
        ++inputs;
        return true;
    };
#if defined(__cpp_exceptions)
    // Wave R6g-final: auto-eliminated under -fno-exceptions
    try {
#endif
        for (int i = 1; i < argc; ++i) {
            const std::filesystem::path path = argv[i];
            std::error_code ec;
            if (std::filesystem::is_directory(path, ec)) {
                for (std::filesystem::recursive_directory_iterator it(path, ec), end;
                     !ec && it != end; it.increment(ec)) {
                    std::error_code file_ec;
                    if (it->is_regular_file(file_ec) && !replay(it->path())) {
                        return 1;
                    }
                }
                if (ec) {
                    std::fprintf(stderr, "input %zu failed to walk %s: %s\n", inputs + 1,
                                 path.string().c_str(), ec.message().c_str());
                    return 1;
                }
            } else if (!replay(path)) {
                return 1;
            }
        }
#if defined(__cpp_exceptions)
    } catch (const std::exception& error) {
        // Same contract as a libFuzzer crash: an escaped exception fails the replay.
        std::fprintf(stderr, "input %zu escaped with an exception: %s\n", inputs + 1, error.what());
        return 1;
    }
#endif
    std::printf("replayed %zu inputs (%zu diagnosed)\n", inputs, diagnosed_inputs);
    return inputs ? 0 : 1;
}
#endif
