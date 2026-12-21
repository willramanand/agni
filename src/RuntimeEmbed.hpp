#pragma once
#include <string_view>

namespace Agni
{
// The panic runtime (runtime/panic.c) precompiled at compiler build time for the host target,
// one object per optimization level x resource tracing x ASan (CMakeLists.txt, crux_runtime);
// Linux hosts also embed TSan objects (D883; elsewhere `thread_sanitizer` gets the plain one).
// Returns the object's bytes, or an empty view when this compiler embeds no runtime for
// `llvm_triple` (cross targets, or a host without a native backend).
auto EmbeddedRuntime(std::string_view llvmTriple, bool optimized, bool traceResources, bool addressSanitizer = false,
                     bool threadSanitizer = false) -> std::string_view;
// True when this compiler embeds TSan-instrumented runtime objects (Linux hosts).
auto EmbeddedRuntimeHasTsan() -> bool;
// R1d step 2 (D45, D531): the 128-bit libcall helpers (vendored compiler-rt builtins,
// third_party/compiler-rt) as one archive for `llvm_triple`, linked into every program; members
// load only when referenced. Empty view when nothing is embedded for that triple.
auto EmbeddedInt128(std::string_view llvmTriple) -> std::string_view;
// The triple the embedded objects were built for; empty when there are none.
auto EmbeddedRuntimeTriple() -> std::string_view;
// H1.3b: runtime/debug/crux.natvis as shipped (the fixed views; D500).
auto EmbeddedNatvis() -> std::string_view;
} // namespace Agni
