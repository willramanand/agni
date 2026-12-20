#include "ffi/bind_c/Watchdog.hpp"

#include <chrono>
#include <cstdlib>
#include <iostream>

namespace Agni::BindC
{

Watchdog::Watchdog(unsigned seconds)
{
    m_Thread = std::thread(
        [this, seconds]
        {
            std::unique_lock lock(m_Mutex);
            if (!m_Condition.wait_for(lock, std::chrono::seconds(seconds),
                                      [this]
                                      {
                                          return m_Done;
                                      }))
            {
                std::cerr << "error: bind-c: libclang did not finish within " << seconds
                          << " s (--timeout); nothing written\n";
                std::cerr.flush();
                std::_Exit(1);
            }
        });
}

Watchdog::~Watchdog()
{
    {
        const std::lock_guard k_Lock(m_Mutex);
        m_Done = true;
    }
    m_Condition.notify_all();
    m_Thread.join();
}

} // namespace Agni::BindC
