#ifndef AGNI_SRC_CLI_PROGRAM_RUN_H_
#define AGNI_SRC_CLI_PROGRAM_RUN_H_

#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "package/Error.hpp"

namespace Agni::cli {
struct CompileResult;

// Cap buffered user output even for a program that prints continuously.
// Compiler output is captured in full.
inline constexpr std::size_t kProgramOutputLimit = std::size_t{4} * 1024 * 1024;

struct ProgramRun {
  std::string_view command;
  bool json;
  const std::filesystem::path& destination;
  const std::vector<std::string>& arguments;
  const std::filesystem::path& root;
  const std::string& fuzz_directory;

  [[nodiscard]] std::expected<int, project::Error> Execute(
      CompileResult& out) const;
};
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_PROGRAM_RUN_H_
