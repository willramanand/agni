#ifndef AGNI_SRC_MODULES_SOURCE_PROVIDER_H_
#define AGNI_SRC_MODULES_SOURCE_PROVIDER_H_

#include <filesystem>
#include <optional>
#include <string>

namespace crux {

// Editor analysis support. Open documents shadow disk files during module
// loading.
struct SourceProvider {
  SourceProvider() = default;
  SourceProvider(const SourceProvider&) = delete;
  SourceProvider& operator=(const SourceProvider&) = delete;
  virtual ~SourceProvider() = default;
  // Returns the overlay text for a path, or null when the path is read from
  // disk.
  virtual const std::string* Text(const std::filesystem::path& path) const = 0;
};

}  // namespace crux

#endif  // AGNI_SRC_MODULES_SOURCE_PROVIDER_H_
