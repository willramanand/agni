#pragma once

#include <cstdint>
#include <string_view>

#include "base/Digest.hpp"

namespace Agni
{

// L4.4 (D3.3, docs/architecture/l4-3-l4-4-l4-9-incremental.md): 4-part split
// surface hash
// (`decl`, `layout`, `borrow_export`, `inline`) and per-dependency consumed
// bitmask + replacement sensitivity so importers invalidate only when a
// consumed facet or replace bit changes.
enum class SurfaceFacet : uint8_t
{
    None = 0,
    Decl = 1u << 0,
    Layout = 1u << 1,
    BorrowExport = 1u << 2,
    Inline = 1u << 3,
    All = Decl | Layout | BorrowExport | Inline,
};
constexpr auto SurfaceFacetMask(SurfaceFacet f) -> uint8_t
{
    return static_cast<uint8_t>(f);
}
constexpr auto ValidSurfaceMask(uint8_t mask) -> bool
{
    return mask != 0 && (mask & ~SurfaceFacetMask(SurfaceFacet::All)) == 0;
}

// The four interface facets of one unit, in serialized order.
struct SplitSurfaceHash
{
    Digest m_Decl{};
    Digest m_Layout{};
    Digest m_BorrowExport{};
    Digest m_InlineBody{};
    auto operator==(const SplitSurfaceHash&) const -> bool = default;
};

struct SurfaceDependency
{
    Digest m_UnitKey{};
    uint8_t m_ConsumedMask = 0; // non-zero subset of SurfaceFacet::All (1..15)
    bool m_ReplaceBit = false;  // preserves Function::replacement_calls
                                // sensitivity on borrow edits
    SplitSurfaceHash m_Surface{};
    auto operator==(const SurfaceDependency&) const -> bool = default;
};

auto ComputeSplitSurfaceHash(std::string_view declText, std::string_view layoutText, std::string_view borrowText,
                             std::string_view inlineText) -> SplitSurfaceHash;

} // namespace Agni
