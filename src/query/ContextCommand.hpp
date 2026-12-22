#pragma once

#include "query/QueryTypes.hpp"

namespace Agni::Query
{

[[nodiscard]]
auto RunContext(int argc, const char* const* argv, const CommandContext& ctx) -> int;

} // namespace Agni::Query
