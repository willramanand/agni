#ifndef AGNI_SRC_CACHE_SNAPSHOT_MODEL_READER_INTERNAL_HPP_
#define AGNI_SRC_CACHE_SNAPSHOT_MODEL_READER_INTERNAL_HPP_

#include "cache/snapshot/Binary.hpp"

namespace Agni::snapshot_internal {

struct DepthGuard {
  BinReader& r;
  bool ok;
  explicit DepthGuard(BinReader& reader) : r(reader), ok(reader.EnterDepth()) {}
  ~DepthGuard() {
    if (ok) {
      r.LeaveDepth();
    }
  }
  DepthGuard(const DepthGuard&) = delete;
  DepthGuard& operator=(const DepthGuard&) = delete;
};

}  // namespace Agni::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_MODEL_READER_INTERNAL_HPP_
