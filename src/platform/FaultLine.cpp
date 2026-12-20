#include "platform/FaultLine.hpp"

#include <atomic>
#include <cstddef>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <unistd.h>
#endif

namespace Agni
{

namespace
{
// Mirrors for ClearFaultLine, which runs in a crash handler (no lock, no
// allocation): the width on the terminal line now, and where the line is drawn
// (null / -1 = stderr). `faulted` stops every later draw once the crash report
// owns the terminal.
auto FaultWidth() noexcept -> std::atomic<std::size_t>&
{
    static constinit std::atomic<std::size_t> width{0};
    return width;
}
auto Faulted() noexcept -> std::atomic<bool>&
{
    static constinit std::atomic<bool> faulted{false};
    return faulted;
}
auto FaultConsoleState() noexcept -> std::atomic<FaultConsole>&
{
#ifdef _WIN32
    static constinit std::atomic<FaultConsole> console{nullptr};
#else
    static constinit std::atomic<FaultConsole> console{-1};
#endif
    return console;
}

static_assert(std::atomic<std::size_t>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<FaultConsole>::is_always_lock_free);
} // namespace

void SetFaultConsole(FaultConsole console) noexcept
{
    FaultConsoleState().store(console);
}
void SetFaultLineWidth(std::size_t width) noexcept
{
    FaultWidth().store(width, std::memory_order_relaxed);
}
auto FaultReported() noexcept -> bool
{
    return Faulted().load(std::memory_order_relaxed);
}
void ClearFaultLine() noexcept
{
    Faulted().store(true);
    auto width = FaultWidth().exchange(0);
    if (width == 0)
    {
        return;
    }
    static constexpr char k_Blanks[] = "\r                                                               ";
    static constexpr std::size_t k_Chunk = sizeof k_Blanks - 2; // the blanks after the leading `\r`
#ifdef _WIN32
    auto* target = FaultConsoleState().load();
    if (target == nullptr)
    {
        target = GetStdHandle(STD_ERROR_HANDLE);
    }
    const auto k_Put = [target](const char* data, std::size_t size)
    {
        DWORD written = 0;
        if (target != nullptr && target != INVALID_HANDLE_VALUE)
        {
            WriteFile(target, data, static_cast<DWORD>(size), &written, nullptr);
        }
    };
#else
    auto target = FaultConsoleState().load();
    if (target < 0)
    {
        target = 2;
    }
    const auto k_Put = [target](const char* data, std::size_t size)
    {
        while (size > 0)
        {
            const auto k_Wrote = ::write(target, data, size);
            if (k_Wrote <= 0)
            {
                return;
            }
            data += k_Wrote;
            size -= static_cast<std::size_t>(k_Wrote);
        }
    };
#endif
    k_Put(k_Blanks, 1);
    while (width > 0)
    {
        const auto k_Count = width < k_Chunk ? width : k_Chunk;
        k_Put(k_Blanks + 1, k_Count);
        width -= k_Count;
    }
    k_Put(k_Blanks, 1);
}

} // namespace Agni
