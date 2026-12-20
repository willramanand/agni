#ifndef AGNI_SRC_CACHE_STDLIB_FORMAT_H_
#define AGNI_SRC_CACHE_STDLIB_FORMAT_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/digest.h"

namespace crux {

constexpr size_t std_cache_max_obj_bytes = size_t{64}
                                           << 20;  // 64 MiB per stdlib object
constexpr size_t std_cache_max_meta_bytes = 512;   // .sha integrity sidecar
constexpr size_t std_cache_max_callees_bytes =
    size_t{1} << 20;  // 1 MiB per O2 copy callees file

// Integrity metadata companion for a cached stdlib object (`<key>.sha`).
struct StdObjectMeta {
  uint64_t size = 0;
  Digest blake3{};
};
std::string format_std_object_meta(const Digest& secret,
                                   const StdObjectMeta& meta);
std::optional<StdObjectMeta> parse_std_object_meta(const Digest& secret,
                                                   std::string_view bytes);

// Integrity-checked O2 `cross_unit_inline` callees record for a `shipped_std`
// CGU.
std::string format_std_callees(const Digest& secret,
                               const std::vector<std::string>& callees);
std::optional<std::vector<std::string>> parse_std_callees(
    const Digest& secret, std::string_view bytes,
    size_t max_bytes = std_cache_max_callees_bytes);

}  // namespace crux

#endif  // AGNI_SRC_CACHE_STDLIB_FORMAT_H_
