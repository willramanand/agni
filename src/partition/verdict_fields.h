#ifndef AGNI_SRC_PARTITION_VERDICT_FIELDS_H_
#define AGNI_SRC_PARTITION_VERDICT_FIELDS_H_

#include <cstdint>
#include <string_view>

#include "hash.hpp"

namespace crux {

inline void VerdictField(Hasher& h, std::string_view sv) {
  const uint64_t len = static_cast<uint64_t>(sv.size());
  h.update(&len, sizeof(len));
  if (!sv.empty()) {
    h.update(sv.data(), sv.size());
  }
}

inline void VerdictU64(Hasher& h, uint64_t v) { h.update(&v, sizeof(v)); }

}  // namespace crux

#endif  // AGNI_SRC_PARTITION_VERDICT_FIELDS_H_
