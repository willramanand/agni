#ifndef AGNI_SRC_BORROW_PLACES_H_
#define AGNI_SRC_BORROW_PLACES_H_

#include <cstddef>
#include <vector>

#include "borrow/place_index.h"

namespace crux::borrow_internal {

using borrow_place::Root;
using borrow_place::RootHash;

struct Path {
  Root root;
  std::vector<size_t> fields;
  bool operator==(const Path&) const = default;
  bool operator<(const Path& other) const {
    return root != other.root ? root < other.root : fields < other.fields;
  }
};

// A returned reference can designate any subplace of its published input.
// Distinct symbolic origins may overlap. Relative fields of the same returned
// place retain their ordinary disjointness without guessing a field of the
// input. Origins count down from returned_projection; real field and variant
// indices are below 2^31 (a declaration lies in one source file, at most
// INT32_MAX - 1 bytes), so the two ranges never meet. The span is a
// representation bound, checked where an origin is allocated.
inline constexpr size_t returned_projection = static_cast<size_t>(-3);
inline constexpr size_t returned_origin_span = size_t{1} << 62;
inline bool returned_origin(size_t field) {
  return field <= returned_projection &&
         field > returned_projection - returned_origin_span;
}
// DF.3c slice 4 (D124, K16c): the lower half of the returned origins are split
// origins, the result of a `from p.field` call through a reference on an
// exclusive loan the field holds. Every impl of such a contract returns a value
// that left the field through a move-out and split (K16b / K16d E0204 in
// verify_return), so results of different calls are disjoint by construction:
// two split origins at one position never overlap (each still overlaps the
// loaned place, its prefixes and every other origin, like any returned origin).
inline constexpr size_t split_origin_span = returned_origin_span >> 1;
inline constexpr size_t split_projection =
    returned_projection - split_origin_span;
inline bool split_origin(size_t field) {
  return returned_origin(field) && field <= split_projection;
}
// HX1.2 (D1000): the lowest split origin, never allocated to a call (the
// allocation cap stops one short). A use of a borrow-carrying value that may
// reach through its loans (`&t` / `&mut t`, `move t`, its destructor at scope
// end) accesses each carried loan's place below this origin: it overlaps the
// loan's place and a reborrow taken through a field (`&mut *t.f`, a child at
// the loan's place), but not the split items given out of the value (K16c,
// disjoint by construction, never reached through the value again).
inline constexpr size_t carried_use_origin =
    split_projection - (split_origin_span - 1);
// R4b b7 (D745): a `&R` parameter's carried loans (the loans its ref struct
// referent holds) root at {parameter, [carried_loans, field..]}: below 2^62
// origins, above every real field index.
inline constexpr size_t carried_loans = size_t{1} << 40;
// R5.6a (D838): a sealed fresh-loan call's result (`Arena.create`) roots at
// {input place, [fresh_origin + call origin, ..]}: disjoint from the input
// place itself and from every other fresh origin, so results of different calls
// never conflict and shared loans on the arena do not reach them. Reset / drop
// / move still conflict through the input's shared loan, which the result's
// permits keep live. The range [2^62, 2^63) lies above carried_loans and below
// the returned origins.
inline constexpr size_t fresh_origin = size_t{1} << 62;
inline bool fresh_field(size_t field) {
  return field >= fresh_origin && field < fresh_origin + returned_origin_span;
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
inline constexpr size_t pointee_origin = size_t{1} << 63;
inline bool pointee_field(size_t field) {
  return field >= pointee_origin && field < pointee_origin + (size_t{1} << 61);
}
// A field that names new storage outside every place below its prefix (fresh /
// pointee).
inline bool detached_field(size_t field) {
  return fresh_field(field) || pointee_field(field);
}

bool overlaps(const Path& a, const Path& b);

using Projection = std::vector<size_t>;
// The payload of an owning handle (`*p`, `p.f` through `own T`).
inline constexpr size_t owner_deref = static_cast<size_t>(-1);
inline constexpr size_t optional_payload = static_cast<size_t>(-2);
// Result-position summary marker (D105): a path {base.., every_result, k}
// stands for every result position of BorrowChecker::summary_types[k] below
// `base`.
inline constexpr size_t every_result = static_cast<size_t>(-4);
// E0902 when a result is matched or read through a reference with more than one
// possible referent: which obligation to clear is unknown (D148; `discharge`
// and place reads).
inline constexpr const char* unidentified_referent =
    "the result this reference designates could not be identified; match the "
    "owner or a "
    "reference with one target";
inline bool summary(const Projection& path) {
  return path.size() >= 2 && path[path.size() - 2] == every_result;
}

}  // namespace crux::borrow_internal

#endif  // AGNI_SRC_BORROW_PLACES_H_
