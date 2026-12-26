#pragma once

#include "lowering/api/Options.hpp"

namespace Agni::Lowering
{

struct SafeOptConfig
{
    bool m_Bounds = false;
    bool m_Aggregate = false;
    bool m_Induction = false;
    bool m_Trace = false;
};

[[nodiscard]]
inline auto ResolveSafeOptConfig(const LoweringOptions& options) noexcept -> SafeOptConfig
{
    SafeOptConfig config;
    config.m_Bounds = options.m_OptBounds.value_or(options.m_Optimize);
    config.m_Aggregate = options.m_OptAggregate.value_or(options.m_Optimize);
    config.m_Induction = options.m_OptInduction.value_or(options.m_Optimize);
    config.m_Trace = options.m_OptTrace;
    return config;
}

} // namespace Agni::Lowering
