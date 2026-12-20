#ifndef AGNI_SRC_DRIVER_BUILD_METADATA_H_
#define AGNI_SRC_DRIVER_BUILD_METADATA_H_
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace crux {
struct CacheState;
struct CguArtifacts;
struct FilePlan;
struct FileRequest;
struct Partition;
struct Program;
struct Source;
struct Timings;
struct WarmRecheck;

// Serialize in module and partition order regardless of worker count.
// Return source fingerprints for the daemon's next warm recheck.
struct BuildMetadata {
  const FileRequest& file_request;
  const Program& program;
  const Partition& cgus;
  const CacheState& cache_state;
  const CguArtifacts& artifacts;
  Timings& timings;
  std::vector<std::string> Write(const Source& source,
                                 const FilePlan& file_plan,
                                 const WarmRecheck& warm,
                                 const std::filesystem::path& cache) const;

 private:
  std::vector<std::string> FingerprintSources(const WarmRecheck& warm) const;
  void AppendUnits(std::string& metadata,
                   const std::vector<std::string>& source_fingerprints) const;
  void AppendObjects(std::string& metadata,
                     std::optional<std::string>& build_record) const;
};
}  // namespace crux
#endif  // AGNI_SRC_DRIVER_BUILD_METADATA_H_
