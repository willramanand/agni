#include "cli/ProjectOptions.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "cli/ProjectRequest.hpp"
#include "DiagnosticIndex.hpp"
#include "DiagnosticRender.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "Noop.hpp"
#include "package/Error.hpp"
#include "package/PanicPolicy.hpp"
#include "platform/Environment.hpp"
#include "platform/ProcessTuning.hpp"
#include "Progress.hpp"
#include "support/count/ParseCount.hpp"
#include "Target.hpp"
#include "target/AndroidTarget.hpp"

namespace Agni::Cli
{
namespace
{
auto ValidTestTag(std::string_view tag) -> bool
{
    if (tag.empty() || tag.size() > 64)
    {
        return false;
    }
    return std::all_of(tag.begin(), tag.end(),
                       [](unsigned char ch)
                       {
                           return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                                  ch == '_' || ch == '.' || ch == '-';
                       });
}
} // namespace

auto ProjectOptions::Parse(const ProjectRequest& invocation, ProjectReportOptions& report)
    -> std::expected<ProjectOptions, Project::Error>
{
    ProjectOptions opts;
    std::error_code ec;
    const auto k_Cwd = std::filesystem::current_path(ec);
    if (ec)
    {
        return std::unexpected(Project::Error("PKG0002", "cannot determine current directory: " + ec.message()));
    }
    opts.m_Manifest = k_Cwd;
    const auto k_Argc = static_cast<int>(invocation.m_Arguments.size());
    const auto* argv = invocation.m_Arguments.data();
    const bool k_IsLintCommand = report.m_Command == "lint";
    const bool k_CheckOrLint = report.m_Command == "check" || k_IsLintCommand;
    opts.m_Check.m_LintCheck = k_IsLintCommand;
    opts.m_Build.m_Target = HostTarget().m_Name;
    // Verification must also bypass the in-process no-op to detect stale hits.
    const auto k_VerifyEnvironment = TryAgniEnv("VERIFY_INCREMENTAL").value_or(std::nullopt).value_or("");
    opts.m_Build.m_VerifyIncremental = !k_VerifyEnvironment.empty() && k_VerifyEnvironment != "0";
    const auto k_Fail = [](const std::string& msg) -> std::unexpected<Project::Error>
    {
        return std::unexpected(Project::Error("PKG0001", msg));
    };
    for (int i = 2; i < k_Argc; ++i)
    {
        const std::string k_Arg = argv[i];
        if (k_Arg == "--")
        {
            // Preserve each remaining argument verbatim for the program or libFuzzer.
            opts.m_Passthrough = true;
            opts.m_ProgramArguments.assign(argv + i + 1, argv + k_Argc);
            break;
        }
        const auto k_Value = [&]() -> std::expected<std::string, Project::Error>
        {
            if (i + 1 == k_Argc)
            {
                report.m_SuggestUsage = true;
                return k_Fail("missing value after " + k_Arg);
            }
            return std::string(argv[++i]);
        };
        if (k_Arg == "--format")
        {
            const auto k_Format = k_Value();
            if (!k_Format)
            {
                return std::unexpected(k_Format.error());
            }
            if (*k_Format != "json" && *k_Format != "human")
            {
                return k_Fail("supported formats are human and json");
            }
            report.m_Json = *k_Format == "json";
        }
        else if (k_Arg == "--diagnostics-version")
        {
            const auto k_Raw = k_Value();
            if (!k_Raw)
            {
                return std::unexpected(k_Raw.error());
            }
            const auto k_Requested = Agni::ParseDiagnosticVersion(*k_Raw);
            if (!k_Requested || opts.m_Diagnostics)
            {
                return k_Fail("specify --diagnostics-version once with 1.1 or 1.2");
            }
            opts.m_Diagnostics = k_Requested;
        }
        else if (k_Arg == "--language" || k_Arg.starts_with("--language="))
        {
            std::string raw;
            if (k_Arg == "--language")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                raw = *k_Val;
            }
            else
            {
                raw = k_Arg.substr(11);
            }
            const auto k_Mode = Agni::ParseLanguageMode(raw);
            if (!k_Mode)
            {
                return k_Fail("--language takes \"legacy\" or \"2026\"");
            }
            opts.m_Build.m_LanguageMode = k_Mode;
        }
        else if (k_Arg == "--json")
        {
            report.m_Json = true;
        }
        else if (k_Arg == "--dev")
        {
            opts.m_Bench.m_Dev = true;
        }
        else if (k_Arg == "--save")
        {
            const auto k_Val = k_Value();
            if (!k_Val)
            {
                return std::unexpected(k_Val.error());
            }
            opts.m_Bench.m_Save = *k_Val;
        }
        else if (k_Arg == "--ab")
        {
            const auto k_Val = k_Value();
            if (!k_Val)
            {
                return std::unexpected(k_Val.error());
            }
            opts.m_Bench.m_Ab = *k_Val;
        }
        else if (k_Arg == "--max-ratio")
        {
            const auto k_SVal = k_Value();
            if (!k_SVal)
            {
                return std::unexpected(k_SVal.error());
            }
            errno = 0;
            char* end = nullptr;
            const double k_R = std::strtod(k_SVal->c_str(), &end);
            if (k_SVal->empty() || errno == ERANGE || end != k_SVal->c_str() + k_SVal->size() || !(k_R > 0.0))
            {
                return k_Fail("--max-ratio takes a positive number");
            }
            opts.m_Bench.m_MaxRatio = k_R;
        }
        else if (k_Arg == "--manifest-path")
        {
            const auto k_Val = k_Value();
            if (!k_Val)
            {
                return std::unexpected(k_Val.error());
            }
            opts.m_Manifest = *k_Val;
        }
        else if (k_Arg == "--locked")
        {
            report.m_Locked = true;
        }
        else if (k_Arg == "--offline")
        {
            report.m_Offline = true;
        }
        else if (k_Arg == "--release")
        {
            opts.m_Build.m_Release = true;
        }
        else if (k_Arg == "--profile")
        {
            // H5.3a: dev, release or a root [profile.<name>] (resolved once the graph
            // loads).
            const auto k_Val = k_Value();
            if (!k_Val)
            {
                return std::unexpected(k_Val.error());
            }
            opts.m_Build.m_Profile = *k_Val;
            if (!Agni::ValidBuildName(opts.m_Build.m_Profile))
            {
                return k_Fail("--profile takes a profile name");
            }
            if (opts.m_Build.m_Profile == "release")
            {
                opts.m_Build.m_Release = true;
            }
        }
        else if (k_Arg == "--features")
        {
            // H5.3a: comma-separated root package features (validated against
            // [features]).
            const auto k_List = k_Value();
            if (!k_List)
            {
                return std::unexpected(k_List.error());
            }
            for (std::size_t at = 0; at <= k_List->size();)
            {
                const auto k_Comma = std::min(k_List->find(',', at), k_List->size());
                opts.m_Build.m_RequestedFeatures.push_back(k_List->substr(at, k_Comma - at));
                if (!Agni::ValidBuildName(opts.m_Build.m_RequestedFeatures.back()) ||
                    opts.m_Build.m_RequestedFeatures.size() > Agni::k_MaxBuildFeatures)
                {
                    return k_Fail("--features takes comma-separated feature names");
                }
                at = k_Comma + 1;
            }
        }
        else if (k_Arg == "--no-default-features")
        {
            opts.m_Build.m_NoDefaultFeatures = true;
        }
        else if (k_Arg == "--all-features")
        {
            opts.m_Build.m_AllFeatures = true;
        }
        else if (k_Arg == "--debug" || k_Arg.starts_with("--debug="))
        {
            // H1.3a: `--debug` = full; the flag wins over the manifest profile.
            opts.m_Build.m_Debug = k_Arg == "--debug" ? "full" : k_Arg.substr(8);
            if (opts.m_Build.m_Debug != "none" && opts.m_Build.m_Debug != "lines" && opts.m_Build.m_Debug != "full")
            {
                return k_Fail("--debug takes none, lines or full");
            }
        }
        else if (k_Arg.starts_with("--opt-level="))
        {
            opts.m_Build.m_OptLevel = k_Arg.substr(12);
            if (opts.m_Build.m_OptLevel != "0" && opts.m_Build.m_OptLevel != "1" && opts.m_Build.m_OptLevel != "2" &&
                opts.m_Build.m_OptLevel != "3")
            {
                return k_Fail("--opt-level takes 0, 1, 2 or 3");
            }
        }
        else if (k_Arg.starts_with("--lto="))
        {
            opts.m_Build.m_Lto = k_Arg.substr(6);
            if (opts.m_Build.m_Lto != "off" && opts.m_Build.m_Lto != "full" && opts.m_Build.m_Lto != "thin")
            {
                return k_Fail("--lto takes off, full or thin");
            }
        }
        else if (k_Arg == "--pgo-generate" || k_Arg.starts_with("--pgo-generate="))
        {
            if (k_Arg == "--pgo-generate")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Build.m_PgoGenerate = *k_Val;
            }
            else
            {
                opts.m_Build.m_PgoGenerate = k_Arg.substr(15);
            }
            if (opts.m_Build.m_PgoGenerate.empty())
            {
                return k_Fail("--pgo-generate takes a directory");
            }
        }
        else if (k_Arg == "--pgo-use" || k_Arg.starts_with("--pgo-use="))
        {
            if (k_Arg == "--pgo-use")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Build.m_PgoUse = *k_Val;
            }
            else
            {
                opts.m_Build.m_PgoUse = k_Arg.substr(10);
            }
            if (opts.m_Build.m_PgoUse.empty())
            {
                return k_Fail("--pgo-use takes a profile file");
            }
        }
        else if (k_Arg.starts_with("--backend="))
        {
            opts.m_Build.m_Backend = k_Arg.substr(10);
            if (opts.m_Build.m_Backend != "auto" && opts.m_Build.m_Backend != "fast" &&
                opts.m_Build.m_Backend != "llvm")
            {
                return k_Fail("--backend takes auto, fast or llvm");
            }
        }
        else if (k_Arg.starts_with("--sanitize="))
        {
            // H1.5 slice 5c (D515): a compiler sanitizer set name or `none` (off);
            // wins over the manifest profile. The compiler validates the selected
            // sets (E0816); value never echoed.
            const auto k_Set = Agni::SanitizerSet(std::string_view(k_Arg).substr(11));
            if (!k_Set && k_Arg.substr(11) != "none")
            {
                return k_Fail("--sanitize takes " + Agni::SanitizerChoices(true, false));
            }
            opts.m_Build.m_Sanitize = k_Set ? *k_Set : std::string("none");
        }
        else if (k_Arg == "--vendor" && report.m_Command == "bind-c" && i == 2)
        {
            opts.m_Vendor = true;
        }
        else if (k_Arg.starts_with("--deny-panic-from="))
        {
            for (std::size_t at = 18; at <= k_Arg.size();)
            {
                const auto k_Comma = std::min(k_Arg.find(',', at), k_Arg.size());
                auto symbol = k_Arg.substr(at, k_Comma - at);
                at = k_Comma + 1;
                if (!Project::ValidCSymbol(symbol) || opts.m_Build.m_DenyPanicFrom.size() >= Project::k_MaxPanicEntries)
                {
                    return k_Fail("--deny-panic-from takes at most " + std::to_string(Project::k_MaxPanicEntries) +
                                  " comma-separated `export C fn` symbols");
                }
                if (std::find(opts.m_Build.m_DenyPanicFrom.begin(), opts.m_Build.m_DenyPanicFrom.end(), symbol) ==
                    opts.m_Build.m_DenyPanicFrom.end())
                {
                    opts.m_Build.m_DenyPanicFrom.push_back(std::move(symbol));
                }
            }
        }
        else if (k_Arg.starts_with("--panic-allowlist="))
        {
            if (k_Arg.size() == 18)
            {
                return k_Fail("--panic-allowlist takes a file");
            }
            const auto k_Abs = std::filesystem::absolute(k_Arg.substr(18), ec);
            if (ec)
            {
                return std::unexpected(Project::Error("PKG0002", "cannot resolve --panic-allowlist path"));
            }
            opts.m_Build.m_PanicAllowlist = k_Abs;
        }
        else if (k_Arg == "--lib")
        {
            opts.m_Library = true;
        }
        else if (k_Arg == "--agents")
        {
            opts.m_Agents = true;
        }
        else if (k_Arg == "--target")
        {
            const auto k_Val = k_Value();
            if (!k_Val)
            {
                return std::unexpected(k_Val.error());
            }
            opts.m_Build.m_Target = *k_Val;
        }
        else if (k_Arg == "--target-sdk" || k_Arg.starts_with("--target-sdk="))
        {
            if (k_Arg == "--target-sdk")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Build.m_TargetSdk = *k_Val;
            }
            else
            {
                opts.m_Build.m_TargetSdk = k_Arg.substr(13);
            }
            if (opts.m_Build.m_TargetSdk.empty())
            {
                return k_Fail("--target-sdk takes a directory path");
            }
        }
        else if (k_Arg == "--android-ndk" || k_Arg.starts_with("--android-ndk="))
        {
            if (k_Arg == "--android-ndk")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Build.m_AndroidNdk = *k_Val;
            }
            else
            {
                opts.m_Build.m_AndroidNdk = k_Arg.substr(14);
            }
            if (opts.m_Build.m_AndroidNdk.empty())
            {
                return k_Fail("--android-ndk takes a directory path (reason: android_ndk_missing)");
            }
        }
        else if (k_Arg == "--android-api" || k_Arg.starts_with("--android-api="))
        {
            std::string raw;
            if (k_Arg == "--android-api")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                raw = *k_Val;
            }
            else
            {
                raw = k_Arg.substr(14);
            }
            const auto k_Parsed = Agni::ParseAndroidApiLevel(raw);
            if (!k_Parsed)
            {
                return k_Fail(k_Parsed.error().m_Message +
                              " (reason: " + std::string(k_Parsed.error().ReasonCode()) + ")");
            }
            if (opts.m_Build.m_AndroidApiExplicit && opts.m_Build.m_AndroidApi != *k_Parsed)
            {
                return k_Fail("conflicting --android-api flags (reason: android_api_conflict)");
            }
            opts.m_Build.m_AndroidApi = *k_Parsed;
            opts.m_Build.m_AndroidApiExplicit = true;
        }
        else if (k_Arg == "--runner" || k_Arg.starts_with("--runner="))
        {
            if (k_Arg == "--runner")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Build.m_Runner = *k_Val;
            }
            else
            {
                opts.m_Build.m_Runner = k_Arg.substr(9);
            }
            if (opts.m_Build.m_Runner != "qemu-user")
            {
                return k_Fail("--runner must be qemu-user");
            }
        }
        else if (k_Arg == "--error-limit")
        {
            const auto k_Val = k_Value();
            if (!k_Val)
            {
                return std::unexpected(k_Val.error());
            }
            opts.m_Build.m_ErrorLimit = *k_Val;
            if (!Agni::ParseCount(opts.m_Build.m_ErrorLimit))
            {
                return k_Fail("--error-limit takes a decimal count (0 = unlimited)");
            }
        }
        else if (k_Arg == "--no-incremental")
        {
            opts.m_Build.m_NoIncremental = true;
        }
        else if (k_Arg == "--explain-cache")
        {
            opts.m_Build.m_ExplainCache = true;
        }
        else if (k_Arg == "--fail-fast")
        {
            opts.m_Test.m_FailFast = true;
        }
        else if (k_Arg == "--separate-test-bins")
        {
            opts.m_Test.m_SeparateBins = true;
        }
        else if (k_Arg == "--affected")
        {
            opts.m_Test.m_Affected = true;
        }
        else if (k_Arg == "--explain-affected")
        {
            opts.m_Test.m_ExplainAffected = true;
        }
        else if (k_Arg == "--impact-report" || k_Arg.starts_with("--impact-report="))
        {
            if (k_Arg == "--impact-report")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Test.m_ImpactReport = *k_Val;
            }
            else
            {
                opts.m_Test.m_ImpactReport = k_Arg.substr(16);
            }
        }
        else if (k_Arg == "--seed" || k_Arg.starts_with("--seed="))
        {
            std::string raw;
            if (k_Arg == "--seed")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                raw = *k_Val;
            }
            else
            {
                raw = k_Arg.substr(7);
            }
            if (raw.empty() || !std::all_of(raw.begin(), raw.end(),
                                            [](unsigned char c)
                                            {
                                                return std::isdigit(c) != 0;
                                            }))
            {
                return k_Fail("--seed takes an unsigned decimal 64-bit integer");
            }
            uint64_t parsedSeed = 0;
            const auto [k_Ptr, k_Ec] = std::from_chars(raw.data(), raw.data() + raw.size(), parsedSeed);
            if (k_Ec != std::errc{} || k_Ptr != raw.data() + raw.size())
            {
                return k_Fail("--seed must fit in unsigned 64-bit integer (0..18446744073709551615)");
            }
            opts.m_Test.m_Seed = std::move(raw);
        }
        else if (k_Arg == "--cases" || k_Arg.starts_with("--cases="))
        {
            std::string raw;
            if (k_Arg == "--cases")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                raw = *k_Val;
            }
            else
            {
                raw = k_Arg.substr(8);
            }
            const auto k_Count = Agni::ParseCount(raw);
            if (!k_Count || *k_Count == 0)
            {
                return k_Fail("--cases takes a positive decimal integer (>= 1)");
            }
            opts.m_Test.m_Cases = std::move(raw);
        }
        else if (k_Arg == "--replay" || k_Arg.starts_with("--replay="))
        {
            std::string raw;
            if (k_Arg == "--replay")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                raw = *k_Val;
            }
            else
            {
                raw = k_Arg.substr(9);
            }
            if (raw.empty())
            {
                return k_Fail("--replay requires a file path");
            }
            opts.m_Test.m_Replay = raw;
        }
        else if (k_Arg == "--no-shrink")
        {
            opts.m_Test.m_NoShrink = true;
        }
        else if (k_Arg == "--diff" || k_Arg.starts_with("--diff="))
        {
            std::string raw;
            if (k_Arg == "--diff")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                raw = *k_Val;
            }
            else
            {
                raw = k_Arg.substr(7);
            }
            if (raw.empty())
            {
                return k_Fail("--diff requires a path to a previous agni access JSON report");
            }
            opts.m_AccessDiff = raw;
        }
        else if (k_Arg == "--failed")
        {
            opts.m_Test.m_Failed = true;
        }
        else if (k_Arg == "--watch")
        {
            opts.m_Test.m_Watch = true;
        }
        else if (k_Arg == "--profile-tests")
        {
            opts.m_Test.m_ProfileTests = true;
        }
        else if (k_Arg == "--no-cache")
        {
            opts.m_Test.m_NoCache = true;
        }
        else if (k_Arg == "--no-run")
        {
            opts.m_Test.m_NoRun = true;
        }
        else if (k_Arg == "--shard" || k_Arg.starts_with("--shard="))
        {
            std::string raw;
            if (k_Arg == "--shard")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                raw = *k_Val;
            }
            else
            {
                raw = k_Arg.substr(8);
            }
            const std::size_t k_Slash = raw.find('/');
            if (k_Slash == std::string::npos || raw.find('/', k_Slash + 1) != std::string::npos)
            {
                return k_Fail("--shard takes INDEX/COUNT (1-based, e.g. 1/4)");
            }
            const auto k_Idx = Agni::ParseCount(raw.substr(0, k_Slash));
            const auto k_Cnt = Agni::ParseCount(raw.substr(k_Slash + 1));
            if (!k_Idx || !k_Cnt || *k_Cnt == 0 || *k_Idx == 0 || *k_Idx > *k_Cnt)
            {
                return k_Fail("--shard requires 1 <= INDEX <= COUNT");
            }
            opts.m_Test.m_Shard = std::move(raw);
            opts.m_Test.m_ShardIndex = *k_Idx;
            opts.m_Test.m_ShardCount = *k_Cnt;
        }
        else if (k_Arg == "--daemon")
        {
            opts.m_Build.m_DaemonFlag = true;
        }
        else if (k_Arg == "--no-daemon")
        {
            opts.m_Build.m_DaemonFlag = false;
        }
        else if (k_Arg == "--dev-shared-deps")
        {
            opts.m_Build.m_DevSharedDepsFlag = true;
        }
        else if (k_Arg == "--no-dev-shared-deps")
        {
            opts.m_Build.m_DevSharedDepsFlag = false;
        }
        else if (k_Arg == "--shared-dep" || k_Arg.starts_with("--shared-dep="))
        {
            std::string val;
            if (k_Arg.starts_with("--shared-dep="))
            {
                val = std::string(k_Arg.substr(13));
            }
            else
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                val = *k_Val;
            }
            if (val.empty())
            {
                return k_Fail("--shared-dep takes a dependency name");
            }
            opts.m_Build.m_SharedDeps.push_back(std::move(val));
        }
        else if (k_Arg == "--no-shared-dep" || k_Arg.starts_with("--no-shared-dep="))
        {
            std::string val;
            if (k_Arg.starts_with("--no-shared-dep="))
            {
                val = std::string(k_Arg.substr(16));
            }
            else
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                val = *k_Val;
            }
            if (val.empty())
            {
                return k_Fail("--no-shared-dep takes a dependency name");
            }
            opts.m_Build.m_NoSharedDeps.push_back(std::move(val));
        }
        else if (k_Arg == "--verify-incremental")
        {
            opts.m_Build.m_VerifyIncremental = true;
        }
        else if (k_Arg == "--borrow-work-scale")
        {
            const auto k_Val = k_Value();
            if (!k_Val)
            {
                return std::unexpected(k_Val.error());
            }
            opts.m_Build.m_BorrowScale = *k_Val;
            if (!Agni::ParseCount(opts.m_Build.m_BorrowScale))
            {
                return k_Fail("--borrow-work-scale takes a decimal multiplier (0 = unlimited)");
            }
        }
        else if (k_Arg == "-j")
        {
            const auto k_Val = k_Value();
            if (!k_Val)
            {
                return std::unexpected(k_Val.error());
            }
            opts.m_Build.m_Jobs = *k_Val;
            const auto k_Count = Agni::ParseCount(opts.m_Build.m_Jobs);
            if (!k_Count || *k_Count == 0)
            {
                return k_Fail("-j takes a positive decimal thread count");
            }
        }
        else if (k_Arg == "--test-jobs" || k_Arg.starts_with("--test-jobs="))
        {
            if (k_Arg == "--test-jobs")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Test.m_Jobs = *k_Val;
            }
            else
            {
                opts.m_Test.m_Jobs = k_Arg.substr(12);
            }
            const auto k_Count = Agni::ParseCount(opts.m_Test.m_Jobs);
            if (!k_Count || *k_Count == 0)
            {
                return k_Fail("--test-jobs takes a positive decimal thread count");
            }
        }
        else if (k_Arg == "--exclude" || k_Arg.starts_with("--exclude="))
        {
            std::string excluded;
            if (k_Arg == "--exclude")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                excluded = *k_Val;
            }
            else
            {
                excluded = k_Arg.substr(10);
            }
            if (excluded.empty())
            {
                return k_Fail("--exclude takes a non-empty filter");
            }
            opts.m_Test.m_Excludes.push_back(excluded);
        }
        else if (k_Arg == "--tag" || k_Arg.starts_with("--tag=") || k_Arg == "--exclude-tag" ||
                 k_Arg.starts_with("--exclude-tag="))
        {
            const bool k_Excluding = k_Arg == "--exclude-tag" || k_Arg.starts_with("--exclude-tag=");
            const auto k_Eq = k_Arg.find('=');
            std::string raw;
            if (k_Eq == std::string::npos)
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                raw = *k_Val;
            }
            else
            {
                raw = k_Arg.substr(k_Eq + 1);
            }
            if (!k_Excluding && report.m_Command == "add")
            {
                opts.m_Git.m_Tag = raw;
                opts.m_Git.m_HasTag = true;
                continue;
            }
            if (raw.empty())
            {
                return k_Fail(std::string(k_Excluding ? "--exclude-tag" : "--tag") +
                              " takes comma-separated tag names");
            }
            auto& dest = k_Excluding ? opts.m_Test.m_ExcludeTags : opts.m_Test.m_IncludeTags;
            for (std::size_t at = 0; at <= raw.size();)
            {
                const auto k_Comma = std::min(raw.find(',', at), raw.size());
                const auto k_Tag = raw.substr(at, k_Comma - at);
                if (!ValidTestTag(k_Tag))
                {
                    return k_Fail(std::string(k_Excluding ? "--exclude-tag" : "--tag") +
                                  " takes comma-separated tags (1-64 ASCII a-z, "
                                  "A-Z, 0-9, _, ., -)");
                }
                dest.push_back(k_Tag);
                at = k_Comma + 1;
            }
        }
        else if (k_Arg == "-o")
        {
            const auto k_Val = k_Value();
            if (!k_Val)
            {
                return std::unexpected(k_Val.error());
            }
            opts.m_Build.m_Output = *k_Val;
        }
        else if (k_Arg == "--cache-dir")
        {
            const auto k_Val = k_Value();
            if (!k_Val)
            {
                return std::unexpected(k_Val.error());
            }
            opts.m_Build.m_CacheDir = *k_Val;
            if (opts.m_Build.m_CacheDir.empty())
            {
                return k_Fail("--cache-dir takes a directory");
            }
        }
        else if (k_Arg == "--build-dir" || k_Arg.starts_with("--build-dir="))
        {
            if (k_Arg == "--build-dir")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Build.m_BuildDir = *k_Val;
            }
            else
            {
                opts.m_Build.m_BuildDir = k_Arg.substr(12);
            }
            if (opts.m_Build.m_BuildDir.empty())
            {
                return k_Fail("--build-dir takes a directory");
            }
        }
        else if (k_Arg == "--copy-to" || k_Arg.starts_with("--copy-to="))
        {
            if (k_Arg == "--copy-to")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Build.m_CopyTo = *k_Val;
            }
            else
            {
                opts.m_Build.m_CopyTo = k_Arg.substr(10);
            }
            if (opts.m_Build.m_CopyTo.empty())
            {
                return k_Fail("--copy-to takes a directory");
            }
        }
        else if (k_Arg == "--timings")
        {
            const auto k_Val = k_Value();
            if (!k_Val)
            {
                return std::unexpected(k_Val.error());
            }
            opts.m_Build.m_Timings = *k_Val;
        }
        else if (k_Arg == "--path")
        {
            const auto k_Val = k_Value();
            if (!k_Val)
            {
                return std::unexpected(k_Val.error());
            }
            opts.m_Path = *k_Val;
        }
        else if (k_Arg == "--git" || k_Arg.starts_with("--git="))
        {
            if (k_Arg == "--git")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Git.m_Url = *k_Val;
            }
            else
            {
                opts.m_Git.m_Url = k_Arg.substr(6);
            }
            opts.m_Git.m_HasUrl = true;
        }
        else if (k_Arg == "--rev" || k_Arg.starts_with("--rev="))
        {
            if (k_Arg == "--rev")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Git.m_Rev = *k_Val;
            }
            else
            {
                opts.m_Git.m_Rev = k_Arg.substr(6);
            }
            opts.m_Git.m_HasRev = true;
        }
        else if (k_Arg == "--branch" || k_Arg.starts_with("--branch="))
        {
            if (k_Arg == "--branch")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Git.m_Branch = *k_Val;
            }
            else
            {
                opts.m_Git.m_Branch = k_Arg.substr(9);
            }
            opts.m_Git.m_HasBranch = true;
        }
        else if (k_Arg == "--version" || k_Arg.starts_with("--version="))
        {
            if (k_Arg == "--version")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Git.m_Version = *k_Val;
            }
            else
            {
                opts.m_Git.m_Version = k_Arg.substr(10);
            }
            opts.m_Git.m_HasVersion = true;
        }
        else if (k_Arg == "--subdir" || k_Arg.starts_with("--subdir="))
        {
            if (k_Arg == "--subdir")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Git.m_Subdir = *k_Val;
            }
            else
            {
                opts.m_Git.m_Subdir = k_Arg.substr(9);
            }
            opts.m_Git.m_HasSubdir = true;
        }
        else if (k_Arg == "--package" || k_Arg.starts_with("--package="))
        {
            if (k_Arg == "--package")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Git.m_Package = *k_Val;
            }
            else
            {
                opts.m_Git.m_Package = k_Arg.substr(10);
            }
            opts.m_Git.m_HasPackage = true;
        }
        else if (k_Arg == "--out")
        {
            const auto k_Val = k_Value();
            if (!k_Val)
            {
                return std::unexpected(k_Val.error());
            }
            opts.m_DocOut = *k_Val;
        }
        else if (k_Arg == "--open")
        {
            opts.m_OpenSite = true;
        }
        else if (k_Arg == "--policy" && k_IsLintCommand)
        {
            opts.m_Check.m_InspectPolicy = true;
        }
        else if (k_Arg == "--lint")
        {
            opts.m_Check.m_LintCheck = true;
        }
        else if (k_Arg == "--deny-warnings")
        {
            opts.m_Check.m_DenyWarnings = true;
        }
        else if (k_Arg == "--include-fixes")
        {
            opts.m_Check.m_IncludeFixes = true;
        }
        else if (k_Arg == "--emit" || k_Arg.starts_with("--emit="))
        {
            std::string raw;
            if (k_Arg == "--emit")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                raw = *k_Val;
            }
            else
            {
                raw = k_Arg.substr(7);
            }
            if (raw.empty())
            {
                return k_Fail("--emit requires one or more of mir, llvm-ir, asm, obj, dylib");
            }
            for (std::size_t pos = 0; pos <= raw.size();)
            {
                const std::size_t k_Comma = std::min(raw.find(',', pos), raw.size());
                const std::string k_Part = raw.substr(pos, k_Comma - pos);
                if (k_Part != "mir" && k_Part != "llvm-ir" && k_Part != "asm" && k_Part != "obj" && k_Part != "dylib")
                {
                    return k_Fail("unknown --emit kind '" + k_Part + "' (expected mir, llvm-ir, asm, obj, or dylib)");
                }
                if (std::find(opts.m_Build.m_EmitKinds.begin(), opts.m_Build.m_EmitKinds.end(), k_Part) ==
                    opts.m_Build.m_EmitKinds.end())
                {
                    opts.m_Build.m_EmitKinds.push_back(k_Part);
                }
                if (k_Comma == raw.size())
                {
                    break;
                }
                pos = k_Comma + 1;
            }
        }
        else if (k_Arg == "--emit-dir" || k_Arg.starts_with("--emit-dir="))
        {
            std::string raw;
            if (k_Arg == "--emit-dir")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                raw = *k_Val;
            }
            else
            {
                raw = k_Arg.substr(11);
            }
            if (raw.empty())
            {
                return k_Fail("--emit-dir takes a directory path");
            }
            opts.m_Build.m_EmitDir = raw;
        }
        else if (k_Arg == "--emit-stdout")
        {
            opts.m_Build.m_EmitStdout = true;
        }
        else if (k_Arg == "--hot-reload")
        {
            opts.m_Build.m_HotReload = true;
        }
        else if (k_Arg == "--coverage")
        {
            opts.m_Test.m_Coverage = true;
            opts.m_Build.m_Coverage = true;
        }
        else if (k_Arg == "--coverage-out" || k_Arg.starts_with("--coverage-out="))
        {
            if (k_Arg == "--coverage-out")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Test.m_CoverageOut = *k_Val;
            }
            else
            {
                opts.m_Test.m_CoverageOut = k_Arg.substr(15);
            }
            if (opts.m_Test.m_CoverageOut.empty())
            {
                return k_Fail("--coverage-out takes a file path");
            }
        }
        else if (k_Arg == "--coverage-format" || k_Arg.starts_with("--coverage-format="))
        {
            if (k_Arg == "--coverage-format")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Test.m_CoverageFormat = *k_Val;
            }
            else
            {
                opts.m_Test.m_CoverageFormat = k_Arg.substr(18);
            }
            if (opts.m_Test.m_CoverageFormat != "json" && opts.m_Test.m_CoverageFormat != "lcov" &&
                opts.m_Test.m_CoverageFormat != "summary")
            {
                return k_Fail("--coverage-format takes json, lcov, or summary");
            }
        }
        else if (k_Arg == "--doc-check")
        {
            opts.m_Check.m_DocCheck = true;
        }
        else if (k_Arg == "--check-conventions")
        {
            opts.m_Check.m_CheckConventions = true;
        }
        else if (k_Arg == "--test")
        {
            opts.m_Check.m_CheckTests = true;
        }
        else if (k_Arg == "--dry-run")
        {
            opts.m_DryRun = true;
        }
        else if (k_Arg == "--allow-dirty")
        {
            opts.m_Registry.m_AllowDirty = true;
        }
        else if (k_Arg == "--registry" || k_Arg.starts_with("--registry="))
        {
            if (k_Arg == "--registry")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Registry.m_Selector = *k_Val;
            }
            else
            {
                opts.m_Registry.m_Selector = k_Arg.substr(11);
            }
            if (opts.m_Registry.m_Selector.empty())
            {
                return k_Fail("--registry takes a registry URL or name");
            }
        }
        else if (k_Arg == "--device")
        {
            opts.m_Registry.m_HasLoginDevice = true;
        }
        else if (k_Arg == "--token" || k_Arg.starts_with("--token="))
        {
            opts.m_Registry.m_HasLoginToken = true;
            if (k_Arg.starts_with("--token="))
            {
                opts.m_Registry.m_LoginToken = k_Arg.substr(8);
            }
            else if (i + 1 < k_Argc && !std::string_view(argv[i + 1]).starts_with('-'))
            {
                opts.m_Registry.m_LoginToken = argv[++i];
            }
        }
        else if (k_Arg == "--undo")
        {
            opts.m_Registry.m_YankUndo = true;
        }
        else if (k_Arg == "--reason" || k_Arg.starts_with("--reason="))
        {
            if (k_Arg == "--reason")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Registry.m_YankReason = *k_Val;
            }
            else
            {
                opts.m_Registry.m_YankReason = k_Arg.substr(9);
            }
        }
        else if (k_Arg == "--add" || k_Arg.starts_with("--add="))
        {
            if (k_Arg == "--add")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Registry.m_OwnerAddLogin = *k_Val;
            }
            else
            {
                opts.m_Registry.m_OwnerAddLogin = k_Arg.substr(6);
            }
        }
        else if (k_Arg == "--remove" || k_Arg.starts_with("--remove="))
        {
            if (k_Arg == "--remove")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Registry.m_OwnerRemoveLogin = *k_Val;
            }
            else
            {
                opts.m_Registry.m_OwnerRemoveLogin = k_Arg.substr(9);
            }
        }
        else if (k_Arg == "--list")
        {
            if (report.m_Command == "test")
            {
                opts.m_Test.m_List = true;
            }
            else
            {
                opts.m_Registry.m_OwnerList = true;
            }
        }
        else if (k_Arg == "--check")
        {
            opts.m_Upgrade.m_Check = true;
        }
        else if (k_Arg == "--force")
        {
            opts.m_Upgrade.m_Force = true;
        }
        else if (k_Arg == "--repo" || k_Arg.starts_with("--repo="))
        {
            if (k_Arg == "--repo")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Upgrade.m_Repo = *k_Val;
            }
            else
            {
                opts.m_Upgrade.m_Repo = k_Arg.substr(7);
            }
            opts.m_Upgrade.m_HasRepo = true;
        }
        else if (k_Arg == "--api-url" || k_Arg.starts_with("--api-url="))
        {
            if (k_Arg == "--api-url")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Upgrade.m_ApiUrl = *k_Val;
            }
            else
            {
                opts.m_Upgrade.m_ApiUrl = k_Arg.substr(10);
            }
            opts.m_Upgrade.m_HasApiUrl = true;
        }
        else if (k_Arg == "--apply" || k_Arg == "--no-dry-run")
        {
            opts.m_Fix.m_ApplyFlag = true;
        }
        else if (k_Arg == "--migrate" || k_Arg.starts_with("--migrate="))
        {
            opts.m_Fix.m_HasMigrate = true;
            if (k_Arg == "--migrate")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Fix.m_MigrateTarget = *k_Val;
            }
            else
            {
                opts.m_Fix.m_MigrateTarget = k_Arg.substr(10);
            }
        }
        else if (k_Arg == "--code" || k_Arg.starts_with("--code="))
        {
            std::string raw;
            if (k_Arg == "--code")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                raw = *k_Val;
            }
            else
            {
                raw = k_Arg.substr(7);
            }
            if (raw.empty())
            {
                return k_Fail("--code takes one or more diagnostic codes");
            }
            std::size_t pos = 0;
            while (true)
            {
                const std::size_t k_Comma = raw.find(',', pos);
                const std::string_view k_Part = k_Comma == std::string::npos
                                                    ? std::string_view(raw).substr(pos)
                                                    : std::string_view(raw).substr(pos, k_Comma - pos);
                if (k_Part.empty())
                {
                    return k_Fail("empty diagnostic code in --code");
                }
                const auto k_Explained = Agni::ExplainDiagnostic(k_Part);
                if (!k_Explained)
                {
                    return k_Fail("unknown diagnostic code '" + std::string(k_Part) + "' in --code");
                }
                opts.m_Fix.m_Codes.insert(std::string(k_Explained->m_Code));
                if (k_Comma == std::string::npos)
                {
                    break;
                }
                pos = k_Comma + 1;
            }
        }
        else if (k_Arg == "--diagnostics-json" || k_Arg.starts_with("--diagnostics-json="))
        {
            if (k_Arg == "--diagnostics-json")
            {
                const auto k_Val = k_Value();
                if (!k_Val)
                {
                    return std::unexpected(k_Val.error());
                }
                opts.m_Fix.m_DiagnosticsJsonPath = *k_Val;
            }
            else
            {
                opts.m_Fix.m_DiagnosticsJsonPath = k_Arg.substr(19);
            }
        }
        else if (k_Arg == "-q" || k_Arg == "--quiet")
        {
            opts.m_Quiet = true;
        }
        else if (k_Arg == "-v" || k_Arg == "--verbose")
        {
            opts.m_Verbose = true;
        }
        else if (k_Arg.starts_with("--color="))
        {
            opts.m_ColorFlag = k_Arg.substr(8);
            if (!Agni::ValidColorValue(opts.m_ColorFlag))
            {
                return k_Fail("--color takes auto, always or never");
            }
        }
        else if (k_Arg.starts_with("--diagnostic-style="))
        {
            opts.m_DiagnosticStyleFlag = k_Arg.substr(19);
            if (!Agni::ValidDiagnosticStyle(opts.m_DiagnosticStyleFlag))
            {
                return k_Fail("--diagnostic-style takes auto, short, plain or rich");
            }
        }
        else if (k_Arg.starts_with("--progress="))
        {
            opts.m_ProgressFlag = k_Arg.substr(11);
            if (!Agni::Progress::ValidValue(opts.m_ProgressFlag))
            {
                return k_Fail("--progress takes auto, always or never");
            }
        }
        else if (k_Arg.starts_with("--priority="))
        {
            opts.m_PriorityFlag = k_Arg.substr(11);
            if (!Agni::ValidProcessPriority(opts.m_PriorityFlag))
            {
                return k_Fail("--priority takes below-normal, normal or high");
            }
        }
        else if (k_Arg.starts_with('-'))
        {
            report.m_SuggestUsage = true;
            return k_Fail("unknown option: " + k_Arg);
        }
        else
        {
            opts.m_Positional.push_back(k_Arg);
        }
    }
    if (opts.m_Diagnostics && (!report.m_Json || (!k_CheckOrLint && report.m_Command != "build")))
    {
        return k_Fail("--diagnostics-version needs check or build with --format json");
    }
    if (!opts.m_Build.m_PgoGenerate.empty() && !opts.m_Build.m_PgoUse.empty())
    {
        return k_Fail("--pgo-generate and --pgo-use cannot be used together");
    }
    return opts;
}

auto ProjectOptions::ValidateForCommand(const ProjectReportOptions& report) const -> std::expected<void, Project::Error>
{
    const bool k_CheckOrLint = report.m_Command == "check" || report.m_Command == "lint";
    const bool k_IsUpgradeCommand = report.m_Command == "upgrade";
    const bool k_BenchCmd = report.m_Command == "bench";
    const bool k_Fuzz = report.m_Command == "fuzz";
    const bool k_ExecutableCommand = report.m_Command == "build" || report.m_Command == "run";
    const bool k_BuildDirCommand =
        k_ExecutableCommand || report.m_Command == "test" || k_BenchCmd || k_Fuzz || report.m_Command == "clean";
    if (((m_Library || m_Agents) && report.m_Command != "new") ||
        ((!m_Path.empty() || m_Git.m_HasUrl || m_Git.m_HasRev || m_Git.m_HasTag || m_Git.m_HasBranch ||
          m_Git.m_HasSubdir || m_Git.m_HasPackage) &&
         report.m_Command != "add") ||
        (m_Git.m_HasVersion && report.m_Command != "add" && !k_IsUpgradeCommand) ||
        ((m_Upgrade.m_Check || m_Upgrade.m_Force || m_Upgrade.m_HasRepo || m_Upgrade.m_HasApiUrl) &&
         !k_IsUpgradeCommand) ||
        (!m_Build.m_Output.empty() && !k_ExecutableCommand) ||
        (!m_Build.m_Timings.empty() && !k_ExecutableCommand && report.m_Command != "check" &&
         report.m_Command != "test") ||
        (!m_Build.m_BuildDir.empty() && !k_BuildDirCommand) || (!m_Build.m_CopyTo.empty() && !k_ExecutableCommand) ||
        ((!m_Build.m_DenyPanicFrom.empty() || !m_Build.m_PanicAllowlist.empty()) && !k_ExecutableCommand &&
         !k_CheckOrLint) ||
        (!m_Build.m_PanicAllowlist.empty() && m_Build.m_DenyPanicFrom.empty()) ||
        ((m_Check.m_LintCheck || m_Check.m_DocCheck || m_Check.m_DenyWarnings || m_Check.m_IncludeFixes) &&
         !k_CheckOrLint) ||
        ((!m_Build.m_EmitKinds.empty() || !m_Build.m_EmitDir.empty() || m_Build.m_EmitStdout) &&
         report.m_Command != "build" && report.m_Command != "check") ||
        ((!m_Build.m_EmitDir.empty() || m_Build.m_EmitStdout) && m_Build.m_EmitKinds.empty()) ||
        (m_Build.m_HotReload && report.m_Command != "build") ||
        (m_Check.m_CheckTests && !k_CheckOrLint && report.m_Command != "fix") ||
        (m_Check.m_CheckTests && m_Fix.m_HasMigrate) ||
        (!m_Fix.m_Codes.empty() && (report.m_Command != "fix" || m_Fix.m_HasMigrate)) ||
        (m_Check.m_CheckConventions && report.m_Command != "doc" && !k_CheckOrLint) ||
        (m_DryRun && report.m_Command != "fix" && report.m_Command != "publish") || (m_DryRun && m_Fix.m_ApplyFlag) ||
        (!m_Registry.m_Selector.empty() && report.m_Command != "login" && report.m_Command != "logout" &&
         report.m_Command != "publish" && report.m_Command != "yank" && report.m_Command != "owner" &&
         report.m_Command != "add") ||
        ((m_Registry.m_HasLoginDevice || m_Registry.m_HasLoginToken) && report.m_Command != "login") ||
        (m_Registry.m_AllowDirty && report.m_Command != "publish") ||
        ((m_Registry.m_YankUndo || !m_Registry.m_YankReason.empty()) && report.m_Command != "yank") ||
        ((!m_Registry.m_OwnerAddLogin.empty() || !m_Registry.m_OwnerRemoveLogin.empty() || m_Registry.m_OwnerList) &&
         report.m_Command != "owner") ||
        ((m_Fix.m_HasMigrate || m_Fix.m_ApplyFlag || !m_Fix.m_DiagnosticsJsonPath.empty()) &&
         report.m_Command != "fix") ||
        (!m_Fix.m_DiagnosticsJsonPath.empty() && !m_Fix.m_HasMigrate) ||
        (report.m_Command == "clean" &&
         (report.m_Locked || report.m_Offline ||
          (!m_Build.m_Target.empty() && m_Build.m_Target != HostTarget().m_Name) || !m_Build.m_TargetSdk.empty() ||
          !m_Build.m_Runner.empty() || !m_Build.m_ErrorLimit.empty() || !m_Build.m_BorrowScale.empty() ||
          !m_Build.m_Jobs.empty() || m_Build.m_NoIncremental || m_Build.m_VerifyIncremental ||
          !m_Build.m_CacheDir.empty())) ||
        (!m_Build.m_Runner.empty() && report.m_Command != "run" && report.m_Command != "test" && !k_BenchCmd &&
         !k_Fuzz) ||
        (report.m_Command == "fix" &&
         (m_Build.m_NoIncremental || m_Build.m_VerifyIncremental || !m_Build.m_Jobs.empty())) ||
        // RF2.d.6 (F-043): `agni check --release` / `--profile release` checks as
        // the release build does (agni check --release; the panic gate sees
        // release lowering).
        ((m_Build.m_Release && !k_CheckOrLint && report.m_Command != "fix" && !k_ExecutableCommand &&
          report.m_Command != "test" && !k_BenchCmd && !k_Fuzz) ||
         ((!m_Build.m_Profile.empty() || !m_Build.m_RequestedFeatures.empty() || m_Build.m_NoDefaultFeatures ||
           m_Build.m_AllFeatures || m_Build.m_LanguageMode.has_value()) &&
          report.m_Command == "clean") ||
         ((((!m_Build.m_Debug.empty() || !m_Build.m_OptLevel.empty() || !m_Build.m_Lto.empty()) &&
            !(report.m_Command == "check" && !m_Build.m_EmitKinds.empty())) ||
           !m_Build.m_Sanitize.empty() || !m_Build.m_Backend.empty() || !m_Build.m_PgoGenerate.empty() ||
           !m_Build.m_PgoUse.empty() || m_Build.m_DevSharedDepsFlag.has_value() || !m_Build.m_SharedDeps.empty() ||
           !m_Build.m_NoSharedDeps.empty()) &&
          !k_ExecutableCommand && report.m_Command != "test" && !k_BenchCmd && !k_Fuzz)) ||
        ((m_Bench.m_Dev || !m_Bench.m_Save.empty() || !m_Bench.m_Ab.empty() || m_Bench.m_MaxRatio) && !k_BenchCmd) ||
        (m_Bench.m_MaxRatio && m_Bench.m_Ab.empty()) || (m_Passthrough && !k_Fuzz && report.m_Command != "run") ||
        ((!m_DocOut.empty() || m_OpenSite) && report.m_Command != "doc") ||
        (!m_AccessDiff.empty() && report.m_Command != "access") ||
        (!m_Build.m_CacheDir.empty() && !k_ExecutableCommand && !k_CheckOrLint && report.m_Command != "fix" &&
         report.m_Command != "test" && !k_BenchCmd && !k_Fuzz && report.m_Command != "doc") ||
        ((!m_Test.m_Jobs.empty() || !m_Test.m_Shard.empty() || !m_Test.m_Excludes.empty() ||
          !m_Test.m_IncludeTags.empty() || !m_Test.m_ExcludeTags.empty() || m_Test.m_FailFast ||
          m_Test.m_SeparateBins || m_Test.m_List || m_Test.m_Affected || m_Test.m_ExplainAffected ||
          !m_Test.m_ImpactReport.empty() || m_Test.m_Seed.has_value() || m_Test.m_Cases.has_value() ||
          !m_Test.m_Replay.empty() || m_Test.m_NoShrink || m_Test.m_Failed || m_Test.m_Watch || m_Test.m_ProfileTests ||
          m_Test.m_NoCache || m_Test.m_NoRun || m_Test.m_Coverage || !m_Test.m_CoverageOut.empty() ||
          !m_Test.m_CoverageFormat.empty()) &&
         report.m_Command != "test") ||
        (m_Build.m_ExplainCache && !k_ExecutableCommand && !k_CheckOrLint && report.m_Command != "test" &&
         !k_BenchCmd && !k_Fuzz))
    {
        return std::unexpected(Project::Error("PKG0001", "option does not apply to the requested command"));
    }
    if (report.m_Offline && (report.m_Command == "login" || report.m_Command == "yank" || report.m_Command == "owner" ||
                             k_IsUpgradeCommand || (report.m_Command == "publish" && !m_DryRun)))
    {
        return std::unexpected(
            Project::Error("PKG0001", "--offline cannot be used with `" + report.m_Command + "`" +
                                          (report.m_Command == "publish" ? " (without --dry-run)" : "")));
    }
    if (m_Test.m_Affected && m_Test.m_Failed)
    {
        return std::unexpected(Project::Error("PKG0001", "--affected and --failed cannot be used together"));
    }
    if (m_Test.m_List && m_Test.m_Watch)
    {
        return std::unexpected(Project::Error("PKG0001", "--list and --watch cannot be used together"));
    }
    if (m_Test.m_NoRun && (m_Test.m_Watch || m_Test.m_List || !m_Build.m_Runner.empty()))
    {
        return std::unexpected(
            Project::Error("PKG0001", "--no-run cannot be combined with --watch, --list, or --runner"));
    }
    if (m_Test.m_Watch && !m_Test.m_Shard.empty())
    {
        return std::unexpected(Project::Error("PKG0001", "--watch and --shard cannot be used together"));
    }
    if (!m_Test.m_Replay.empty() && (m_Test.m_Seed.has_value() || m_Test.m_Cases.has_value() || m_Test.m_Watch ||
                                     !m_Test.m_Shard.empty() || m_Test.m_Affected || m_Test.m_Failed))
    {
        return std::unexpected(Project::Error(
            "PKG0001", "--replay cannot be combined with --seed, --cases, --watch, --shard, --affected, or --failed"));
    }
    return {};
}
} // namespace Agni::Cli
