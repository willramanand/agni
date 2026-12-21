#include "cli/CompilerInputs.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "package/SourceWalk.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "support/ToolName.hpp"

namespace Agni::cli {
namespace fs = std::filesystem;

PlanFile::PlanFile(fs::path directory, fs::path path)
    : directory_(std::move(directory)), path_(std::move(path)) {}

PlanFile::PlanFile(PlanFile&& other) noexcept
    : directory_(std::exchange(other.directory_, {})),
      path_(std::exchange(other.path_, {})) {}

PlanFile& PlanFile::operator=(PlanFile&& other) noexcept {
  if (this != &other) {
    std::error_code error;
    if (!path_.empty()) {
      fs::remove(path_, error);
    }
    if (!directory_.empty()) {
      fs::remove(directory_, error);
    }
    directory_ = std::exchange(other.directory_, {});
    path_ = std::exchange(other.path_, {});
  }
  return *this;
}

std::expected<PlanFile, Project::Error> PlanFile::Create(
    const std::string& data) {
  std::error_code ec;
  const auto temp_root = fs::temp_directory_path(ec);
  if (ec || temp_root.empty()) {
    return std::unexpected(
        Project::Error("PKG0002",
                       "cannot create an isolated compiler input file"));
  }
  std::random_device random;
  for (std::size_t attempt = 0; attempt < 16; ++attempt) {
    const auto directory =
        temp_root /
        (std::string(Agni::k_ToolName) + "-inputs-" +
         std::to_string(random()) + '-' + std::to_string(random()));
    if (fs::create_directory(directory, ec) && !ec) {
      const auto path = directory / "inputs.toml";
      if (const auto written = Agni::TryWriteWholeFile(path, data); !written) {
        std::error_code rm_ec;
        fs::remove(path, rm_ec);
        fs::remove(directory, rm_ec);
        return std::unexpected(Project::Error("PKG0002", written.error()));
      }
      return PlanFile(directory, path);
    }
    ec.clear();
  }
  return std::unexpected(Project::Error(
      "PKG0002", "cannot create an isolated compiler input file"));
}
PlanFile::~PlanFile() {
  std::error_code error;
  if (!path_.empty()) {
    fs::remove(path_, error);
  }
  if (!directory_.empty()) {
    fs::remove(directory_, error);
  }
}

// L3: every module of the package's source root but the entry, as the logical
// names the entry can import (`dir.file`), sorted. A file whose path is no
// identifier chain is no module.
std::expected<bool, Project::Error> WriteGeneratedFileIfChanged(
    const fs::path& dst, std::string_view content) {
  std::error_code ec;
  if (fs::is_regular_file(dst, ec)) {
    const auto existing = Agni::ReadBounded(dst, size_t{64} * 1024 * 1024);
    if (existing.m_Status == Agni::BoundedRead::Status::Ok && existing.m_Text == content) {
      return false;
    }
  }
  if (!dst.parent_path().empty()) {
    fs::create_directories(dst.parent_path(), ec);
    if (ec) {
      return std::unexpected(
          Project::Error("PKG0002", "cannot write " + dst.string()));
    }
  }
  std::ofstream out(dst, std::ios::binary | std::ios::trunc);
  if (!out) {
    return std::unexpected(
        Project::Error("PKG0003", "cannot write " + dst.string()));
  }
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  out.close();
  if (!out) {
    return std::unexpected(
        Project::Error("PKG0003", "failed writing " + dst.string()));
  }
  return true;
}

std::expected<std::vector<std::string>, Project::Error> TestModuleNames(
    const Project::Package& package) {
  const auto identifier = [](const std::string& part) {
    return !part.empty() &&
           !std::isdigit(static_cast<unsigned char>(part[0])) &&
           std::all_of(part.begin(), part.end(), [](char c) {
             return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
           });
  };
  const auto sources = Project::TryModuleSources(package);
  if (!sources) {
    return std::unexpected(sources.error());
  }
  std::vector<std::string> names;
  const auto entry = package.m_Entry.lexically_normal();
  for (const auto& file : *sources) {
    if (file == entry) {
      continue;
    }
    auto relative =
        file.lexically_relative(package.m_SourceRoot.lexically_normal());
    relative.replace_extension();
    std::string name;
    bool valid = !relative.empty();
    for (const auto& part : relative) {
      valid = valid && identifier(part.string());
      name += (name.empty() ? "" : ".") + part.string();
    }
    if (valid) {
      names.push_back(name);
    }
  }
  std::sort(names.begin(), names.end());
  return names;
}

fs::path ResolveBuildRoot(const fs::path& root,
                          const std::string& cli_build_dir,
                          const std::optional<fs::path>& manifest_build_dir) {
  std::error_code ec;
  if (!cli_build_dir.empty()) {
    const auto abs = fs::absolute(cli_build_dir, ec);
    return (ec ? fs::path(cli_build_dir) : abs).lexically_normal();
  }
  if (const auto env_build = Agni::TryAgniEnv("BUILD_DIR");
      env_build && *env_build && !(*env_build)->empty()) {
    const auto abs = fs::absolute(**env_build, ec);
    return (ec ? fs::path(**env_build) : abs).lexically_normal();
  }
  if (manifest_build_dir && !manifest_build_dir->empty()) {
    return *manifest_build_dir;
  }
  return root / std::string(".agni") / "build";
}

}  // namespace Agni::cli
