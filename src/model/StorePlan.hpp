#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace Agni
{

// SA.12 (history.md#sa12-store-loans, D-C314): a `d: &mut T` parameter (`T` a
// `ref` type parameter) the callee may store any `T` it receives into, and the
// parameters that can deliver one. `Value` sources are `T` (their loans),
// `Referent` ones `&T` / `&mut T` (their referent's carried loans), `Other`
// ones mention `T` otherwise (no position map, D-C315). A dest whose referent
// only mentions `T` (`&mut T?`) is not `exact`: every source is `Other` for it.
struct StoreInto
{
    enum class Kind : uint8_t
    {
        Value,
        Referent,
        Other
    };
    struct Source
    {
        size_t m_Index = 0;
        Kind m_Kind = Kind::Value;
    };
    std::vector<Source> m_Sources;
    size_t m_Dest = 0;
    bool m_Exact = false;
    // R4-5 (D1018, D1023): the `Value` sources' loans may land anywhere in `*d`
    // (position unknown): `ArenaList.push` (sealed, `opaque`) or a container
    // store (`d: &mut R`, `R` a borrow-carrying type other than `T`, by-value
    // sources mentioning `T`). A local dest takes them at its root (`opaque`) or
    // at every borrow position of its referent (D1024).
    bool m_Whole = false;
    // R4-5 (D1018): the sealed `ArenaList.push`: the referent's fields are
    // private to its module, so the caller reaches stored values only through
    // `pop_front` (all list loans).
    bool m_Opaque = false;
};
using StorePlan = std::shared_ptr<const std::vector<StoreInto>>;

} // namespace Agni
