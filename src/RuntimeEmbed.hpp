#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni
{
inline constexpr uint32_t k_ExpectedRuntimeAbi = 1;

enum class RuntimeProviderError
{
    TargetMismatch,
    VariantMissing,
    InvalidVariant,
    AbiMismatch,
    FileMissing,
    FileReadFailed,
    DigestMismatch,
    DuplicateRuntime,
};

struct RuntimeError
{
    RuntimeProviderError m_Code = RuntimeProviderError::VariantMissing;
    std::string m_Message;
};

struct RuntimeVariantKey
{
    bool m_Optimized = false;
    bool m_TraceResources = false;
    bool m_AddressSanitizer = false;
    bool m_ThreadSanitizer = false;

    [[nodiscard]]
    auto VariantName() const -> std::string;
};

struct RuntimeArtifactRef
{
    std::filesystem::path m_Path;
    std::string m_Sha256;
    uint32_t m_RuntimeAbi = 0;
};

struct ExternalRuntimeBundle
{
    std::string m_TargetTriple;
    uint32_t m_RuntimeAbi = 0;
    std::vector<std::pair<std::string, RuntimeArtifactRef>> m_Variants;
    RuntimeArtifactRef m_Builtins;
};

struct ResolvedRuntime
{
    std::string m_TargetTriple;
    std::string m_VariantName;
    bool m_IsEmbedded = false;
    std::string_view m_RuntimeBytes;
    std::string_view m_BuiltinsBytes;
    std::filesystem::path m_RuntimePath;
    std::filesystem::path m_BuiltinsPath;
    std::string m_RuntimeSha256;
    std::string m_BuiltinsSha256;
    uint32_t m_RuntimeAbi = 0;
};

// The panic runtime (runtime/panic.c) precompiled at compiler build time for the host target,
// one object per optimization level x resource tracing x ASan (CMakeLists.txt, agni_runtime);
// Linux hosts also embed TSan objects (D883). Returns the object's bytes, or an empty view when
// this compiler embeds no runtime for `llvmTriple` or the requested instrumentation variant is
// unavailable (never falls back to an uninstrumented object).
auto EmbeddedRuntime(std::string_view llvmTriple, bool optimized, bool traceResources, bool addressSanitizer = false,
                     bool threadSanitizer = false) -> std::string_view;
// True when this compiler embeds ASan-instrumented runtime objects.
auto EmbeddedRuntimeHasAsan() -> bool;
// True when this compiler embeds TSan-instrumented runtime objects (Linux hosts).
auto EmbeddedRuntimeHasTsan() -> bool;
// R1d step 2 (D45, D531): the 128-bit libcall helpers (vendored compiler-rt builtins,
// third_party/compiler-rt) as one archive for `llvmTriple`, linked into every program; members
// load only when referenced. Empty view when nothing is embedded for that triple.
auto EmbeddedInt128(std::string_view llvmTriple) -> std::string_view;
// The triple the embedded objects were built for; empty when there are none.
auto EmbeddedRuntimeTriple() -> std::string_view;
// H1.3b: runtime/debug/agni.natvis as shipped (the fixed views; D500).
auto EmbeddedNatvis() -> std::string_view;

// Lowercase 64-character SHA-256 hex digest for runtime/SDK artifact verification.
auto RuntimeSha256Hex(std::string_view data) -> std::string;

// Verifies an external runtime/builtins file exists, matches `expectedRuntimeAbi`, and matches
// its pinned SHA-256 digest. Returns the verified lowercase hex digest.
auto VerifyRuntimeFile(const RuntimeArtifactRef& ref, uint32_t expectedRuntimeAbi = k_ExpectedRuntimeAbi)
    -> std::expected<std::string, RuntimeError>;

// Target-keyed embedded runtime resolution with strict variant and ABI checks.
auto ResolveEmbeddedRuntime(std::string_view llvmTriple, const RuntimeVariantKey& variant)
    -> std::expected<ResolvedRuntime, RuntimeError>;

// Target-keyed external SDK runtime resolution: checks target triple, runtime ABI, duplicate
// variant/file entries, exact variant presence (no uninstrumented fallback), and SHA-256 digests.
auto ResolveExternalRuntime(const ExternalRuntimeBundle& bundle, std::string_view llvmTriple,
                            const RuntimeVariantKey& variant, uint32_t expectedRuntimeAbi = k_ExpectedRuntimeAbi)
    -> std::expected<ResolvedRuntime, RuntimeError>;

// Unified target-keyed provider: selects the external SDK bundle when supplied (never silently
// falling back to embedded host objects on mismatch), otherwise the embedded host runtime.
auto ResolveRuntimeForTarget(std::string_view llvmTriple, const RuntimeVariantKey& variant,
                             const ExternalRuntimeBundle* externalSdk = nullptr,
                             uint32_t expectedRuntimeAbi = k_ExpectedRuntimeAbi)
    -> std::expected<ResolvedRuntime, RuntimeError>;
} // namespace Agni
