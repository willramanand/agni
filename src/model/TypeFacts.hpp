#pragma once

#include <cstddef>
#include <optional>

#include "language/Capabilities.hpp"
#include "model/StorageLayout.hpp"
#include "model/TypeName.hpp"

namespace Agni
{

// Trait-dependent facts of one distinct type (LookupTypeFacts), memoized
// per name identity; `name` keeps that identity alive.
struct TypeFacts
{
    TypeName m_Name;
    std::optional<StorageLayout> m_Layout;
    Caps m_Caps;
    bool m_ParameterFree = true;
    bool m_StorageValid = false;            // passed ValidateArrayStorage
    std::optional<size_t> m_NominalResults; // nominal result count
};

} // namespace Agni
