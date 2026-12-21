#include "RuntimeEmbed.hpp"

namespace Agni
{
namespace
{
#include "natvis.inc"
#include "runtime_objects.inc"

#ifdef CRUX_RUNTIME_TRIPLE
template <size_t N>
auto Bytes(const unsigned char (&object)[N]) -> std::string_view
{
    return {reinterpret_cast<const char*>(object), N};
}
#endif
} // namespace

auto EmbeddedNatvis() -> std::string_view
{
    return {reinterpret_cast<const char*>(natvis_text), sizeof(natvis_text)};
}

auto EmbeddedRuntimeTriple() -> std::string_view
{
#ifdef CRUX_RUNTIME_TRIPLE
    return CRUX_RUNTIME_TRIPLE;
#else
    return {};
#endif
}

auto EmbeddedRuntimeHasTsan() -> bool
{
#ifdef CRUX_RUNTIME_HAS_TSAN
    return true;
#else
    return false;
#endif
}

auto EmbeddedInt128(std::string_view llvmTriple) -> std::string_view
{
#ifdef CRUX_RUNTIME_TRIPLE
    if (llvmTriple != CRUX_RUNTIME_TRIPLE)
    {
        return {};
    }
    return Bytes(runtime_int128);
#else
    (void)llvm_triple;
    return {};
#endif
}

auto EmbeddedRuntime(std::string_view llvmTriple, bool optimized, bool traceResources, bool addressSanitizer,
                     bool threadSanitizer) -> std::string_view
{
#ifdef CRUX_RUNTIME_TRIPLE
    if (llvmTriple != CRUX_RUNTIME_TRIPLE)
    {
        return {};
    }
#ifdef CRUX_RUNTIME_HAS_TSAN
    if (thread_sanitizer)
    {
        if (optimized)
        {
            return trace_resources ? bytes(runtime_o2_trace_tsan) : bytes(runtime_o2_tsan);
        }
        return trace_resources ? bytes(runtime_o0_trace_tsan) : bytes(runtime_o0_tsan);
    }
#else
    (void)threadSanitizer;
#endif
    if (addressSanitizer)
    {
        if (optimized)
        {
            return traceResources ? Bytes(runtime_o2_trace_asan) : Bytes(runtime_o2_asan);
        }
        return traceResources ? Bytes(runtime_o0_trace_asan) : Bytes(runtime_o0_asan);
    }
    if (optimized)
    {
        return traceResources ? Bytes(runtime_o2_trace) : Bytes(runtime_o2);
    }
    return traceResources ? Bytes(runtime_o0_trace) : Bytes(runtime_o0);
#else
    (void)llvm_triple;
    (void)optimized;
    (void)trace_resources;
    (void)address_sanitizer;
    (void)thread_sanitizer;
    return {};
#endif
}
} // namespace Agni
