#ifndef AGNI_SRC_CACHE_SNAPSHOT_SOURCE_STAMP_H_
#define AGNI_SRC_CACHE_SNAPSHOT_SOURCE_STAMP_H_

#include <cstddef>
#include <string_view>

#include "base/Hash.hpp"
#include "cache/snapshot/binary.h"
#include "source/ExportRoute.hpp"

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

inline void WriteSourceStamp(BinWriter& w, const ModuleExportHop& file) {
  w.WriteRawString(file.m_RelPath);
  w.Bytes(file.m_SourceBlake3.data(), k_HashSize);
  w.WriteU64(file.m_Stat.m_Dev);
  w.WriteU64(file.m_Stat.m_FileIdLo);
  w.WriteU64(file.m_Stat.m_FileIdHi);
  w.WriteU64(file.m_Stat.m_Size);
  w.WriteI64(file.m_Stat.m_MtimeNs);
  w.WriteI64(file.m_Stat.m_CtimeNs);
  w.WriteI64(file.m_StoredAtNs);
}

inline bool ReadSourceStamp(BinReader& r, ModuleExportHop& file) {
  file.m_RelPath = r.ReadRawString();
  if (r.failed_ || !ValidExportRelPath(file.m_RelPath) ||
      !r.ReadBytes(file.m_SourceBlake3.data(), k_HashSize)) {
    return false;
  }
  file.m_Stat.m_Dev = r.ReadU64();
  file.m_Stat.m_FileIdLo = r.ReadU64();
  file.m_Stat.m_FileIdHi = r.ReadU64();
  file.m_Stat.m_Size = r.ReadU64();
  file.m_Stat.m_MtimeNs = r.ReadI64();
  file.m_Stat.m_CtimeNs = r.ReadI64();
  file.m_StoredAtNs = r.ReadI64();
  return !r.failed_;
}

void WriteSourceStamp(BinWriter& w, const auto& file) {
  w.WriteRawString(file.rel_path);
  if constexpr (requires { file.runtime_path; }) {
    w.WriteRawString(file.runtime_path);
  }
  w.Bytes(file.source_blake3.data(), k_HashSize);
  w.WriteU64(file.stat.m_Dev);
  w.WriteU64(file.stat.m_FileIdLo);
  w.WriteU64(file.stat.m_FileIdHi);
  w.WriteU64(file.stat.m_Size);
  w.WriteI64(file.stat.m_MtimeNs);
  w.WriteI64(file.stat.m_CtimeNs);
  w.WriteI64(file.stored_at_ns);
}

bool ReadSourceStamp(BinReader& r, auto& file) {
  file.rel_path = r.ReadRawString();
  if constexpr (requires { file.runtime_path; }) {
    file.runtime_path = r.ReadRawString();
  }
  if (r.failed_ || !ValidExportRelPath(file.rel_path) ||
      !r.ReadBytes(file.source_blake3.data(), k_HashSize)) {
    return false;
  }
  file.stat.m_Dev = r.ReadU64();
  file.stat.m_FileIdLo = r.ReadU64();
  file.stat.m_FileIdHi = r.ReadU64();
  file.stat.m_Size = r.ReadU64();
  file.stat.m_MtimeNs = r.ReadI64();
  file.stat.m_CtimeNs = r.ReadI64();
  file.stored_at_ns = r.ReadI64();
  return !r.failed_;
}

}  // namespace Agni::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_SOURCE_STAMP_H_
