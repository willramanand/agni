#pragma once

#include <string>

namespace Agni
{

// P1c 15 (D42): one filesystem fact the frontend's result depends on (import
// probes, negative lookups included; canonical paths), logged while loading and
// replayed by the no-op fast path.
struct InputProbe
{
    enum class Kind : char
    {
        Exists = 'e',
        Regular = 'r',
        Directory = 'd',
        Canonical = 'c',
        WeaklyCanonical = 'w',
        Equivalent = 'q', // path and other name the same file
        DirListing = 'l'  // sorted immediate entries + type tags digest of directory
    };
    Kind m_Kind = Kind::Exists;
    // Paths as UTF-8 bytes (ProbePathBytes); `other` only for Equivalent.
    std::string m_Path;
    std::string m_Other;
    // "1" / "0" for the predicates, the path's UTF-8 bytes for the canonical
    // kinds, "!" when the query failed.
    std::string m_Result;
    auto operator==(const InputProbe&) const -> bool = default;
};

} // namespace Agni
