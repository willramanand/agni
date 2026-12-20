#include "source/Span.hpp"

#include <cstddef>
#include <type_traits>

static_assert(std::is_aggregate_v<Agni::Span>);
static_assert(std::is_trivially_copyable_v<Agni::Span>);
static_assert(std::is_same_v<decltype(Agni::Span::m_Start), std::size_t>);
static_assert(std::is_same_v<decltype(Agni::Span::end), std::size_t>);
static_assert(Agni::Span{}.m_Start == 0 && Agni::Span{}.end == 0);
static_assert(std::is_aggregate_v<Agni::Location>);
