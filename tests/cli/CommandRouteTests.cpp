#include "cli/CommandRoute.hpp"

#include <cstdio>
#include <initializer_list>
#include <span>
#include <string_view>

#include "cli/ProjectRequest.hpp"

namespace
{
using Agni::Cli::CommandRoute;
int g_Failures = 0;

void Check(std::initializer_list<const char*> args, CommandRoute expected, bool json = false)
{
    const Agni::Cli::ProjectRequest k_Request{std::span(args), {}};
    if (Agni::Cli::RouteCommand(static_cast<int>(args.size()), args.begin()) != expected ||
        (expected == CommandRoute::Project && k_Request.WantsJson() != json) ||
        k_Request.Command() != (args.size() >= 2 ? args.begin()[1] : std::string_view("help")))
    {
        std::fprintf(stderr, "unexpected command route or report mode");
        for (const char* arg : args)
        {
            std::fprintf(stderr, " %s", arg);
        }
        std::fprintf(stderr, "\n");
        ++g_Failures;
    }
}
} // namespace

auto main() -> int
{
    Check({}, CommandRoute::Project);
    Check({"agni"}, CommandRoute::Project);
    for (const auto* command : {"check", "build", "run", "doc"})
    {
        Check({"agni", command}, CommandRoute::Project);
        Check({"agni", command, "--manifest-path", "value.agni", "--json"}, CommandRoute::Project, true);
        Check({"agni", command, "--manifest-path", "--json", "--target", "-x"}, CommandRoute::Project, true);
        Check({"agni", command, "--format", "json", "main.agni"}, CommandRoute::File);
        Check({"agni", command, "--out", "--", "main.agni"}, CommandRoute::File);
        Check({"agni", command, "--manifest-path"}, CommandRoute::Project);
        Check({"agni", command, "--", "main.agni"}, CommandRoute::Project);
    }
    Check({"agni", "run", "--", "--json"}, CommandRoute::Project);
    Check({"agni", "run", "--format", "json", "--", "x"}, CommandRoute::Project, true);
    Check({"agni", "lint", "main.agni"}, CommandRoute::Project);
    Check({"agni", "fmt"}, CommandRoute::Formatter);
    Check({"agni", "explain"}, CommandRoute::Explain);
    Check({"agni", "lsp"}, CommandRoute::LanguageServer);
    Check({"agni", "symbolize"}, CommandRoute::Symbolize);
    Check({"agni", "daemon"}, CommandRoute::Daemon);
    Check({"agni", "bind-c"}, CommandRoute::BindC);
    Check({"agni", "bind-c", "--vendor"}, CommandRoute::Project);
    Check({"agni", "bind-c", "--header", "--vendor"}, CommandRoute::BindC);
    for (const auto* command : {"--daemon-serve", "--daemon-status", "--daemon-stop", "capabilities"})
    {
        Check({"agni", command}, CommandRoute::File);
    }
    return g_Failures == 0 ? 0 : 1;
}
