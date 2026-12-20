#ifndef AGNI_SRC_FFI_BIND_C_WATCHDOG_HPP_
#define AGNI_SRC_FFI_BIND_C_WATCHDOG_HPP_

#include <condition_variable>
#include <mutex>
#include <thread>

namespace Agni::BindC
{

// R6a.9e slice 3 (D794): libclang has no cancellation and some hostile headers
// never finish parsing (tests/fuzz/bind_c/include_file_macro.h hangs clang
// itself). Past the budget the process exits 1 with a named error; nothing has
// been written yet (outputs are written after the watched section ends).
class Watchdog
{
public:
    explicit Watchdog(unsigned seconds);
    Watchdog(const Watchdog&) = delete;
    auto operator=(const Watchdog&) -> Watchdog& = delete;
    ~Watchdog();

private:
    std::mutex m_Mutex;
    std::condition_variable m_Condition;
    std::thread m_Thread;
    bool m_Done = false;
};

} // namespace Agni::BindC

#endif // AGNI_SRC_FFI_BIND_C_WATCHDOG_HPP_
