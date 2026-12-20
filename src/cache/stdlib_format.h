#ifndef AGNI_SRC_CACHE_STDLIB_FORMAT_H_
#define AGNI_SRC_CACHE_STDLIB_FORMAT_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"

namespace Agni {

constexpr size_t kStdCacheMaxObjBytes = size_t{64}
                                        << 20;  // 64 MiB per stdlib object
constexpr size_t kStdCacheMaxMetaBytes = 512;   // .sha integrity sidecar
constexpr size_t kStdCacheMaxCalleesBytes =
    size_t{1} << 20;  // 1 MiB per O2 copy callees file

// Integrity metadata companion for a cached stdlib object (`<key>.sha`).
struct StdObjectMeta {
  uint64_t size = 0;
  Digest blake3{};
};
std::string FormatStdObjectMeta(const Digest& secret,
                                const StdObjectMeta& meta);
std::optional<StdObjectMeta> ParseStdObjectMeta(const Digest& secret,
                                                std::string_view bytes);

// Integrity-checked O2 `cross_unit_inline` callees record for a `shipped_std`
// CGU.
std::string FormatStdCallees(const Digest& secret,
                             const std::vector<std::string>& callees);
std::optional<std::vector<std::string>> ParseStdCallees(
    const Digest& secret, std::string_view bytes,
    size_t max_bytes = kStdCacheMaxCalleesBytes);

}  // namespace Agni

#endif  // AGNI_SRC_CACHE_STDLIB_FORMAT_H_
