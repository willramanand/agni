#ifndef AGNI_SRC_DRIVER_OUTPUT_GUARD_H_
#define AGNI_SRC_DRIVER_OUTPUT_GUARD_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <unordered_map>
#include <vector>

#include "platform/Files.hpp"

namespace Agni {
struct FileRequest;
struct SourcePlan;
struct Program;

// One guard per loaded program. Inputs outlive the guard and their paths
// remain fixed while destinations are checked. Delay filesystem probes
// until an output is requested, then share them across all products.
class OutputGuard {
 public:
  OutputGuard(const FileRequest& request, const SourcePlan* plan,
              const Program& program)
      : request_(request), plan_(plan), program_(program) {}
  bool Protects(const std::filesystem::path& destination);

 private:
  struct GuardEntry {
    std::filesystem::path path;
    bool probed = false;
    bool exists = false;
    std::optional<FileIdentity> id;
    std::optional<std::filesystem::path> weak;
  };

  struct LoadedInput {
    std::size_t unit;
    // No index means the unit source. The root source is already in always_.
    std::optional<std::size_t> embedded;
    bool probed = false;
    std::optional<FileIdentity> id = std::nullopt;
  };

  void IndexRequiredInputs();
  static void Probe(GuardEntry& entry);
  bool MatchesLoadedInput(const std::filesystem::path& destination,
                          const std::optional<FileIdentity>& dest_id,
                          std::uintmax_t size);

  const FileRequest& request_;
  const SourcePlan* plan_;
  const Program& program_;
  bool ready_ = false;
  bool sizes_ready_ = false;
  std::vector<GuardEntry> always_;
  std::unordered_map<std::uintmax_t, std::vector<LoadedInput>> inputs_by_size_;
};
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_OUTPUT_GUARD_H_
