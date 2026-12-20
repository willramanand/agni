#include "driver/output_guard.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <unordered_set>

#include "driver/file_export.h"
#include "driver/file_request.h"
#include "model/program.h"
#include "model/unit.h"
#include "modules/source_plan.h"
#include "platform/files.h"
#include "source/source_file.h"
#include "stage_timer.hpp"

namespace crux {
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
    for (const auto& [id, package] : plan_->packages) {
      (void)id;
      add_always(package.entry);
    }
  }
  add_always(program_.units.front()->source->path);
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
        dest_weak = fs::weakly_canonical(destination);
      }
      if (!entry.weak) {
        entry.weak = fs::weakly_canonical(entry.path);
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
  if (!size || size_ec || program_.units.size() <= 1) {
    return false;
  }

  return MatchesLoadedInput(destination, dest_id, *size);
}
bool OutputGuard::MatchesLoadedInput(const fs::path& destination,
                                     const std::optional<FileIdentity>& dest_id,
                                     std::uintmax_t size) {
  if (!sizes_ready_) {
    sizes_ready_ = true;
    unit_ids_.resize(program_.units.size());
    unit_probed_.resize(program_.units.size(), 0);
    for (std::size_t i = 1; i < program_.units.size(); ++i) {
      units_by_size_[program_.units[i]->source->text.size()].push_back(i);
    }
  }
  const auto bucket = units_by_size_.find(size);
  if (bucket == units_by_size_.end()) {
    return false;
  }
  for (const std::size_t idx : bucket->second) {
    if (!unit_probed_[idx]) {
      unit_probed_[idx] = 1;
      unit_ids_[idx] = GetFileIdentity(program_.units[idx]->source->path);
    }
    if (dest_id && unit_ids_[idx]) {
      if (*dest_id == *unit_ids_[idx]) {
        return true;
      }
    } else if (SamePath(destination, program_.units[idx]->source->path)) {
      return true;
    }
  }
  return false;
}
}  // namespace crux
