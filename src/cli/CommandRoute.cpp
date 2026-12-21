#include "cli/CommandRoute.hpp"

#include <string_view>

namespace Agni::cli {
// The project and compiler option parsers retain responsibility for validation.
// Consume option values before looking for a source, even if a value looks like
// a path or starts with '-'. Only four commands accept both forms.
CommandRoute RouteCommand(int argc, const char* const* argv) {
  if (argc < 2) {
    return CommandRoute::kProject;
  }
  const std::string_view command = argv[1];
  if (command == "capabilities") {
    return CommandRoute::kFile;
  }
  if (command == "--daemon-serve" || command == "--daemon-status" ||
      command == "--daemon-stop") {
    return CommandRoute::kFile;
  }
  if (command == "fmt") {
    return CommandRoute::kFormatter;
  }
  if (command == "explain") {
    return CommandRoute::kExplain;
  }
  if (command == "lsp") {
    return CommandRoute::kLanguageServer;
  }
  if (command == "symbolize") {
    return CommandRoute::kSymbolize;
  }
  if (command == "daemon") {
    return CommandRoute::kDaemon;
  }
  // --vendor generates imports for a package. Plain bind-c loads libclang.
  if (command == "bind-c" &&
      (argc < 3 || std::string_view(argv[2]) != "--vendor")) {
    return CommandRoute::kBindC;
  }
  if (command != "check" && command != "build" && command != "run" &&
      command != "doc") {
    return CommandRoute::kProject;
  }
  // --lib is a switch on new, a valued argument on a file build.
  constexpr std::string_view kWithValue[] = {
      "--ab",
      "--add",
      "--api-url",
      "--borrow-work-scale",
      "--branch",
      "--build-dir",
      "--cache-dir",
      "--cache-root",
      "--code",
      "--copy-to",
      "--diagnostics-json",
      "--diagnostics-version",
      "--emit-deps",
      "--emit-header",
      "--emit-layout",
      "--error-limit",
      "--exclude",
      "--exclude-tag",
      "--features",
      "--format",
      "--git",
      "--lib",
      "--manifest-path",
      "--max-ratio",
      "--migrate",
      "--module-root",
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
      "--save",
      "--source-plan",
      "--std-root",
      "--subdir",
      "--tag",
      "--target",
      "--test-jobs",
      "--test-modules",
      "--timings",
      "--version",
      "-j",
      "-o",
  };
  for (int i = 2; i < argc; ++i) {
    const std::string_view token = argv[i];
    if (!token.starts_with('-')) {
      return CommandRoute::kFile;
    }
    if (token == "--") {
      return CommandRoute::kProject;
    }
    for (const auto option : kWithValue) {
      if (token == option) {
        ++i;
        break;
      }
    }
  }
  return CommandRoute::kProject;
}
}  // namespace Agni::cli
