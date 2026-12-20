#ifndef AGNI_SRC_DRIVER_INPUT_PUBLICATION_H_
#define AGNI_SRC_DRIVER_INPUT_PUBLICATION_H_
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "base/digest.h"
#include "cache/input_manifest.h"
#include "cache/products.h"

namespace crux {
struct BuildIdentity;
struct CacheState;
struct FileRequest;
struct Program;
struct Timings;
struct WarmRecheck;

// The depfile needs the same vendor inputs as the no-op probe. The warm
// cache can reuse the source digests already computed for the manifest.
struct RecordedInputs {
  std::vector<Digest> saved_source_digests;
  std::vector<InputFile> vendor_files;
};

// Publish last, with the output lock held, after object and executable
// publication. Remove any old manifest when the build cannot be recorded.
struct InputPublication {
  const FileRequest& file_request;
  const BuildIdentity& build_identity;
  const Program& program;
  CacheState& cache_state;
  Timings& timings;
  RecordedInputs Write(const std::filesystem::path& input_manifest_file,
                       const std::filesystem::path& request_slot,
                       const std::filesystem::path& slot,
                       const std::vector<std::string>& vendor_needed,
                       const WarmRecheck& warm,
                       const std::optional<FileDigest>& linked_product,
                       size_t cgu_count) const;

 private:
  bool RecordVendorFiles(const std::vector<std::string>& vendor_needed,
                         std::vector<InputFile>& vendor_files) const;
  std::vector<Digest> RecordSources(InputManifest& record,
                                    const WarmRecheck& warm) const;
};
}  // namespace crux
#endif  // AGNI_SRC_DRIVER_INPUT_PUBLICATION_H_
