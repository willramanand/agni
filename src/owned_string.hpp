#pragma once

#include "crux.hpp"

namespace crux {

// Owned String is a nominal standard-library type. StringView has a separate
// language role. Inspect the resolved type so source-level aliases work too.
inline bool is_owned_string_type(const Type& type) {
    return type.form == Type::Named && type.name == "std.string.String";
}

} // namespace crux
