#pragma once

#include <cstddef>
#include <string>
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

struct DevDepsPartitionReport
{
    std::string m_FallbackReason;
    std::string m_RuntimeKickDetail;
    std::vector<std::string> m_InitialKickSamples;
    std::size_t m_TotalExports = 0;
    std::size_t m_ReferencedExports = 0;
    std::size_t m_DllMembers = 0;
    std::size_t m_KickedRule1Data = 0;
    std::size_t m_KickedRule2NonExport = 0;
    std::size_t m_KickedRule3ExeDep = 0;
    std::size_t m_KickedRule4Dup = 0;
    std::size_t m_ShardCount = 0;
    bool m_UseReferencedExportsOnly = false;
};

// The Windows PE/COFF partitioning fixpoint decides which candidates
// can safely move into `dev-deps-<key>.dll` without any EXE->DLL DATA
// reference, EXE->DLL non-exportable code reference, or DLL->EXE symbol
// reference. Returns a boolean mask aligned with `candidates` (empty if
// `kRuntime` cannot stay in the DLL or eligibility thresholds are not met).
auto PartitionDevDepsWindows(const std::vector<CoffSymbolSummary>& exeObjects,
                             const std::vector<DevDepsCandidate>& candidates, DevDepsPartitionReport* report = nullptr)
    -> std::vector<bool>;

// Packs the `inDll` candidates into one or more PE/COFF shards each having at
// most `maxExportsPerShard` exportable code symbols, keeping candidates coupled
// by cross-candidate DATA or non-exportable code edges in the same shard so all
// eligible symbols remain exported without referencing `exeUndefs`. Returns an
// empty vector if any single indivisible component exceeds `maxExportsPerShard`.
auto ShardDevDepsWindows(const std::vector<DevDepsCandidate>& candidates, const std::vector<bool>& inDll,
                         std::size_t maxExportsPerShard = k_DevDepsMaxExports) -> std::vector<std::vector<std::size_t>>;

namespace LinkInternal
{
auto IsMsvcPrivateComdatSymbol(std::string_view name) -> bool;
} // namespace LinkInternal

} // namespace Agni
