#pragma once

#include <cstddef>
#include <string_view>
#include <vector>

#include "link/CoffInspection.hpp"

namespace Agni
{

constexpr std::size_t k_DevDepsMaxExports = 60000;
// Returns whether a COFF defined code symbol is safe to export via a Windows
// `.def` file for `dev-deps-<key>.dll` (excludes CRT inline COMDATs, C++
// mangled internals, and entry points).
auto IsExportableDevDepsSymbol(std::string_view name) -> bool;

struct DevDepsCandidate
{
    enum class Kind
    {
        StdCgu,
        DepCgu,
        VendorArchive,
        Runtime
    };
    Kind m_Kind = Kind::StdCgu;
    CoffSymbolSummary m_Symbols;
    bool m_Eligible = true;
};

// The Windows PE/COFF partitioning fixpoint decides which candidates
// can safely move into `dev-deps-<key>.dll` without any EXE->DLL DATA
// reference, EXE->DLL non-exportable code reference, or DLL->EXE symbol
// reference. Returns a boolean mask aligned with `candidates` (empty if
// `kRuntime` cannot stay in the DLL or eligibility thresholds are not met).
auto PartitionDevDepsWindows(const std::vector<CoffSymbolSummary>& exeObjects,
                             const std::vector<DevDepsCandidate>& candidates) -> std::vector<bool>;

namespace LinkInternal
{
auto IsMsvcPrivateComdatSymbol(std::string_view name) -> bool;
} // namespace LinkInternal

} // namespace Agni
