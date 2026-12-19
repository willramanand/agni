#include "model/surface_hash.h"

#include <type_traits>

static_assert(std::is_aggregate_v<crux::SplitSurfaceHash>);

namespace {
constexpr crux::SplitSurfaceHash kHashes{{1}, {2}, {3}, {4}};
static_assert(kHashes.decl[0] == 1 && kHashes.layout[0] == 2 &&
              kHashes.borrow_export[0] == 3 && kHashes.inline_body[0] == 4);
}  // namespace
