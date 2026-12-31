#include "driver/IdentityRecord.hpp"

#include "build_id.hpp"
#include "CompilerIdentity.hpp"

namespace Agni
{
const char k_CompilerBuildId[] = AGNI_BUILD_ID;
auto BuildIdentityRecordTag() noexcept -> std::string_view
{
    return "agni-id-v2";
}
} // namespace Agni

// The installed tool and bootstrap carry this fixed read-only section.
// Readers inspect the bytes without loading the compiler or its libraries.
static_assert(Agni::ValidCompilerId(AGNI_BUILD_ID));
extern "C"
{
#ifdef _WIN32
#pragma section(".agniid", read)
    // The Windows linker keeps this C symbol by its exact name.
    // NOLINTNEXTLINE(readability-identifier-naming)
    __declspec(allocate(".agniid")) extern const char agni_compiler_identity[] = "AGNIID01" AGNI_BUILD_ID;
#elif defined(__linux__)
    __attribute__((used, retain, section(".agniid"), no_sanitize("address")))
    // Keep the same externally visible C name as the Windows identity record.
    // NOLINTNEXTLINE(readability-identifier-naming)
    extern const char agni_compiler_identity[] = "AGNIID01" AGNI_BUILD_ID;
#endif
}
