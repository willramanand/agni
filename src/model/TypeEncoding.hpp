#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "model/Type.hpp"

namespace Agni {

struct Program;

// Stable type identity shared by effect recording and partition keys.
// An empty result means the type cannot be represented in the bounded format.
std::string encode_memo_type(const Program& program, const Type& type);

// Resolve a complete bounded identity against the current program. Unknown
// nominal types, missing arguments and trailing data invalidate replay.
std::optional<Type> DecodeMemoType(const Program& program,
                                   std::string_view encoded);

}  // namespace Agni
