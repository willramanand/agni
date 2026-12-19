#include "source/span.h"

#include <cstddef>
#include <type_traits>

static_assert(std::is_aggregate_v<crux::Span>);
static_assert(std::is_trivially_copyable_v<crux::Span>);
static_assert(std::is_same_v<decltype(crux::Span::start), std::size_t>);
static_assert(std::is_same_v<decltype(crux::Span::end), std::size_t>);
static_assert(crux::Span{}.start == 0 && crux::Span{}.end == 0);
static_assert(std::is_aggregate_v<crux::Location>);
