#ifndef AGNI_SRC_PLATFORM_FAULT_LINE_H_
#define AGNI_SRC_PLATFORM_FAULT_LINE_H_

#include <cstddef>

namespace Agni {

// The progress renderer publishes the current terminal and visible width.
// A fault claims the terminal and clears that line before writing its report.
// Neither operation touches the renderer or its mutex.
#ifdef _WIN32
using FaultConsole = void*;
#else
using FaultConsole = int;
#endif
void SetFaultConsole(FaultConsole console) noexcept;
void SetFaultLineWidth(std::size_t width) noexcept;
bool FaultReported() noexcept;
// Only lock-free atomics and direct system calls are safe in signal handlers.
void ClearFaultLine() noexcept;

}  // namespace Agni

#endif  // AGNI_SRC_PLATFORM_FAULT_LINE_H_
