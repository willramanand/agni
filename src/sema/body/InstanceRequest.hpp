#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni
{

// A speculative miss carries value data to the deterministic serial pass.
struct DeferredInstanceRequest
{
    enum class Kind : uint8_t
    {
        StructureInstance = 0,
        EnumerationInstance = 1,
        Tuple = 2,
        ResultShape = 3,
    };
    Kind m_Kind{};
    std::string m_CanonicalKey;
    std::string m_TemplateName;
    std::vector<Type> m_Args;
    Span m_UseSpan{};
};

} // namespace Agni
