#include "driver/Dependencies.hpp"

#include <expected>
#include <filesystem>
#include <set>
#include <string>
#include <system_error>
#include <string_view>
#include <tuple>
#include <vector>

#include "cache/InputManifest.hpp"
#include "driver/FileExport.hpp"
#include "driver/FileRequest.hpp"
#include "link/VendorNotices.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "noop.hpp"
#include "platform/Files.hpp"
#include "source/InputProbe.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
std::vector<InputProbe> UniqueInputProbes(const Program& program) {
  std::vector<InputProbe> probes;
  std::set<
      std::tuple<char, std::string_view, std::string_view, std::string_view>>
      seen;
  for (const auto& probe : program.m_InputsLog) {
    if (seen.emplace(static_cast<char>(probe.m_Kind), probe.m_Path, probe.m_Other,
                     probe.m_Result)
            .second) {
      probes.push_back(probe);
    }
  }
  return probes;
}

namespace fs = std::filesystem;

std::vector<std::string> CollectDependencies(
    const FileRequest& file_request, const Program& program, bool exporting,
    const std::vector<InputFile>& extra_files, const fs::path& extra_runtime) {
  std::vector<std::string> deps;
  deps.reserve(program.m_Units.size() + extra_files.size() +
               file_request.link_archives.size() + 3);
  for (const auto& unit : program.m_Units) {
    deps.push_back(unit->m_Source->m_Path);
    for (const auto& file : unit->m_Embedded) {
      deps.push_back(file.m_Path);
    }
  }
  const auto notices_path = ThirdPartyNoticesPath(file_request.output);
  for (const auto& file : extra_files) {
    if (file.m_Path != notices_path) {
      deps.push_back(file.m_Path);
    }
  }
  if (!extra_runtime.empty()) {
    deps.push_back(extra_runtime.string());
  }
  auto abs_norm = [](const fs::path& p) {
    std::error_code ec;
    const auto abs = fs::absolute(p, ec);
    return (ec ? p : abs).lexically_normal().string();
  };
  if (!file_request.source_plan_path.empty()) {
    deps.push_back(abs_norm(file_request.source_plan_path));
  }
  if (!file_request.test_modules_path.empty()) {
    deps.push_back(abs_norm(file_request.test_modules_path));
  }
  if (exporting) {
    deps.push_back(abs_norm(file_request.file_export.selector));
  }
  for (const auto& archive : file_request.link_archives) {
    deps.push_back(archive);
  }
  return deps;
}

std::expected<void, std::string> WriteDepfile(
    const FileRequest& file_request, std::string_view dep_target,
    const std::vector<std::string>& deps) {
  if (file_request.emit_deps_path.empty()) {
    return {};
  }
  if (!file_request.emit_deps_path.parent_path().empty()) {
    std::error_code ec;
    fs::create_directories(file_request.emit_deps_path.parent_path(), ec);
  }
  return TryWriteWholeFile(file_request.emit_deps_path,
                           format_depfile(dep_target, deps));
}
}  // namespace Agni
