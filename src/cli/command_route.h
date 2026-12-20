#ifndef AGNI_SRC_CLI_COMMAND_ROUTE_H_
#define AGNI_SRC_CLI_COMMAND_ROUTE_H_

namespace Agni::cli {
enum class CommandRoute {
  kFile,
  kProject,
  kFormatter,
  kExplain,
  kLanguageServer,
  kBindC,
  kSymbolize,
  kDaemon,
};

// Classify without opening files or validating options. argc includes argv[0].
CommandRoute RouteCommand(int argc, const char* const* argv);

}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_COMMAND_ROUTE_H_
