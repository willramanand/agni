// Prints the IR signature lines (`define` / `declare`) lowering emits for one source file under
// every target of the table, `target <name> <llvm triple>` before each group. agni refuses a
// native build for a target the host cannot link (E0901), so test_c_scalars.py reads the C ABI
// extension attributes (`signext` / `zeroext`, R6a.1 c_abi.cpp) of all six targets here and
// compares them with `clang --target=<triple> -S -emit-llvm` of the same C prototypes.
#include "borrow/Check.hpp"
#include "diagnostics/Recovery.hpp"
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
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace
{
struct ProbeOptions
{
    bool m_Calls = false;
    bool m_DataLayout = false;
    bool m_Full = false;
    std::string m_Source;
    std::vector<std::string> m_Targets;
};

void PrintUsage()
{
    std::fputs("usage: agni-c-abi-probe [--calls | --datalayout | --full] <source.agni> [target..]\n", stderr);
}

auto ParseProbeOptions(int argc, const char* const* argv) -> std::optional<ProbeOptions>
{
    ProbeOptions options;
    int i = 1;
    while (i < argc)
    {
        const std::string_view k_Arg(argv[i]);
        if (k_Arg == "--calls")
        {
            options.m_Calls = true;
            ++i;
        }
        else if (k_Arg == "--datalayout")
        {
            options.m_DataLayout = true;
            ++i;
        }
        else if (k_Arg == "--full")
        {
            options.m_Full = true;
            ++i;
        }
        else if (k_Arg.starts_with("--"))
        {
            std::fprintf(stderr, "probe failed: unknown option '%s'\n", argv[i]);
            PrintUsage();
            return std::nullopt;
        }
        else
        {
            break;
        }
    }
    if (i >= argc || argv[i][0] == '\0')
    {
        std::fputs("probe failed: missing source argument\n", stderr);
        PrintUsage();
        return std::nullopt;
    }
    options.m_Source = argv[i++];
    for (; i < argc; ++i)
    {
        options.m_Targets.emplace_back(argv[i]);
    }
    return options;
}

auto ValidateRequestedTargets(const std::vector<std::string>& requested) -> bool
{
    const auto k_AllTargets = Agni::TargetDescriptions();
    bool ok = true;
    for (const auto& name : requested)
    {
        bool recognized = false;
        for (const auto& target : k_AllTargets)
        {
            if (name == target.m_Name)
            {
                recognized = true;
                break;
            }
        }
        if (!recognized)
        {
            std::fprintf(stderr, "probe failed: unknown target '%s'\n", name.c_str());
            ok = false;
        }
    }
    return ok;
}
} // namespace

static auto Probe(const ProbeOptions& options) -> int
{
    std::error_code ec;
    const std::filesystem::path k_Path = std::filesystem::absolute(options.m_Source, ec);
    if (ec)
    {
        std::fprintf(stderr, "probe failed: %s\n", ec.message().c_str());
        return 1;
    }
    size_t executed = 0;
    for (const auto& target : Agni::TargetDescriptions())
    {
        // R6a.6b: optional target names after the source keep only those targets.
        bool wanted = options.m_Targets.empty();
        for (const auto& requested : options.m_Targets)
        {
            if (requested == target.m_Name)
            {
                wanted = true;
                break;
            }
        }
        if (!wanted)
        {
            continue;
        }
        ++executed;
        const auto k_Contents = Agni::TryReadWholeFile(k_Path);
        if (!k_Contents)
        {
            std::fprintf(stderr, "probe failed: %s\n", k_Contents.error().c_str());
            return 1;
        }
        Agni::Source source{k_Path.string(), *k_Contents, {}};
        if (!source.TryValidate())
        {
            source.Report(false, {}, "check", target.m_Name);
            std::fputs("probe failed: diagnostic\n", stderr);
            return 1;
        }
        Agni::ClearThreadBail();
        const auto k_Tokens = Agni::Lex(source);
        auto module = Agni::Parse(source, k_Tokens);
        auto program = Agni::LoadProgram(source, std::move(module), k_Path.parent_path(), nullptr, target);
        const auto k_ReportAndFail = [&]() -> int
        {
            Agni::ClearThreadBail();
            source.Report(false, {}, "check", target.m_Name);
            for (const auto& unit : program.m_Units)
            {
                unit->m_Source->Report(false, {}, "check", target.m_Name);
            }
            std::fputs("probe failed: diagnostic\n", stderr);
            return 1;
        };
        const auto k_HasAnyDiagnostic = [&]() -> bool
        {
            if (Agni::HasThreadBail() || !source.m_Diagnostics.empty())
            {
                return true;
            }
            for (const auto& unit : program.m_Units)
            {
                if (!unit->m_Source->m_Diagnostics.empty())
                {
                    return true;
                }
            }
            return false;
        };
        if (k_HasAnyDiagnostic())
        {
            return k_ReportAndFail();
        }
        Agni::Check(program, true);
        if (k_HasAnyDiagnostic())
        {
            return k_ReportAndFail();
        }
        uint64_t work = 0;
        Agni::CheckBorrows(program, work);
        if (k_HasAnyDiagnostic())
        {
            return k_ReportAndFail();
        }
        const auto k_Cgus = Agni::PlanPartition(program, false);
        if (k_HasAnyDiagnostic())
        {
            return k_ReportAndFail();
        }
        if (options.m_DataLayout)
        {
            std::printf("target %s %s %s\n", target.m_Name, target.m_LlvmTriple, target.m_LlvmDatalayout);
        }
        else
        {
            std::printf("target %s %s\n", target.m_Name, target.m_LlvmTriple);
        }
        for (size_t i = 0; i < k_Cgus.m_Cgus.size(); ++i)
        {
            const auto k_Lowered = Agni::LlvmIr(program, k_Cgus, i);
            if (!k_Lowered.Ok())
            {
                std::fprintf(stderr, "probe failed: %s\n", k_Lowered.m_Message.c_str());
                return 1;
            }
            if (options.m_Full)
            {
                std::printf("cgu %zu\n%s\n", i, k_Lowered.m_Text.c_str());
                continue;
            }
            std::istringstream text(k_Lowered.m_Text);
            for (std::string line; std::getline(text, line);)
            {
                // H9.1b: `--calls` keeps call instructions too (variadic call shapes).
                if (line.starts_with("define ") || line.starts_with("declare ") ||
                    (options.m_Calls && line.find(" call ") != std::string::npos))
                {
                    std::printf("%s\n", line.c_str());
                }
            }
        }
    }
    if (executed == 0)
    {
        std::fputs("probe failed: no targets executed\n", stderr);
        return 2;
    }
    return 0;
}

auto main(int argc, char** argv) -> int // NOLINT(misc-const-correctness) -- standard main signature.
{
    const auto k_Options = ParseProbeOptions(argc, argv);
    if (!k_Options)
    {
        return 2;
    }
    if (!ValidateRequestedTargets(k_Options->m_Targets))
    {
        return 2;
    }
    // The frontend's depth guards derive from this thread's stack (src/stack.hpp): the twin
    // sources nest sums deeper than the plain main-thread budget allows.
    return Agni::RunOnFrontendStack(
        [&]
        {
            return Probe(*k_Options);
        });
}
