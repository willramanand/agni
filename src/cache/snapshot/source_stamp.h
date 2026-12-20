#ifndef AGNI_SRC_CACHE_SNAPSHOT_SOURCE_STAMP_H_
#define AGNI_SRC_CACHE_SNAPSHOT_SOURCE_STAMP_H_

#include <cstddef>
#include <string_view>

#include "cache/snapshot/binary.h"
#include "hash.hpp"

namespace crux::snapshot_internal {

inline bool valid_export_token(std::string_view s) {
  if (s.empty() || s.size() > 4096) {
    return false;
  }
  return s.find('\0') == std::string_view::npos &&
         s.find('\x1f') == std::string_view::npos;
}

inline bool valid_export_rel_path(std::string_view p) {
  if (!valid_export_token(p) || p.front() == '/' ||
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

void write_source_stamp(BinWriter& w, const auto& file) {
  w.raw_str(file.rel_path);
  if constexpr (requires { file.runtime_path; }) {
    w.raw_str(file.runtime_path);
  }
  w.bytes(file.source_blake3.data(), hash_size);
  w.u64(file.stat.dev);
  w.u64(file.stat.file_id_lo);
  w.u64(file.stat.file_id_hi);
  w.u64(file.stat.size);
  w.i64(file.stat.mtime_ns);
  w.i64(file.stat.ctime_ns);
  w.i64(file.stored_at_ns);
}

bool read_source_stamp(BinReader& r, auto& file) {
  file.rel_path = r.raw_str();
  if constexpr (requires { file.runtime_path; }) {
    file.runtime_path = r.raw_str();
  }
  if (r.failed || !valid_export_rel_path(file.rel_path) ||
      !r.read_bytes(file.source_blake3.data(), hash_size)) {
    return false;
  }
  file.stat.dev = r.u64();
  file.stat.file_id_lo = r.u64();
  file.stat.file_id_hi = r.u64();
  file.stat.size = r.u64();
  file.stat.mtime_ns = r.i64();
  file.stat.ctime_ns = r.i64();
  file.stored_at_ns = r.i64();
  return !r.failed;
}

}  // namespace crux::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_SOURCE_STAMP_H_
