#ifndef AGNI_SRC_DRIVER_BUILD_IDENTITY_H_
#define AGNI_SRC_DRIVER_BUILD_IDENTITY_H_

#include <string>

#include "noop.hpp"

namespace Agni {
struct FileRequest;
struct FilePlan;
struct Source;

// Build inputs known before source loading. The request borrows its graph
// from the enclosing FilePlan. Discovered native dependencies extend the
// link identity only after the frontend has resolved the program.
struct BuildIdentity {
  BuildIdentity(const FileRequest& options, const FilePlan& plan,
                Source& source, std::string build_id);

  NoopRequest request;
  std::string compiler_identity;
  std::string llvm_identity;
  std::string runtime_fp;
  std::string int128_fp;
  std::string link_identity;
  bool llvm_missing = false;
  bool linker_missing = false;
  bool ok = true;

 private:
  bool ResolveLinkInputs(const FileRequest& options, const FilePlan& plan,
                         Source& source);
};

}  // namespace Agni

#endif  // AGNI_SRC_DRIVER_BUILD_IDENTITY_H_
