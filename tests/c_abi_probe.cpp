// Prints the IR signature lines (`define` / `declare`) lowering emits for one source file under
// every target of the table, `target <name> <llvm triple>` before each group. agni refuses a
// native build for a target the host cannot link (E0901), so test_c_scalars.py reads the C ABI
// extension attributes (`signext` / `zeroext`, R6a.1 c_abi.cpp) of all six targets here and
// compares them with `clang --target=<triple> -S -emit-llvm` of the same C prototypes.
#include "borrow/Check.hpp"
#include "partition/Partition.hpp"
#include "driver/PartitionPlan.hpp"
#include "lowering/api/Emit.hpp"
#include "model/Program.hpp"
#include "modules/Load.hpp"
#include "platform/Files.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "stack.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "target.hpp"

#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

static int probe(int argc, char** argv) {
    const bool calls = std::strcmp(argv[1], "--calls") == 0;
    if (calls) {
        --argc;
        ++argv;
    }
    try {
        // R6a.6c: `--full` first prints each target's whole module (bodies too), so a test can
        // hand it to `clang --target=<triple> -c` (IR verifier + that target's backend).
        const bool full = std::string(argv[1]) == "--full";
        if (full) {
            ++argv;
            --argc;
        }
        const std::filesystem::path path = std::filesystem::absolute(argv[1]);
        for (const auto& target : Agni::target_descriptions()) {
            // R6a.6b: optional target names after the source keep only those targets.
            bool wanted = argc == 2;
            for (int i = 2; i < argc; ++i) {
                wanted = wanted || std::string(argv[i]) == target.name;
            }
            if (!wanted) {
                continue;
            }
            const auto contents = Agni::TryReadWholeFile(path);
            if (!contents) {
                std::fprintf(stderr, "probe failed: %s\n", contents.error().c_str());
                return 1;
            }
            Agni::Source source{path.string(), *contents, {}};
            Agni::Program program;
            try {
                if (!source.TryValidate()) {
                    source.Report(false, {}, "check", target.name);
                    std::fputs("probe failed: diagnostic\n", stderr);
                    return 1;
                }
                auto tokens = Agni::Lex(source);
                auto module = Agni::Parse(source, tokens);
                program = Agni::LoadProgram(source, std::move(module), path.parent_path(), nullptr,
                                             target);
            } catch (...) {
                source.Report(false, {}, "check", target.name);
                throw;
            }
            try {
                Agni::Check(program, true);
                uint64_t work = 0;
                Agni::CheckBorrows(program, work);
                const auto cgus = Agni::PlanPartition(program, false);
                std::printf("target %s %s\n", target.name, target.llvm_triple);
                for (size_t i = 0; i < cgus.m_Cgus.size(); ++i) {
                    const auto lowered = Agni::LlvmIr(program, cgus, i);
                    if (!lowered.Ok()) {
                        std::fprintf(stderr, "probe failed: %s\n", lowered.m_Message.c_str());
                        return 1;
                    }
                    if (full) {
                        std::printf("cgu %zu\n%s\n", i, lowered.m_Text.c_str());
                        continue;
                    }
                    std::istringstream text(lowered.m_Text);
                    for (std::string line; std::getline(text, line);) {
                        // H9.1b: `--calls` keeps call instructions too (variadic call shapes).
                        if (line.starts_with("define ") || line.starts_with("declare ") ||
                            (calls && line.find(" call ") != std::string::npos)) {
                            std::printf("%s\n", line.c_str());
                        }
                    }
                }
            } catch (...) {
                source.Report(false, {}, "check", target.name);
                for (const auto& unit : program.m_Units) { // the diagnostics, then fail
                    unit->m_Source->Report(false, {}, "check", target.name);
                }
                throw;
            }
        }
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "probe failed: %s\n", error.what());
        return 1;
    } catch (...) {
        std::fputs("probe failed: diagnostic\n", stderr);
        return 1;
    }
}

int main(int argc, char** argv) {
    if (argc < 2 || (argc < 3 && (std::strcmp(argv[1], "--calls") == 0 ||
                                  std::strcmp(argv[1], "--full") == 0))) {
        std::fputs("usage: crux-c-abi-probe [--calls | --full] <source.agni> [target..]\n", stderr);
        return 2;
    }
    // The frontend's depth guards derive from this thread's stack (src/stack.hpp): the twin
    // sources nest sums deeper than the plain main-thread budget allows.
    return Agni::run_on_frontend_stack([&] { return probe(argc, argv); });
}
