#include "RuntimeEmbed.hpp"

namespace Agni
{
namespace
{
#include "natvis.inc"
#include "runtime_objects.inc"

#ifdef AGNI_RUNTIME_TRIPLE
template <size_t N>
auto Bytes(const unsigned char (&object)[N]) -> std::string_view
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- embedded byte array to string_view.
    return {reinterpret_cast<const char*>(object), N};
}
#endif
} // namespace

auto EmbeddedNatvis() -> std::string_view
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- embedded byte array to string_view.
    return {reinterpret_cast<const char*>(natvis_text), sizeof(natvis_text)};
}

auto EmbeddedRuntimeTriple() -> std::string_view
{
#ifdef AGNI_RUNTIME_TRIPLE
    return AGNI_RUNTIME_TRIPLE;
#else
    return {};
#endif
}

auto EmbeddedRuntimeHasTsan() -> bool
{
#ifdef AGNI_RUNTIME_HAS_TSAN
    return true;
#else
    return false;
#endif
}

auto EmbeddedInt128(std::string_view llvmTriple) -> std::string_view
{
#ifdef AGNI_RUNTIME_TRIPLE
    if (llvmTriple != AGNI_RUNTIME_TRIPLE)
    {
        return {};
    }
    return Bytes(runtime_int128);
#else
    (void)llvmTriple;
    return {};
#endif
}

auto EmbeddedRuntime(std::string_view llvmTriple, bool optimized, bool traceResources, bool addressSanitizer,
                     bool threadSanitizer) -> std::string_view
{
#ifdef AGNI_RUNTIME_TRIPLE
    if (llvmTriple != AGNI_RUNTIME_TRIPLE)
    {
        return {};
    }
#ifdef AGNI_RUNTIME_HAS_TSAN
    if (threadSanitizer)
    {
        if (optimized)
        {
            return traceResources ? Bytes(runtime_o2_trace_tsan) : Bytes(runtime_o2_tsan);
        }
        return traceResources ? Bytes(runtime_o0_trace_tsan) : Bytes(runtime_o0_tsan);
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
    (void)llvmTriple;
    (void)optimized;
    (void)traceResources;
    (void)addressSanitizer;
    (void)threadSanitizer;
    return {};
#endif
}
} // namespace Agni
