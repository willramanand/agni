#include "driver/OutputGuard.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <unordered_set>

#include "driver/FileExport.hpp"
#include "driver/FileRequest.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "platform/Files.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"
#include "stage_timer.hpp"

namespace Agni {
namespace fs = std::filesystem;

void OutputGuard::IndexRequiredInputs() {
  ready_ = true;
  std::unordered_set<std::string> seen;
  auto add_always = [&](const fs::path& path) {
    if (!path.empty() && seen.insert(path.string()).second) {
      always_.push_back(
          GuardEntry{path, false, false, std::nullopt, std::nullopt});
    }
  };
  add_always(request_.source_plan_path);
  add_always(request_.file_export.selector);
  if (plan_) {
    for (const auto& [id, package] : plan_->m_Packages) {
      (void)id;
      add_always(package.m_Entry);
    }
  }
  add_always(program_.m_Units.front()->m_Source->m_Path);
}
void OutputGuard::Probe(GuardEntry& entry) {
  if (!entry.probed) {
    entry.probed = true;
    std::error_code entry_ec;
    entry.exists = fs::exists(entry.path, entry_ec) && !entry_ec;
    if (entry.exists) {
      entry.id = GetFileIdentity(entry.path);
    }
  }
}
bool OutputGuard::Protects(const fs::path& destination) {
  StageScope guard("output_guard");
  if (!ready_) IndexRequiredInputs();
  std::error_code dest_ec;
  const auto dest_status = fs::status(destination, dest_ec);
  const bool dest_exists = !dest_ec && fs::exists(dest_status);
  if (!dest_exists) {
    std::optional<fs::path> dest_weak;
    for (auto& entry : always_) {
      Probe(entry);
      if (entry.exists) {
        continue;
      }
      if (!dest_weak) {
        std::error_code ec;
        const auto weak = fs::weakly_canonical(destination, ec);
        dest_weak = ec ? destination.lexically_normal() : weak;
      }
      if (!entry.weak) {
        std::error_code ec;
        const auto weak = fs::weakly_canonical(entry.path, ec);
        entry.weak = ec ? entry.path.lexically_normal() : weak;
      }
      if (*dest_weak == *entry.weak) {
        return true;
      }
    }
    return false;
  }
  const auto dest_id = GetFileIdentity(destination);
  for (auto& entry : always_) {
    Probe(entry);
    if (!entry.exists) {
      continue;
    }
    if (dest_id && entry.id) {
      if (*dest_id == *entry.id) {
        return true;
      }
    } else if (SamePath(destination, entry.path)) {
      return true;
    }
  }
  std::error_code size_ec;
  const auto size =
      fs::is_regular_file(dest_status)
          ? std::optional<std::uintmax_t>{fs::file_size(destination, size_ec)}
          : std::nullopt;
  if (!size || size_ec) {
    return false;
  }

  return MatchesLoadedInput(destination, dest_id, *size);
}

bool OutputGuard::MatchesLoadedInput(const fs::path& destination,
                                     const std::optional<FileIdentity>& dest_id,
                                     std::uintmax_t size) {
  if (!sizes_ready_) {
    sizes_ready_ = true;
    for (std::size_t i = 0; i < program_.m_Units.size(); ++i) {
      const auto& unit = *program_.m_Units[i];
      if (i != 0) {
        inputs_by_size_[unit.m_Source->m_Text.size()].push_back({i, std::nullopt});
      }
      for (std::size_t j = 0; j < unit.m_Embedded.size(); ++j) {
        inputs_by_size_[unit.m_Embedded[j].m_Bytes.size()].push_back({i, j});
      }
    }
  }
  const auto bucket = inputs_by_size_.find(size);
  if (bucket == inputs_by_size_.end()) {
    return false;
  }
  for (auto& input : bucket->second) {
    const auto& unit = *program_.m_Units[input.unit];
    const auto& path = input.embedded ? unit.m_Embedded[*input.embedded].m_Path
                                      : unit.m_Source->m_Path;
    if (!input.probed) {
      input.probed = true;
      input.id = GetFileIdentity(path);
    }
    if (dest_id && input.id) {
      if (*dest_id == *input.id) {
        return true;
      }
    } else if (SamePath(destination, path)) {
      return true;
    }
  }
  return false;
}
}  // namespace Agni
