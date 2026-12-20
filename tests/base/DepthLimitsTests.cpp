#include "base/DepthLimits.hpp"

#include <cstddef>
#include <cstdio>
#include <cstdlib>

#include "stack.hpp"

// Exercise the calling thread's own budget, including a lowered POSIX limit.
void CheckDepthLimits()
{
    const auto k_Budget = Agni::current_stack_budget();
    const auto k_Limits = Agni::GetDepthLimits();
    constexpr std::size_t k_Kibibyte = 1024;
    if (k_Limits.m_Nesting != k_Budget / (192 * k_Kibibyte) || k_Limits.m_Expression != k_Budget / (256 * k_Kibibyte) ||
        k_Limits.m_Type != k_Budget / (64 * k_Kibibyte) || k_Limits.m_Alias != k_Budget / (64 * k_Kibibyte) ||
        k_Limits.m_Aggregate != k_Budget / (16 * k_Kibibyte))
    {
        std::fputs("per-thread depth limits changed\n", stderr);
        std::exit(1);
    }
}
