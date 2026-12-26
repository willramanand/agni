#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"

namespace Agni
{

enum class CguKeyDeltaMode : uint8_t
{
    Off = 0,
    Verify = 1, // compute delta keys AND full CguKeys, fail if any 32-byte key differs
    Use = 2     // default: reuse verified unchanged CGU base keys
};

auto ResolveCguKeyDeltaMode() -> CguKeyDeltaMode;

struct CguKeyDeltaEntry
{
    Digest m_StructureDigest{};
    Digest m_BaseKey{};
};

struct CguKeyDeltaCache
{
    Digest m_ContextDigest{};
    std::vector<Digest> m_UnitInputDigests;
    std::vector<Digest> m_UnitProviderCtxDigests;
    std::vector<Digest> m_UnitSurfaceDigests;
    std::vector<CguKeyDeltaEntry> m_Entries;
};

struct CguKeyDeltaStats
{
    uint64_t m_TotalCgus = 0;
    uint64_t m_Recomputed = 0;
    uint64_t m_Reused = 0;
    bool m_CacheLoaded = false;
    bool m_ContextMatched = false;
    bool m_VerifyMismatch = false;
    size_t m_MismatchIndex = 0;
};

inline constexpr size_t k_CguKeyDeltaMaxBytes = size_t{16} << 20U; // 16 MiB

auto FormatCguKeyDelta(const Digest& secret, const CguKeyDeltaCache& cache) -> std::optional<std::string>;
auto ParseCguKeyDelta(const Digest& secret, std::string_view bytes, size_t maxBytes = k_CguKeyDeltaMaxBytes)
    -> std::optional<CguKeyDeltaCache>;
auto ReadCguKeyDelta(const Digest& secret, const std::filesystem::path& file,
                     size_t maxBytes = k_CguKeyDeltaMaxBytes) -> std::optional<CguKeyDeltaCache>;
auto WriteCguKeyDelta(const Digest& secret, const std::filesystem::path& file, const CguKeyDeltaCache& cache) -> bool;

} // namespace Agni
