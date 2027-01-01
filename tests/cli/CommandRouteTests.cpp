#include "cli/CommandRoute.hpp"

#include <cstdio>
#include <initializer_list>
#include <span>
#include <string_view>

#include "cli/ProjectRequest.hpp"

namespace
{
using Agni::Cli::CommandRoute;
auto Check(std::initializer_list<const char*> args, CommandRoute expected, bool json = false) -> bool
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
        return false;
    }
    return true;
}
} // namespace

auto main() -> int
{
    int failures = 0;
    const auto k_Check = [&](std::initializer_list<const char*> args, CommandRoute expected, bool json = false)
    {
        if (!Check(args, expected, json))
        {
            ++failures;
        }
    };
    k_Check({}, CommandRoute::Project);
    k_Check({"agni"}, CommandRoute::Project);
    for (const auto* command : {"check", "build", "run", "doc"})
    {
        k_Check({"agni", command}, CommandRoute::Project);
        k_Check({"agni", command, "--manifest-path", "value.agni", "--json"}, CommandRoute::Project, true);
        k_Check({"agni", command, "--manifest-path", "--json", "--target", "-x"}, CommandRoute::Project, true);
        k_Check({"agni", command, "--format", "json", "main.agni"}, CommandRoute::File);
        k_Check({"agni", command, "--out", "--", "main.agni"}, CommandRoute::File);
        k_Check({"agni", command, "--manifest-path"}, CommandRoute::Project);
        k_Check({"agni", command, "--", "main.agni"}, CommandRoute::Project);
    }
    k_Check({"agni", "run", "--", "--json"}, CommandRoute::Project);
    k_Check({"agni", "run", "--format", "json", "--", "x"}, CommandRoute::Project, true);
    k_Check({"agni", "fuzz", "mod::fn", "--", "--json"}, CommandRoute::Project, false);
    k_Check({"agni", "fuzz", "mod::fn", "--", "--format", "json"}, CommandRoute::Project, false);
    k_Check({"agni", "fuzz", "--json", "mod::fn", "--", "--format", "human"}, CommandRoute::Project, true);
    k_Check({"agni", "check", "--json", "--format", "human"}, CommandRoute::Project, false);
    k_Check({"agni", "check", "--format", "json", "--format", "human"}, CommandRoute::Project, false);
    k_Check({"agni", "check", "--format", "human", "--format", "json"}, CommandRoute::Project, true);
    k_Check({"agni", "check", "--format", "human", "--json"}, CommandRoute::Project, true);
    k_Check({"agni", "check", "--format", "--json"}, CommandRoute::Project, false);
    k_Check({"agni", "check", "--json", "--format", "invalid"}, CommandRoute::Project, true);
    k_Check({"agni", "lint", "main.agni"}, CommandRoute::Project);
    k_Check({"agni", "fmt"}, CommandRoute::Formatter);
    k_Check({"agni", "explain"}, CommandRoute::Explain);
    k_Check({"agni", "lsp"}, CommandRoute::LanguageServer);
    k_Check({"agni", "symbolize"}, CommandRoute::Symbolize);
    k_Check({"agni", "daemon"}, CommandRoute::Daemon);
    k_Check({"agni", "bind-c"}, CommandRoute::BindC);
    k_Check({"agni", "bind-c", "--vendor"}, CommandRoute::Project);
    k_Check({"agni", "bind-c", "--header", "--vendor"}, CommandRoute::BindC);
    for (const auto* command : {"--daemon-serve", "--daemon-status", "--daemon-stop", "capabilities"})
    {
        k_Check({"agni", command}, CommandRoute::File);
    }
    return failures == 0 ? 0 : 1;
}
