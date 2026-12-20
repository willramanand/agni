#ifndef AGNI_SRC_PARTITION_VERDICT_FIELDS_H_
#define AGNI_SRC_PARTITION_VERDICT_FIELDS_H_

#include <cstdint>
#include <string_view>

#include "base/Hash.hpp"

namespace Agni {

inline void VerdictField(Hasher& h, std::string_view sv) {
  const uint64_t len = static_cast<uint64_t>(sv.size());
  h.Update(&len, sizeof(len));
  if (!sv.empty()) {
    h.Update(sv.data(), sv.size());
  }
}

inline void VerdictU64(Hasher& h, uint64_t v) { h.Update(&v, sizeof(v)); }

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_VERDICT_FIELDS_H_
