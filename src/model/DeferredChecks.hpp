#pragma once

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Unit;
// A storage check on a resolved type that waits for the layouts of the
// instances being made (Program::deferred_storage).
struct DeferredStorageCheck
{
    Type m_Type;
    Span m_Span;
    Unit* m_Unit;
    bool m_AllowUninit = false;
};
// One successful bound check can have several provisional Copy arguments.
// Preserve their order and the original use, including for a generic alias.
struct DeferredCopyCheck
{
    Unit* m_Unit;
    Span m_Span;
    std::string m_Owner;
    std::vector<std::pair<std::string, Type>> m_Arguments;
};
struct DeferredBoundCheck
{
    Unit* m_Unit;
    Span m_Span;
    std::string m_Owner;
    const std::vector<GenericParam>* m_Generics = nullptr;
    std::vector<Type> m_Args;
    std::vector<size_t> m_ParamIndices;
};

} // namespace Agni
