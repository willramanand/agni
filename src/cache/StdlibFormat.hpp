#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"

namespace Agni
{

constexpr size_t k_StdCacheMaxObjBytes = size_t{64} << 20U;    // 64 MiB per stdlib object
constexpr size_t k_StdCacheMaxMetaBytes = 512;                 // .sha integrity sidecar
constexpr size_t k_StdCacheMaxCalleesBytes = size_t{1} << 20U; // 1 MiB per O2 copy callees file

// Integrity metadata companion for a cached stdlib object (`<key>.sha`).
struct StdObjectMeta
{
    uint64_t m_Size = 0;
    Digest m_Blake3{};
};
auto FormatStdObjectMeta(const Digest& secret, const StdObjectMeta& meta) -> std::string;
auto ParseStdObjectMeta(const Digest& secret, std::string_view bytes) -> std::optional<StdObjectMeta>;

// Integrity-checked O2 `cross_unit_inline` callees record for a `shipped_std`
// CGU.
auto FormatStdCallees(const Digest& secret, const std::vector<std::string>& callees) -> std::string;
auto ParseStdCallees(const Digest& secret, std::string_view bytes, size_t maxBytes = k_StdCacheMaxCalleesBytes)
    -> std::optional<std::vector<std::string>>;

} // namespace Agni
