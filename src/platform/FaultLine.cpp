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
#include <windows.h>  // IWYU pragma: keep
#else
#include <unistd.h>
#endif

namespace Agni {

namespace {
// Mirrors for ClearFaultLine, which runs in a crash handler (no lock, no
// allocation): the width on the terminal line now, and where the line is drawn
// (null / -1 = stderr). `faulted` stops every later draw once the crash report
// owns the terminal.
std::atomic<size_t> fault_width{0};
std::atomic<bool> faulted{false};
#ifdef _WIN32
std::atomic<HANDLE> fault_console{nullptr};
#else
std::atomic<int> fault_console{-1};
#endif

static_assert(std::atomic<std::size_t>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<FaultConsole>::is_always_lock_free);
}  // namespace

void SetFaultConsole(FaultConsole console) noexcept {
  fault_console.store(console);
}
void SetFaultLineWidth(std::size_t width) noexcept {
  fault_width.store(width, std::memory_order_relaxed);
}
bool FaultReported() noexcept {
  return faulted.load(std::memory_order_relaxed);
}
void ClearFaultLine() noexcept {
  faulted.store(true);
  auto width = fault_width.exchange(0);
  if (width == 0) {
    return;
  }
  static constexpr char kBlanks[] =
      "\r                                                               ";
  static constexpr std::size_t kChunk =
      sizeof kBlanks - 2;  // the blanks after the leading `\r`
#ifdef _WIN32
  auto* target = fault_console.load();
  if (target == nullptr) {
    target = GetStdHandle(STD_ERROR_HANDLE);
  }
  const auto put = [target](const char* data, std::size_t size) {
    DWORD written = 0;
    if (target != nullptr && target != INVALID_HANDLE_VALUE) {
      WriteFile(target, data, static_cast<DWORD>(size), &written, nullptr);
    }
  };
#else
  auto target = fault_console.load();
  if (target < 0) {
    target = 2;
  }
  const auto put = [target](const char* data, std::size_t size) {
    while (size > 0) {
      const auto wrote = ::write(target, data, size);
      if (wrote <= 0) {
        return;
      }
      data += wrote;
      size -= static_cast<std::size_t>(wrote);
    }
  };
#endif
  put(kBlanks, 1);
  while (width > 0) {
    const auto count = width < kChunk ? width : kChunk;
    put(kBlanks + 1, count);
    width -= count;
  }
  put(kBlanks, 1);
}

}  // namespace Agni
