#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "model/Type.hpp"

namespace Agni
{

struct Program;

// Stable type identity shared by effect recording and partition keys.
// An empty result means the type cannot be represented in the bounded format.
auto EncodeMemoType(const Program& program, const Type& type) -> std::string;

// Resolve a complete bounded identity against the current program. Unknown
// nominal types, missing arguments and trailing data invalidate replay.
auto DecodeMemoType(const Program& program, std::string_view encoded) -> std::optional<Type>;

} // namespace Agni
