#pragma once

#include "query/QueryTypes.hpp"

namespace Agni::Query
{

auto RunExplainCommand(int argc, const char* const* argv, const CommandContext& ctx) -> int;

} // namespace Agni::Query
