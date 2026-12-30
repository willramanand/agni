#pragma once

#include "lowering/api/Options.hpp"

namespace Agni::Lowering
{

struct SafeOptConfig
{
    bool m_Bounds = false;
    bool m_Aggregate = false;
    bool m_Induction = false;
    bool m_RangeProof = false;
    bool m_Attrs = false;
    bool m_Async = false;
    bool m_Trace = false;
};

[[nodiscard]]
inline auto ResolveSafeOptConfig(const LoweringOptions& options) noexcept -> SafeOptConfig
{
    SafeOptConfig config;
    config.m_Bounds = options.m_OptBounds.value_or(options.m_Optimize);
    config.m_Aggregate = options.m_OptAggregate.value_or(options.m_Optimize);
    config.m_Induction = options.m_OptInduction.value_or(options.m_Optimize);
    // I06: opt-in at O2+ via AGNI_INTERNAL_OPT_RANGE_PROOF=1; O0 always off.
    config.m_RangeProof = options.m_Optimize && options.m_OptRangeProof.value_or(false);
    config.m_Attrs = options.m_OptAttrs.value_or(options.m_Optimize);
    config.m_Async = options.m_OptAsync.value_or(options.m_Optimize);
    config.m_Trace = options.m_OptTrace;
    return config;
}

} // namespace Agni::Lowering
