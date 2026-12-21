#include "driver/IdentityRecord.hpp"

#include "build_id.hpp"
#include "compiler_identity.hpp"

namespace Agni
{
const char k_CompilerBuildId[] = CRUX_BUILD_ID;
} // namespace Agni

// The installed tool and bootstrap carry this fixed read-only section.
// Readers inspect the bytes without loading the compiler or its libraries.
static_assert(Agni::valid_compiler_id(CRUX_BUILD_ID));
extern "C"
{
#ifdef _WIN32
#pragma section(".cruxid", read)
    // The Windows linker keeps this C symbol by its exact name.
    // NOLINTNEXTLINE(readability-identifier-naming)
    __declspec(allocate(".cruxid")) extern const char crux_compiler_identity[] = "CRUXID01" CRUX_BUILD_ID;
#elif defined(__linux__)
    __attribute__((used, retain, section(".cruxid"), no_sanitize("address")))
    // Keep the same externally visible C name as the Windows identity record.
    // NOLINTNEXTLINE(readability-identifier-naming)
    extern const char crux_compiler_identity[] = "CRUXID01" CRUX_BUILD_ID;
#endif
}
