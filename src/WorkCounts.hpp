// L4.1. Count work only when the caller requested timings. The scope follows a request,
// never the lifetime of a program retained by the daemon.
#pragma once

#include "base/OriginWork.hpp"

#include <utility>

namespace Agni
{
struct BuildWork
{
    OriginWork m_User, m_Standard;
    auto ForUnit(bool shippedStd) -> OriginWork&
    {
        return shippedStd ? m_Standard : m_User;
    }
};

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- thread-local active work counters.
inline thread_local BuildWork* g_ActiveWork = nullptr;
class WorkScope
{
    BuildWork* m_Previous;

public:
    explicit WorkScope(BuildWork* work) : m_Previous(std::exchange(g_ActiveWork, work))
    {
    }
    WorkScope(const WorkScope&) = delete;
    auto operator=(const WorkScope&) -> WorkScope& = delete;
    ~WorkScope()
    {
        g_ActiveWork = m_Previous;
    }
};
} // namespace Agni
