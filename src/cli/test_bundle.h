#ifndef AGNI_SRC_CLI_TEST_BUNDLE_H_
#define AGNI_SRC_CLI_TEST_BUNDLE_H_

#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <vector>

#include "package/Error.hpp"
#include "package/Features.hpp"

namespace Agni::cli {
struct ProjectBuild;
struct ProjectReport;
class TestPackage;

struct TestBundle {
  // One slot per input in original order. An empty entry compiles separately.
  std::vector<std::optional<std::size_t>> slots;
  std::filesystem::path executable;
};

// Only publish slots after compiling the dispatcher successfully.
[[nodiscard]] std::expected<TestBundle, Project::Error> BuildTestBundle(
    const ProjectBuild& build, const TestPackage& tests,
    const Project::FeatureSets& features,
    const std::filesystem::path& tests_dir,
    std::span<const std::filesystem::path> files, ProjectReport& report);
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_TEST_BUNDLE_H_
