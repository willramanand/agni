#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"

namespace Agni
{

// A discovered re-export route can outlive a load, including a load without a
// snapshot. Preserve every bypassed source observation in walk order.
inline constexpr size_t k_ModuleExportHopLimit = 32;

struct ModuleExportHop
{
    std::string m_ModuleName;
    std::string m_RelPath; // forward-slash path relative to `std_root`
    Digest m_SourceBlake3{};
    FileStatMeta m_Stat{};
    uint32_t m_SourceSize = 0;
    int64_t m_StoredAtNs = 0;
};

struct ModuleExportRoute
{
    std::string m_FromModule;
    std::string m_SymbolName;
    std::string m_TargetModule;
    std::string m_TargetSymbol;
    std::vector<ModuleExportHop> m_Hops;
};

} // namespace Agni
