#pragma once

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
