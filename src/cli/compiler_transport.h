#ifndef AGNI_SRC_CLI_COMPILER_TRANSPORT_H_
#define AGNI_SRC_CLI_COMPILER_TRANSPORT_H_

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "package/Error.hpp"

namespace Agni::cli {
struct CompileResult;

// The caller keeps all source-plan and test-list files alive through Execute.
struct CompilerCommand {
  std::vector<std::string> arguments;
  const std::filesystem::path& destination;
  bool checking;
  bool timings;
  bool noop_missed;
  std::string noop_explain;
  bool suppress_tty_progress;
  std::uint32_t daemon_pool_slot;
};

// Shared by the parallel project test workers. Each call revalidates the
// selected compiler and owns its output and environment.
struct CompilerTransport {
  const std::filesystem::path& compiler;
  std::chrono::steady_clock::time_point started;
  const std::vector<std::pair<std::string, std::string>>& progress_environment;
  const std::vector<std::pair<std::string, std::string>>& diag_environment;
  std::optional<bool> daemon_flag;
  bool verbose;
  bool explain_cache;
  std::mutex& verbose_mu;

  [[nodiscard]] std::expected<void, project::Error> Execute(
      CompilerCommand request, CompileResult& out) const;
};
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_COMPILER_TRANSPORT_H_
