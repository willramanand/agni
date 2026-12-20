#pragma once

#include <cstddef>

#include "base/OriginWork.hpp"

namespace Agni
{

// Borrowed from the driver for one request. Submit totals on the caller
// thread. Parallel clones do not have access to the request counters.
struct InstanceCounters
{
    OriginWork* m_User = nullptr;
    OriginWork* m_Standard = nullptr;

    void RecordReplay(size_t userWork, size_t standardWork) const
    {
        if (m_User && userWork > 0)
        {
            m_User->m_InstancesRequested += userWork;
            m_User->m_InstancesCreated += userWork;
        }
        if (m_Standard && standardWork > 0)
        {
            m_Standard->m_InstancesRequested += standardWork;
            m_Standard->m_InstancesCreated += standardWork;
        }
    }
};

} // namespace Agni
