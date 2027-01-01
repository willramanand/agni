#pragma once

#include <cstddef>
#include <vector>

#include "borrow/PlaceIndex.hpp"

namespace Agni::BorrowInternal
{

using BorrowPlace::Root;
using BorrowPlace::RootHash;

struct Path
{
    Root m_Root;
    std::vector<size_t> m_Fields;
    auto operator==(const Path&) const -> bool = default;
    auto operator<(const Path& other) const -> bool
    {
        return m_Root != other.m_Root ? m_Root < other.m_Root : m_Fields < other.m_Fields;
    }
};

// A returned reference can designate any subplace of its published input.
// Distinct symbolic origins may overlap. Relative fields of the same returned
// place retain their ordinary disjointness without guessing a field of the
// input. Origins count down from returned_projection; real field and variant
// indices are below 2^31 (a declaration lies in one source file, at most
// INT32_MAX - 1 bytes), so the two ranges never meet. The span is a
// representation bound, checked where an origin is allocated.
inline constexpr size_t k_ReturnedProjection = static_cast<size_t>(-3);
inline constexpr size_t k_ReturnedOriginSpan = size_t{1} << 62u;
inline constexpr auto ReturnedOrigin(size_t field) -> bool
{
    return field <= k_ReturnedProjection && field > k_ReturnedProjection - k_ReturnedOriginSpan;
}
// DF.3c slice 4 (D124, K16c): the lower half of the returned origins are split
// origins, the result of a `from p.field` call through a reference on an
// exclusive loan the field holds. Every impl of such a contract returns a value
// that left the field through a move-out and split (K16b / K16d E0204 in
// verify_return), so results of different calls are disjoint by construction:
// two split origins at one position never overlap (each still overlaps the
// loaned place, its prefixes and every other origin, like any returned origin).
inline constexpr size_t k_SplitOriginSpan = k_ReturnedOriginSpan >> 1u;
inline constexpr size_t k_SplitProjection = k_ReturnedProjection - k_SplitOriginSpan;
inline constexpr auto SplitOrigin(size_t field) -> bool
{
    return ReturnedOrigin(field) && field <= k_SplitProjection;
}
// HX1.2 (D1000): the lowest split origin, never allocated to a call (the
// allocation cap stops one short). A use of a borrow-carrying value that may
// reach through its loans (`&t` / `&mut t`, `move t`, its destructor at scope
// end) accesses each carried loan's place below this origin: it overlaps the
// loan's place and a reborrow taken through a field (`&mut *t.f`, a child at
// the loan's place), but not the split items given out of the value (K16c,
// disjoint by construction, never reached through the value again).
inline constexpr size_t k_CarriedUseOrigin = k_SplitProjection - (k_SplitOriginSpan - 1);
// R4b b7 (D745): a `&R` parameter's carried loans (the loans its ref struct
// referent holds) root at {parameter, [carried_loans, field..]}: below 2^62
// origins, above every real field index.
inline constexpr size_t k_CarriedLoans = size_t{1} << 40u;
// R5.6a (D838): a sealed fresh-loan call's result (`Arena.create`) roots at
// {input place, [fresh_origin + call origin, ..]}: disjoint from the input
// place itself and from every other fresh origin, so results of different calls
// never conflict and shared loans on the arena do not reach them. Reset / drop
// / move still conflict through the input's shared loan, which the result's
// permits keep live. The range [2^62, 2^63) lies above carried_loans and below
// the returned origins.
inline constexpr size_t k_FreshOrigin = size_t{1} << 62u;
inline constexpr auto FreshField(size_t field) -> bool
{
    return field >= k_FreshOrigin && field < k_FreshOrigin + k_ReturnedOriginSpan;
}
// CX-688: the pointee of a raw-pointer anchor loan (`&*p` / `&mut *p`, D662)
// roots at {pointer place, [pointee_origin + anchor loan id]}: a place of its
// own below the shared anchor, disjoint from the pointer place itself and from
// every other anchor's pointee (two raw derefs of one pointer are the unsafe
// block's contract). Reborrows of one anchored reference meet there and exclude
// each other; writes / moves of the pointer still conflict through the anchor
// loan, which the reborrows' permits keep live. Loan ids are ints, so the range
// [2^63, 2^63 + 2^61) lies above the fresh origins and below the returned
// origins.
inline constexpr size_t k_PointeeOrigin = size_t{1} << 63u;
inline constexpr auto PointeeField(size_t field) -> bool
{
    return field >= k_PointeeOrigin && field < k_PointeeOrigin + (size_t{1} << 61u);
}
// A field that names new storage outside every place below its prefix (fresh /
// pointee).
inline constexpr auto DetachedField(size_t field) -> bool
{
    return FreshField(field) || PointeeField(field);
}

auto Overlaps(const Path& a, const Path& b) -> bool;

using Projection = std::vector<size_t>;
// The payload of an owning handle (`*p`, `p.f` through `own T`).
inline constexpr size_t k_OwnerDeref = static_cast<size_t>(-1);
inline constexpr size_t k_OptionalPayload = static_cast<size_t>(-2);
// Result-position summary marker (D105): a path {base.., every_result, k}
// stands for every result position of BorrowChecker::summary_types[k] below
// `base`. Placed immediately below the returned-origin range so it never
// collides numerically with an allocated returned origin.
inline constexpr size_t k_EveryResult = k_ReturnedProjection - k_ReturnedOriginSpan;
static_assert(!ReturnedOrigin(k_EveryResult) && !DetachedField(k_EveryResult) && k_EveryResult != k_CarriedLoans &&
              k_EveryResult != k_OptionalPayload && k_EveryResult != k_OwnerDeref);
// E0902 when a result is matched or read through a reference with more than one
// possible referent: which obligation to clear is unknown (D148; `discharge`
// and place reads).
inline constexpr const char* k_UnidentifiedReferent =
    "the result this reference designates could not be identified; match the "
    "owner or a "
    "reference with one target";
inline auto Summary(const Projection& path) -> bool
{
    return path.size() >= 2 && path[path.size() - 2] == k_EveryResult;
}

} // namespace Agni::BorrowInternal
