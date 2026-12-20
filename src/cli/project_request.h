#ifndef AGNI_SRC_CLI_PROJECT_REQUEST_H_
#define AGNI_SRC_CLI_PROJECT_REQUEST_H_

#include <chrono>
#include <span>
#include <string_view>

namespace Agni::cli {

// Borrows the argument strings and array until the frontend thread joins.
// Capture the timing origin before process tuning, including for cache hits.
struct ProjectRequest {
  std::span<const char* const> arguments;
  std::chrono::steady_clock::time_point started;

  std::string_view Command() const;
  bool WantsJson() const;
};

int RunProject(const ProjectRequest& invocation);
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_PROJECT_REQUEST_H_
