#include "cli/CommandRoute.hpp"

#include <cstdio>
#include <initializer_list>
#include <span>
#include <string_view>

#include "cli/ProjectRequest.hpp"

namespace {
using Agni::cli::CommandRoute;
int failures = 0;

void Check(std::initializer_list<const char*> args, CommandRoute expected,
           bool json = false) {
  const Agni::cli::ProjectRequest request{std::span(args), {}};
  if (Agni::cli::RouteCommand(static_cast<int>(args.size()), args.begin()) !=
          expected ||
      (expected == CommandRoute::kProject && request.WantsJson() != json) ||
      request.Command() !=
          (args.size() >= 2 ? args.begin()[1] : std::string_view("help"))) {
    std::fprintf(stderr, "unexpected command route or report mode");
    for (const char* arg : args) {
      std::fprintf(stderr, " %s", arg);
    }
    std::fprintf(stderr, "\n");
    ++failures;
  }
}
}  // namespace

int main() {
  Check({}, CommandRoute::kProject);
  Check({"agni"}, CommandRoute::kProject);
  for (const auto* command : {"check", "build", "run", "doc"}) {
    Check({"agni", command}, CommandRoute::kProject);
    Check({"agni", command, "--manifest-path", "value.agni", "--json"},
          CommandRoute::kProject, true);
    Check({"agni", command, "--manifest-path", "--json", "--target", "-x"},
          CommandRoute::kProject, true);
    Check({"agni", command, "--format", "json", "main.agni"},
          CommandRoute::kFile);
    Check({"agni", command, "--out", "--", "main.agni"}, CommandRoute::kFile);
    Check({"agni", command, "--manifest-path"}, CommandRoute::kProject);
    Check({"agni", command, "--", "main.agni"}, CommandRoute::kProject);
  }
  Check({"agni", "run", "--", "--json"}, CommandRoute::kProject);
  Check({"agni", "run", "--format", "json", "--", "x"}, CommandRoute::kProject,
        true);
  Check({"agni", "lint", "main.agni"}, CommandRoute::kProject);
  Check({"agni", "fmt"}, CommandRoute::kFormatter);
  Check({"agni", "explain"}, CommandRoute::kExplain);
  Check({"agni", "lsp"}, CommandRoute::kLanguageServer);
  Check({"agni", "symbolize"}, CommandRoute::kSymbolize);
  Check({"agni", "daemon"}, CommandRoute::kDaemon);
  Check({"agni", "bind-c"}, CommandRoute::kBindC);
  Check({"agni", "bind-c", "--vendor"}, CommandRoute::kProject);
  Check({"agni", "bind-c", "--header", "--vendor"}, CommandRoute::kBindC);
  for (const auto* command :
       {"--daemon-serve", "--daemon-status", "--daemon-stop", "capabilities"}) {
    Check({"agni", command}, CommandRoute::kFile);
  }
  return failures == 0 ? 0 : 1;
}
