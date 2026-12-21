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
#include "Stack.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "Target.hpp"

#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

static auto Probe(int argc, char** argv) -> int
{
    const bool k_Calls = std::strcmp(argv[1], "--calls") == 0;
    if (k_Calls)
    {
        --argc;
        ++argv;
    }
    try
    {
        // R6a.6c: `--full` first prints each target's whole module (bodies too), so a test can
        // hand it to `clang --target=<triple> -c` (IR verifier + that target's backend).
        const bool k_Full = std::string(argv[1]) == "--full";
        if (k_Full)
        {
            ++argv;
            --argc;
        }
        const std::filesystem::path k_Path = std::filesystem::absolute(argv[1]);
        for (const auto& target : Agni::TargetDescriptions())
        {
            // R6a.6b: optional target names after the source keep only those targets.
            bool wanted = argc == 2;
            for (int i = 2; i < argc; ++i)
            {
                wanted = wanted || std::string(argv[i]) == target.m_Name;
            }
            if (!wanted)
            {
                continue;
            }
            const auto k_Contents = Agni::TryReadWholeFile(k_Path);
            if (!k_Contents)
            {
                std::fprintf(stderr, "probe failed: %s\n", k_Contents.error().c_str());
                return 1;
            }
            Agni::Source source{k_Path.string(), *k_Contents, {}};
            Agni::Program program;
            try
            {
                if (!source.TryValidate())
                {
                    source.Report(false, {}, "check", target.m_Name);
                    std::fputs("probe failed: diagnostic\n", stderr);
                    return 1;
                }
                const auto k_Tokens = Agni::Lex(source);
                auto module = Agni::Parse(source, k_Tokens);
                program = Agni::LoadProgram(source, std::move(module), k_Path.parent_path(), nullptr, target);
            }
            catch (...)
            {
                source.Report(false, {}, "check", target.m_Name);
                throw;
            }
            try
            {
                Agni::Check(program, true);
                uint64_t work = 0;
                Agni::CheckBorrows(program, work);
                const auto k_Cgus = Agni::PlanPartition(program, false);
                std::printf("target %s %s\n", target.m_Name, target.m_LlvmTriple);
                for (size_t i = 0; i < k_Cgus.m_Cgus.size(); ++i)
                {
                    const auto k_Lowered = Agni::LlvmIr(program, k_Cgus, i);
                    if (!k_Lowered.Ok())
                    {
                        std::fprintf(stderr, "probe failed: %s\n", k_Lowered.m_Message.c_str());
                        return 1;
                    }
                    if (k_Full)
                    {
                        std::printf("cgu %zu\n%s\n", i, k_Lowered.m_Text.c_str());
                        continue;
                    }
                    std::istringstream text(k_Lowered.m_Text);
                    for (std::string line; std::getline(text, line);)
                    {
                        // H9.1b: `--calls` keeps call instructions too (variadic call shapes).
                        if (line.starts_with("define ") || line.starts_with("declare ") ||
                            (k_Calls && line.find(" call ") != std::string::npos))
                        {
                            std::printf("%s\n", line.c_str());
                        }
                    }
                }
            }
            catch (...)
            {
                source.Report(false, {}, "check", target.m_Name);
                for (const auto& unit : program.m_Units)
                { // the diagnostics, then fail
                    unit->m_Source->Report(false, {}, "check", target.m_Name);
                }
                throw;
            }
        }
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "probe failed: %s\n", error.what());
        return 1;
    }
    catch (...)
    {
        std::fputs("probe failed: diagnostic\n", stderr);
        return 1;
    }
}

auto main(int argc, char** argv) -> int
{
    if (argc < 2 || (argc < 3 && (std::strcmp(argv[1], "--calls") == 0 || std::strcmp(argv[1], "--full") == 0)))
    {
        std::fputs("usage: crux-c-abi-probe [--calls | --full] <source.agni> [target..]\n", stderr);
        return 2;
    }
    // The frontend's depth guards derive from this thread's stack (src/stack.hpp): the twin
    // sources nest sums deeper than the plain main-thread budget allows.
    return Agni::RunOnFrontendStack(
        [&]
        {
            return Probe(argc, argv);
        });
}
