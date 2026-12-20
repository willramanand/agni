#include "borrow/places.h"

#include <algorithm>
#include <cstddef>


namespace crux::borrow_internal {

bool overlaps(const Path& a, const Path& b) {
    if (a.root != b.root) {
        return false;
    }
    const size_t common = std::min(a.fields.size(), b.fields.size());
    // A fresh place lies outside the place it was created from (and every place there), as
    // does an anchor's pointee (CX-688).
    if (a.fields.size() != b.fields.size() &&
        detached_field((a.fields.size() > b.fields.size() ? a.fields : b.fields)[common])) {
        return false;
    }
    for (size_t i = 0; i < common; ++i) {
        // R4-5 slice 3 (D1033): a fresh place is new memory, outside what any returned origin
        // of the same input designates (`g.pass(arena.create(..))` with `g` holding a
        // `from arena` loan). Reset / move of the input still overlaps both (a prefix).
        if (a.fields[i] != b.fields[i] &&
            (detached_field(a.fields[i]) || detached_field(b.fields[i]))) {
            return false;
        }
        if (returned_origin(a.fields[i]) || returned_origin(b.fields[i])) {
            if (a.fields[i] != b.fields[i]) {
                return !split_origin(a.fields[i]) || !split_origin(b.fields[i]);
            }
            continue;
        }
        if (a.fields[i] != b.fields[i]) {
            return false;
        }
    }
    return true;
}

} // namespace crux::borrow_internal
