// Frontend fuzz harness. AGNI_FUZZ_STAGE selects how far one input travels:
// 0 lexer, 1 parser, 2 checker, 3 borrow checker, 4 formatter.
// With AGNI_LIBFUZZER the libFuzzer runtime supplies main(); otherwise a replay main runs the
// harness over files and directories so the corpus doubles as a portable regression test.
#include "borrow/Check.hpp"
#include "diagnostics/Recovery.hpp"
#include "format/Formatter.hpp"
#include "model/Type.hpp"
#include "modules/Load.hpp"
#include "platform/Files.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <random>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define AGNI_FUZZ_PID _getpid
#else
#include <unistd.h>
#define AGNI_FUZZ_PID getpid
#endif

#ifndef AGNI_FUZZ_STAGE
#error "define AGNI_FUZZ_STAGE"
#endif

namespace
{
// A harness-detected bug. libFuzzer records abort() as a crash with its input; the replay main
// exits non-zero instead, which never opens a Windows abort dialog under ctest.
[[noreturn, maybe_unused]]
void Crash()
{
#ifdef AGNI_LIBFUZZER
    std::abort();
#else
    std::fflush(stderr);
    std::_Exit(3);
#endif
}
struct EmptyModuleRootDir
{
    std::filesystem::path m_Path;
    EmptyModuleRootDir()
    {
        std::error_code ec;
        const auto k_Temp = std::filesystem::temp_directory_path(ec);
        if (ec)
        {
            std::fprintf(stderr, "fuzz_frontend: %s\n", ec.message().c_str());
            Crash();
        }
        std::random_device rd;
        const auto k_Tick = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        for (uint32_t attempt = 0; attempt < 64; ++attempt)
        {
            const uint64_t k_Noise = (static_cast<uint64_t>(rd()) << 32U) ^ static_cast<uint64_t>(rd()) ^ k_Tick;
            const auto k_Candidate = k_Temp / ("agni-fuzz-empty-root-" + std::to_string(AGNI_FUZZ_PID()) + "-" +
                                               std::to_string(k_Noise) + "-" + std::to_string(attempt));
            if (std::filesystem::create_directory(k_Candidate, ec))
            {
                m_Path = k_Candidate;
                return;
            }
            if (ec && ec != std::errc::file_exists)
            {
                std::fprintf(stderr, "fuzz_frontend: %s\n", ec.message().c_str());
                Crash();
            }
            ec.clear();
        }
        std::fprintf(stderr, "fuzz_frontend: failed to create private empty module root\n");
        Crash();
    }
    EmptyModuleRootDir(const EmptyModuleRootDir&) = delete;
    auto operator=(const EmptyModuleRootDir&) -> EmptyModuleRootDir& = delete;
    ~EmptyModuleRootDir()
    {
        if (!m_Path.empty())
        {
            std::error_code ec;
            std::filesystem::remove_all(m_Path, ec);
        }
    }
};
auto EmptyModuleRoot() -> const std::filesystem::path&
{
    // Imports must resolve nowhere: the harness never reads files named by fuzz input.
    static const EmptyModuleRootDir k_Root;
    return k_Root.m_Path;
}
// Stage 5 (history.md#borrow-sparse sp6j, D424): one input through the borrow pass with one engine.
// The borrow diagnostics (code, primary span start), or nothing when an earlier stage diagnosed it.
using BorrowOutcome = std::vector<std::pair<std::string, size_t>>;
[[maybe_unused]]
auto RunBorrowOutcome(const std::string& text, bool dense) -> std::optional<BorrowOutcome>
{
    using namespace Agni;
    struct Engine
    {
        explicit Engine(bool dense)
        {
            SetBorrowEngineForTesting(dense);
        }
        Engine(const Engine&) = delete;
        auto operator=(const Engine&) -> Engine& = delete;
        ~Engine()
        {
            SetBorrowEngineForTesting(std::nullopt);
            ResetTypeInterning();
        }
    } const k_Engine(dense);
    Source source{"fuzz.agni", text, {}};
    size_t first = 0;
    bool borrowing = false;
    ClearThreadBail();
    if (!source.TryValidate())
    {
        return std::nullopt;
    }
    std::vector<Token> tokens;
    Module module;
    if (!TryLex(source, tokens) || !TryParse(source, tokens, module))
    {
        return std::nullopt;
    }
    const bool k_SyntaxFailed = !source.m_Diagnostics.empty();
    auto program = LoadProgram(source, std::move(module), EmptyModuleRoot());
    if (HasThreadBail())
    {
        ClearThreadBail();
        return std::nullopt;
    }
    Check(program, false);
    if (HasThreadBail())
    {
        ClearThreadBail();
        return std::nullopt;
    }
    if (k_SyntaxFailed)
    {
        return std::nullopt;
    }
    first = source.m_Diagnostics.size();
    borrowing = true;
    uint64_t work = 0;
    (void)TryCheckBorrows(program, work);
    ClearThreadBail();
    (void)borrowing;
    BorrowOutcome outcome;
    for (size_t i = first; i < source.m_Diagnostics.size(); ++i)
    {
        outcome.emplace_back(source.m_Diagnostics[i].m_Code, source.m_Diagnostics[i].m_Span.m_Start);
    }
    return outcome;
}
auto RunStage(Agni::Source& source) -> bool
{
    using namespace Agni;
    ClearThreadBail();
    if constexpr (AGNI_FUZZ_STAGE == 5)
    {
        // The default (sparse) engine against the dense oracle (D176): same diagnostics, except
        // a budget refusal (E0002) on either side (D169: units differ by design). E9000 on
        // either side is a finding too.
        const auto k_Sparse = RunBorrowOutcome(source.m_Text, false);
        const auto k_Dense = RunBorrowOutcome(source.m_Text, true);
        const auto k_Has = [](const std::optional<BorrowOutcome>& outcome, const char* code)
        {
            return outcome && std::any_of(outcome->begin(), outcome->end(),
                                          [&](const auto& entry)
                                          {
                                              return entry.first == code;
                                          });
        };
        if (k_Has(k_Sparse, "E9000") || k_Has(k_Dense, "E9000") ||
            (!k_Has(k_Sparse, "E0002") && !k_Has(k_Dense, "E0002") && k_Sparse != k_Dense))
        {
            const auto k_Show = [](const char* side, const std::optional<BorrowOutcome>& outcome)
            {
                std::fprintf(stderr, "%s:", side);
                if (!outcome)
                {
                    std::fprintf(stderr, " (not borrow-checked)");
                }
                else
                {
                    for (const auto& [k_Code, k_Start] : *outcome)
                    {
                        std::fprintf(stderr, " %s@%zu", k_Code.c_str(), k_Start);
                    }
                }
                std::fprintf(stderr, "\n");
            };
            // Equal outcomes get here only with E9000 on both sides; named apart so the fault
            // test (a sparse-only E9000) proves the dense side really ran.
            std::fprintf(stderr, k_Sparse != k_Dense ? "borrow differential: sparse != dense oracle\n"
                                                     : "borrow differential: both engines raise E9000\n");
            k_Show("sparse", k_Sparse);
            k_Show("dense", k_Dense);
            Crash();
        }
        return k_Sparse && k_Sparse->empty();
    }
    if (!source.TryValidate())
    {
        return false;
    }
    if constexpr (AGNI_FUZZ_STAGE == 4)
    {
#ifdef AGNI_FUZZ_INJECT_F0001
        // Self-test build: proves a self-check failure fails the harness.
        RecordFailure(source, {"F0001", "injected formatter self-check failure", {0, 0}, std::nullopt});
        std::fprintf(stderr, "formatter self-check failed: %s\n", source.m_Diagnostics.back().m_Message.c_str());
        Crash();
#else
        const auto k_Formatted = FormatSource(source);
        if (!k_Formatted)
        {
            if (k_Formatted.error().m_Code == "FMT0002")
            {
                std::fprintf(stderr, "formatter internal error: %s\n", k_Formatted.error().m_Message.c_str());
                Crash();
            }
            for (const auto& diagnostic : source.m_Diagnostics)
            {
                if (diagnostic.m_Code == "F0001")
                {
                    std::fprintf(stderr, "formatter self-check failed: %s\n", diagnostic.m_Message.c_str());
                    Crash();
                }
            }
            return false;
        }
#endif
        return true;
    }
    std::vector<Token> tokens;
    if (!TryLex(source, tokens))
    {
        return false;
    }
    if constexpr (AGNI_FUZZ_STAGE == 0)
    {
        return true;
    }
    Module module;
    if (!TryParse(source, tokens, module))
    {
        return false;
    }
    if (AGNI_FUZZ_STAGE == 1)
    {
        return true;
    }
    // Recovered syntax errors still load and check, as in the driver and the editor (D227).
    const bool k_SyntaxFailed = !source.m_Diagnostics.empty();
    auto program = LoadProgram(source, std::move(module), EmptyModuleRoot());
    if (HasThreadBail())
    {
        ClearThreadBail();
        return false;
    }
    Check(program, false);
    if (HasThreadBail())
    {
        ClearThreadBail();
        return false;
    }
    if (k_SyntaxFailed)
    {
        return false; // a diagnosed input; never borrow-checked
    }
    if constexpr (AGNI_FUZZ_STAGE == 3)
    {
        const size_t k_First = source.m_Diagnostics.size();
        uint64_t work = 0;
        const bool k_Borrowed = TryCheckBorrows(program, work);
        const bool k_HasInternalError =
            std::any_of(source.m_Diagnostics.begin() + static_cast<std::ptrdiff_t>(k_First), source.m_Diagnostics.end(),
                        [](const Diagnostic& diagnostic)
                        {
                            return diagnostic.m_Code == "E9000";
                        });
        if (k_HasInternalError)
        {
            for (size_t i = k_First; i < source.m_Diagnostics.size(); ++i)
            {
                if (source.m_Diagnostics[i].m_Code == "E9000")
                {
                    std::fprintf(stderr, "borrow internal error (E9000): %s\n",
                                 source.m_Diagnostics[i].m_Message.c_str());
                }
            }
            ClearThreadBail();
            Crash();
        }
        if (!k_Borrowed)
        {
            ClearThreadBail();
            return false;
        }
    }
    return true;
}
} // namespace

namespace
{
// Inputs that ended in a diagnosis rather than running every stage (reported by the replay main).
// Only the replay main reads it; libFuzzer builds just count.
[[maybe_unused]]
auto DiagnosedInputs() -> size_t&
{
    static size_t count = 0;
    return count;
}
} // namespace

extern "C" auto LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) -> int
{
    std::string text(size, '\0');
    if (size > 0)
    {
        std::memcpy(text.data(), data, size);
    }
    Agni::Source source{"fuzz.agni", std::move(text), {}};
    if (!RunStage(source))
    {
        // Diagnosed input: the expected outcome for most mutations.
        ++DiagnosedInputs();
    }
    // Inputs are independent compilations: drop this one's interned types (the parser stages
    // never reach check(), which resets too).
    Agni::ResetTypeInterning();
    // Any other exception escapes: libFuzzer reports it as a crash (an internal compiler error).
    return 0;
}

#ifndef AGNI_LIBFUZZER
// NOLINTNEXTLINE(misc-const-correctness) -- Standard C++ main signature requires char**.
auto main(int argc, char** argv) -> int
{
    size_t inputs = 0;
    const auto k_Replay = [&](const std::filesystem::path& path) -> bool
    {
        const auto k_Text = Agni::TryReadWholeFile(path);
        if (!k_Text)
        {
            std::fprintf(stderr, "input %zu failed to read: %s\n", inputs + 1, k_Text.error().c_str());
            return false;
        }
        std::vector<uint8_t> bytes(k_Text->size());
        if (!bytes.empty())
        {
            std::memcpy(bytes.data(), k_Text->data(), k_Text->size());
        }
        LLVMFuzzerTestOneInput(bytes.data(), bytes.size());
        ++inputs;
        return true;
    };
    for (int i = 1; i < argc; ++i)
    {
        const std::filesystem::path k_Path = argv[i];
        std::error_code ec;
        if (std::filesystem::is_directory(k_Path, ec))
        {
            for (std::filesystem::recursive_directory_iterator it(k_Path, ec), end; !ec && it != end; it.increment(ec))
            {
                std::error_code fileEc;
                if (it->is_regular_file(fileEc) && !k_Replay(it->path()))
                {
                    return 1;
                }
            }
            if (ec)
            {
                std::fprintf(stderr, "input %zu failed to walk %s: %s\n", inputs + 1, k_Path.string().c_str(),
                             ec.message().c_str());
                return 1;
            }
        }
        else if (!k_Replay(k_Path))
        {
            return 1;
        }
    }
    std::printf("replayed %zu inputs (%zu diagnosed)\n", inputs, DiagnosedInputs());
    return inputs ? 0 : 1;
}
#endif
