#ifndef AGNI_SRC_LINK_DEV_PARTITION_H_
#define AGNI_SRC_LINK_DEV_PARTITION_H_

#include <cstddef>
#include <string_view>
#include <vector>

#include "link/coff_inspection.h"

namespace Agni {

constexpr std::size_t kDevDepsMaxExports = 60000;
// Returns whether a COFF defined code symbol is safe to export via a Windows
// `.def` file for `dev-deps-<key>.dll` (excludes CRT inline COMDATs, C++
// mangled internals, and entry points).
bool IsExportableDevDepsSymbol(std::string_view name);

struct DevDepsCandidate {
  enum class Kind { kStdCgu, kVendorArchive, kRuntime };
  Kind kind = Kind::kStdCgu;
  CoffSymbolSummary symbols;
  bool eligible = true;
};

// The Windows PE/COFF partitioning fixpoint decides which candidates
// can safely move into `dev-deps-<key>.dll` without any EXE->DLL DATA
// reference, EXE->DLL non-exportable code reference, or DLL->EXE symbol
// reference. Returns a boolean mask aligned with `candidates` (empty if
// `kRuntime` cannot stay in the DLL or eligibility thresholds are not met).
std::vector<bool> PartitionDevDepsWindows(
    const std::vector<CoffSymbolSummary>& exe_objects,
    const std::vector<DevDepsCandidate>& candidates);

namespace link_internal {
bool IsMsvcPrivateComdatSymbol(std::string_view name);
}  // namespace link_internal

}  // namespace Agni

#endif  // AGNI_SRC_LINK_DEV_PARTITION_H_
