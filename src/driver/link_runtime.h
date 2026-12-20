#ifndef AGNI_SRC_DRIVER_LINK_RUNTIME_H_
#define AGNI_SRC_DRIVER_LINK_RUNTIME_H_
#include <filesystem>
#include <string>
#include <vector>

#include "platform/VendorCatalog.hpp"

namespace Agni {
struct BuildIdentity;
struct CacheState;
struct FilePlan;
struct FileRequest;
struct ProgramLinkDemands;
struct Source;

// Own paths and arguments through the native link and notices publication.
// Cached files are optional. The caller owns private fallback staging.
struct LinkRuntime {
  LinkRuntime(const FileRequest& file_request, const FilePlan& file_plan,
              const BuildIdentity& build_identity, CacheState& cache_state,
              const ProgramLinkDemands& link_demands, Source& source,
              const std::filesystem::path& staged_runtime,
              const std::filesystem::path& staged_int128,
              bool use_persistent_link_cache);

  std::filesystem::path linked_runtime;
  std::filesystem::path linked_int128;
  std::filesystem::path vendor_dir;
  VendorLink vendored;
  std::vector<std::string> system_links;
  std::vector<std::string> system_link_args;
  bool ok = true;
};
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_LINK_RUNTIME_H_
