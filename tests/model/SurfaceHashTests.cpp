#include "model/SurfaceHash.hpp"

#include <type_traits>

static_assert(std::is_aggregate_v<Agni::SplitSurfaceHash>);

namespace {
constexpr Agni::SplitSurfaceHash kHashes{{1}, {2}, {3}, {4}};
static_assert(kHashes.decl[0] == 1 && kHashes.layout[0] == 2 &&
              kHashes.borrow_export[0] == 3 && kHashes.inline_body[0] == 4);
}  // namespace
