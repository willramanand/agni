#ifndef AGNI_SRC_CACHE_SNAPSHOT_SOURCE_STAMP_H_
#define AGNI_SRC_CACHE_SNAPSHOT_SOURCE_STAMP_H_

#include <cstddef>
#include <string_view>

#include "base/Hash.hpp"
#include "cache/snapshot/binary.h"

namespace Agni::snapshot_internal {

inline bool ValidExportToken(std::string_view s) {
  if (s.empty() || s.size() > 4096) {
    return false;
  }
  return s.find('\0') == std::string_view::npos &&
         s.find('\x1f') == std::string_view::npos;
}

inline bool ValidExportRelPath(std::string_view p) {
  if (!ValidExportToken(p) || p.front() == '/' ||
      p.find('\\') != std::string_view::npos ||
      p.find(':') != std::string_view::npos) {
    return false;
  }
  size_t start = 0;
  while (start <= p.size()) {
    const size_t slash = p.find('/', start);
    const std::string_view comp = slash == std::string_view::npos
                                      ? p.substr(start)
                                      : p.substr(start, slash - start);
    if (comp.empty() || comp == "." || comp == "..") {
      return false;
    }
    if (slash == std::string_view::npos) {
      break;
    }
    start = slash + 1;
  }
  return true;
}

void WriteSourceStamp(BinWriter& w, const auto& file) {
  w.WriteRawString(file.rel_path);
  if constexpr (requires { file.runtime_path; }) {
    w.WriteRawString(file.runtime_path);
  }
  w.Bytes(file.source_blake3.data(), kHashSize);
  w.WriteU64(file.stat.dev);
  w.WriteU64(file.stat.file_id_lo);
  w.WriteU64(file.stat.file_id_hi);
  w.WriteU64(file.stat.size);
  w.WriteI64(file.stat.mtime_ns);
  w.WriteI64(file.stat.ctime_ns);
  w.WriteI64(file.stored_at_ns);
}

bool ReadSourceStamp(BinReader& r, auto& file) {
  file.rel_path = r.ReadRawString();
  if constexpr (requires { file.runtime_path; }) {
    file.runtime_path = r.ReadRawString();
  }
  if (r.failed_ || !ValidExportRelPath(file.rel_path) ||
      !r.ReadBytes(file.source_blake3.data(), kHashSize)) {
    return false;
  }
  file.stat.dev = r.ReadU64();
  file.stat.file_id_lo = r.ReadU64();
  file.stat.file_id_hi = r.ReadU64();
  file.stat.size = r.ReadU64();
  file.stat.mtime_ns = r.ReadI64();
  file.stat.ctime_ns = r.ReadI64();
  file.stored_at_ns = r.ReadI64();
  return !r.failed_;
}

}  // namespace Agni::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_SOURCE_STAMP_H_
