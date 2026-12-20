#include "cli/compiler_inputs.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "platform/environment.h"
#include "platform/files.h"
#include "package/error.h"
#include "package/package_graph.h"
#include "package/source_walk.h"
#include "support/tool_name.h"

namespace crux::cli {
namespace fs = std::filesystem;

PlanFile::PlanFile(const std::string& data) {
  std::random_device random;
  for (std::size_t attempt = 0; attempt < 16; ++attempt) {
    directory_ = fs::temp_directory_path() /
                 (std::string(crux::tool_name) + "-inputs-" +
                  std::to_string(random()) + '-' + std::to_string(random()));
    if (fs::create_directory(directory_)) {
      path_ = directory_ / "inputs.toml";
      crux::WriteWholeFile(path_, data);
      return;
    }
  }
  throw project::Error("PKG0002",
                       "cannot create an isolated compiler input file");
}
PlanFile::~PlanFile() {
  std::error_code error;
  if (!path_.empty()) {
    fs::remove(path_, error);
  }
  fs::remove(directory_, error);
}

// L3: every module of the package's source root but the entry, as the logical
// names the entry can import (`dir.file`), sorted. A file whose path is no
// identifier chain is no module.
bool WriteGeneratedFileIfChanged(const fs::path& dst,
                                 std::string_view content) {
  std::error_code ec;
  if (fs::is_regular_file(dst, ec)) {
    const auto existing = crux::ReadBounded(dst, size_t{64} * 1024 * 1024);
    if (existing.status == crux::BoundedRead::kOk && existing.text == content) {
      return false;
    }
  }
  if (!dst.parent_path().empty()) {
    fs::create_directories(dst.parent_path());
  }
  std::ofstream out(dst, std::ios::binary | std::ios::trunc);
  if (!out) {
    throw project::Error("PKG0003", "cannot write " + dst.string());
  }
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  out.close();
  if (!out) {
    throw project::Error("PKG0003", "failed writing " + dst.string());
  }
  return true;
}

std::vector<std::string> TestModuleNames(const project::Package& package) {
  const auto identifier = [](const std::string& part) {
    return !part.empty() &&
           !std::isdigit(static_cast<unsigned char>(part[0])) &&
           std::all_of(part.begin(), part.end(), [](char c) {
             return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
           });
  };
  std::vector<std::string> names;
  const auto entry = package.entry.lexically_normal();
  for (const auto& file : project::ModuleSources(package)) {
    if (file == entry) {
      continue;
    }
    auto relative =
        file.lexically_relative(package.source_root.lexically_normal());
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
  if (!cli_build_dir.empty()) {
    return fs::absolute(cli_build_dir).lexically_normal();
  }
  if (const auto env_build = crux::AgniEnv("BUILD_DIR");
      env_build && !env_build->empty()) {
    return fs::absolute(*env_build).lexically_normal();
  }
  if (manifest_build_dir && !manifest_build_dir->empty()) {
    return *manifest_build_dir;
  }
  return root / std::string(".agni") / "build";
}

}  // namespace crux::cli
