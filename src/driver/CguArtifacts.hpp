#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "base/Digest.hpp"

namespace Agni
{
// All columns use partition indices. Reuse validation fills hits. The joined
// workers supply the remaining digests, sizes and paths in scheduled order.
// Paths start in the shared store or staging and can change on publication.
struct CguArtifacts
{
    CguArtifacts(std::size_t count, bool crossUnitInline)
        : m_Digests(count), m_Sizes(count), m_Objects(count), m_Reused(count), m_StdReused(count),
          m_Callees(crossUnitInline ? count : 0)
    {
    }

    std::vector<Digest> m_Keys;
    std::vector<Digest> m_Digests;
    std::vector<std::uint64_t> m_Sizes;
    std::vector<std::filesystem::path> m_Objects;
    std::vector<bool> m_Reused;
    std::vector<bool> m_StdReused;
    std::vector<std::size_t> m_Misses;

    // Copy tracking exists only for per-module cross-unit inlining. An empty
    // callee list is distinct from an absent prediction.
    std::vector<Digest> m_BaseKeys;
    std::vector<std::optional<std::vector<std::string>>> m_Callees;
};
} // namespace Agni
