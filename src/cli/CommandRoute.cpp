#include "cli/CommandRoute.hpp"

#include <string_view>

namespace Agni::Cli
{
// The project and compiler option parsers retain responsibility for validation.
// Consume option values before looking for a source, even if a value looks like
// a path or starts with '-'. Only four commands accept both forms.
auto RouteCommand(int argc, const char* const* argv) -> CommandRoute
{
    if (argc < 2)
    {
        return CommandRoute::Project;
    }
    const std::string_view k_Command = argv[1];
    if (k_Command == "capabilities")
    {
        return CommandRoute::File;
    }
    if (k_Command == "--daemon-serve" || k_Command == "--daemon-status" || k_Command == "--daemon-stop")
    {
        return CommandRoute::File;
    }
    if (k_Command == "fmt")
    {
        return CommandRoute::Formatter;
    }
    if (k_Command == "guide")
    {
        return CommandRoute::Guide;
    }
    if (k_Command == "examples")
    {
        return CommandRoute::Examples;
    }
    if (k_Command == "api")
    {
        return CommandRoute::Api;
    }
    if (k_Command == "search")
    {
        return CommandRoute::Search;
    }
    if (k_Command == "context")
    {
        return CommandRoute::Context;
    }
    if (k_Command == "explain")
    {
        return CommandRoute::Explain;
    }
    if (k_Command == "lsp")
    {
        return CommandRoute::LanguageServer;
    }
    if (k_Command == "symbolize")
    {
        return CommandRoute::Symbolize;
    }
    if (k_Command == "daemon")
    {
        return CommandRoute::Daemon;
    }
    if (k_Command == "inspect")
    {
        return CommandRoute::Inspect;
    }
    if (k_Command == "audit")
    {
        return CommandRoute::Audit;
    }
    if (k_Command == "debug-probe")
    {
        return CommandRoute::DebugProbe;
    }
    if (k_Command == "android")
    {
        return CommandRoute::Android;
    }
    // --vendor generates imports for a package. Plain bind-c loads libclang.
    if (k_Command == "bind-c" && (argc < 3 || std::string_view(argv[2]) != "--vendor"))
    {
        return CommandRoute::BindC;
    }
    if (k_Command != "check" && k_Command != "build" && k_Command != "run" && k_Command != "doc")
    {
        return CommandRoute::Project;
    }
    // --lib is a switch on new, a valued argument on a file build.
    constexpr std::string_view k_WithValue[] = {
        "--ab",
        "--add",
        "--android-api",
        "--android-ndk",
        "--api-url",
        "--borrow-work-scale",
        "--branch",
        "--build-dir",
        "--cache-dir",
        "--cache-root",
        "--code",
        "--copy-to",
        "--coverage-format",
        "--coverage-out",
        "--diagnostics-json",
        "--diagnostics-version",
        "--emit",
        "--emit-deps",
        "--emit-dir",
        "--emit-header",
        "--emit-layout",
        "--error-limit",
        "--exclude",
        "--exclude-tag",
        "--features",
        "--format",
        "--git",
        "--language",
        "--lib",
        "--manifest-path",
        "--max-ratio",
        "--migrate",
        "--module-root",
        "--no-shared-dep",
        "--out",
        "--output",
        "--package",
        "--path",
        "--profile",
        "--reason",
        "--registry",
        "--remove",
        "--repo",
        "--rev",
        "--runner",
        "--save",
        "--shared-dep",
        "--shared-dep-pkg",
        "--source-plan",
        "--std-root",
        "--subdir",
        "--tag",
        "--target",
        "--target-sdk",
        "--test-filter",
        "--test-jobs",
        "--test-modules",
        "--timings",
        "--version",
        "-j",
        "-o",
    };
    for (int i = 2; i < argc; ++i)
    {
        const std::string_view k_Token = argv[i];
        if (!k_Token.starts_with('-'))
        {
            return CommandRoute::File;
        }
        if (k_Token == "--")
        {
            return CommandRoute::Project;
        }
        for (const auto k_Option : k_WithValue)
        {
            if (k_Token == k_Option)
            {
                ++i;
                break;
            }
        }
    }
    return CommandRoute::Project;
}
} // namespace Agni::Cli
