#pragma once

#include "model/Type.hpp"

namespace Agni {

// Owned String is a nominal standard-library type. StringView has a separate
// language role. Inspect the resolved type so source-level aliases work too.
inline bool is_owned_string_type(const Type& type) {
    return type.m_Form == Type::Form::Named && type.m_Name == "std.string.String";
}

} // namespace Agni
