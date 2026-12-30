#include "RuntimeEmbed.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>

namespace Agni
{
namespace
{
#include "natvis.inc"
#include "runtime_objects.inc"

namespace Fs = std::filesystem;

#ifdef AGNI_RUNTIME_TRIPLE
template <size_t N>
auto Bytes(const unsigned char (&object)[N]) -> std::string_view
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- embedded byte array to string_view.
    return {reinterpret_cast<const char*>(object), N};
}
#endif

constexpr std::array<uint32_t, 64> k_Sha256K = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
};

struct Sha256State
{
    std::array<uint32_t, 8> m_H = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                                   0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
    std::array<uint8_t, 64> m_Block = {};
    size_t m_BlockLen = 0;
    uint64_t m_TotalBytes = 0;

    void ProcessBlock(const uint8_t* block)
    {
        std::array<uint32_t, 64> w = {};
        for (size_t i = 0; i < 16; ++i)
        {
            const size_t k_Off = i * 4;
            w[i] = (static_cast<uint32_t>(block[k_Off]) << 24U) | (static_cast<uint32_t>(block[k_Off + 1]) << 16U) |
                   (static_cast<uint32_t>(block[k_Off + 2]) << 8U) | static_cast<uint32_t>(block[k_Off + 3]);
        }
        for (size_t i = 16; i < 64; ++i)
        {
            const uint32_t k_S0 = std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ (w[i - 15] >> 3U);
            const uint32_t k_S1 = std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ (w[i - 2] >> 10U);
            w[i] = w[i - 16] + k_S0 + w[i - 7] + k_S1;
        }
        uint32_t a = m_H[0];
        uint32_t b = m_H[1];
        uint32_t c = m_H[2];
        uint32_t d = m_H[3];
        uint32_t e = m_H[4];
        uint32_t f = m_H[5];
        uint32_t g = m_H[6];
        uint32_t h = m_H[7];
        for (size_t i = 0; i < 64; ++i)
        {
            const uint32_t k_S1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
            const uint32_t k_Ch = (e & f) ^ (~e & g);
            const uint32_t k_Temp1 = h + k_S1 + k_Ch + k_Sha256K[i] + w[i];
            const uint32_t k_S0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
            const uint32_t k_Maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t k_Temp2 = k_S0 + k_Maj;
            h = g;
            g = f;
            f = e;
            e = d + k_Temp1;
            d = c;
            c = b;
            b = a;
            a = k_Temp1 + k_Temp2;
        }
        m_H[0] += a;
        m_H[1] += b;
        m_H[2] += c;
        m_H[3] += d;
        m_H[4] += e;
        m_H[5] += f;
        m_H[6] += g;
        m_H[7] += h;
    }

    void Update(const uint8_t* data, size_t size)
    {
        m_TotalBytes += size;
        size_t offset = 0;
        if (m_BlockLen > 0)
        {
            const size_t k_Need = 64 - m_BlockLen;
            const size_t k_Take = size < k_Need ? size : k_Need;
            for (size_t i = 0; i < k_Take; ++i)
            {
                m_Block[m_BlockLen + i] = data[i];
            }
            m_BlockLen += k_Take;
            offset += k_Take;
            if (m_BlockLen == 64)
            {
                ProcessBlock(m_Block.data());
                m_BlockLen = 0;
            }
        }
        while (size - offset >= 64)
        {
            ProcessBlock(data + offset);
            offset += 64;
        }
        while (offset < size)
        {
            m_Block[m_BlockLen++] = data[offset++];
        }
    }

    auto FinishHex() -> std::string
    {
        const uint64_t k_TotalBits = m_TotalBytes * 8U;
        m_Block[m_BlockLen++] = 0x80U;
        if (m_BlockLen > 56)
        {
            while (m_BlockLen < 64)
            {
                m_Block[m_BlockLen++] = 0;
            }
            ProcessBlock(m_Block.data());
            m_BlockLen = 0;
        }
        while (m_BlockLen < 56)
        {
            m_Block[m_BlockLen++] = 0;
        }
        for (size_t i = 0; i < 8; ++i)
        {
            m_Block[56 + i] = static_cast<uint8_t>((k_TotalBits >> (56U - i * 8U)) & 0xffU);
        }
        ProcessBlock(m_Block.data());

        static constexpr char k_HexDigits[] = "0123456789abcdef";
        std::string hex;
        hex.reserve(64);
        for (const uint32_t k_Word : m_H)
        {
            for (size_t i = 0; i < 4; ++i)
            {
                const uint8_t k_Byte = static_cast<uint8_t>((k_Word >> (24U - i * 8U)) & 0xffU);
                hex.push_back(k_HexDigits[k_Byte >> 4U]);
                hex.push_back(k_HexDigits[k_Byte & 0x0fU]);
            }
        }
        return hex;
    }
};

auto IsValidSha256Hex(std::string_view value) -> bool
{
    if (value.size() != 64)
    {
        return false;
    }
    for (const char k_Ch : value)
    {
        const bool k_Hex = (k_Ch >= '0' && k_Ch <= '9') || (k_Ch >= 'a' && k_Ch <= 'f');
        if (!k_Hex)
        {
            return false;
        }
    }
    return true;
}

auto MakeError(RuntimeProviderError code, std::string message) -> std::unexpected<RuntimeError>
{
    return std::unexpected(RuntimeError{code, std::move(message)});
}

auto SameNormalizedPath(const Fs::path& lhs, const Fs::path& rhs) -> bool
{
    std::error_code ecLhs;
    std::error_code ecRhs;
    const Fs::path k_NormLhs = Fs::weakly_canonical(lhs, ecLhs);
    const Fs::path k_NormRhs = Fs::weakly_canonical(rhs, ecRhs);
    if (!ecLhs && !ecRhs)
    {
        return k_NormLhs == k_NormRhs;
    }
    return lhs.lexically_normal() == rhs.lexically_normal();
}
} // namespace

auto RuntimeVariantKey::VariantName() const -> std::string
{
    if (m_AddressSanitizer && m_ThreadSanitizer)
    {
        return {};
    }
    std::string name = m_Optimized ? "O2" : "O0";
    if (m_TraceResources)
    {
        name += "_TRACE";
    }
    if (m_AddressSanitizer)
    {
        name += "_ASAN";
    }
    else if (m_ThreadSanitizer)
    {
        name += "_TSAN";
    }
    return name;
}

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

auto EmbeddedRuntimeHasAsan() -> bool
{
#ifdef AGNI_RUNTIME_TRIPLE
    return true;
#else
    return false;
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
    if (addressSanitizer && threadSanitizer)
    {
        return {};
    }
#ifdef AGNI_RUNTIME_TRIPLE
    if (llvmTriple != AGNI_RUNTIME_TRIPLE)
    {
        return {};
    }
    if (threadSanitizer)
    {
#ifdef AGNI_RUNTIME_HAS_TSAN
        if (optimized)
        {
            return traceResources ? Bytes(runtime_o2_trace_tsan) : Bytes(runtime_o2_tsan);
        }
        return traceResources ? Bytes(runtime_o0_trace_tsan) : Bytes(runtime_o0_tsan);
#else
        return {};
#endif
    }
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
    return {};
#endif
}

auto RuntimeSha256Hex(std::string_view data) -> std::string
{
    Sha256State state;
    if (!data.empty())
    {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- byte view for SHA-256.
        state.Update(reinterpret_cast<const uint8_t*>(data.data()), data.size());
    }
    return state.FinishHex();
}

auto VerifyRuntimeFile(const RuntimeArtifactRef& ref, uint32_t expectedRuntimeAbi)
    -> std::expected<std::string, RuntimeError>
{
    if (ref.m_RuntimeAbi != expectedRuntimeAbi)
    {
        return MakeError(RuntimeProviderError::AbiMismatch, "runtime ABI mismatch for '" + ref.m_Path.string() +
                                                                "': expected " + std::to_string(expectedRuntimeAbi) +
                                                                ", got " + std::to_string(ref.m_RuntimeAbi));
    }
    if (ref.m_Path.empty())
    {
        return MakeError(RuntimeProviderError::FileMissing, "runtime artifact path is empty");
    }
    if (!IsValidSha256Hex(ref.m_Sha256))
    {
        return MakeError(RuntimeProviderError::DigestMismatch,
                         "runtime artifact '" + ref.m_Path.string() + "' has invalid pinned SHA-256 digest");
    }
    std::error_code ec;
    const Fs::file_status k_Status = Fs::status(ref.m_Path, ec);
    if (ec || !Fs::exists(k_Status) || !Fs::is_regular_file(k_Status))
    {
        return MakeError(RuntimeProviderError::FileMissing,
                         "runtime artifact not found or not a regular file: '" + ref.m_Path.string() + "'");
    }
    std::ifstream input(ref.m_Path, std::ios::binary);
    if (!input)
    {
        return MakeError(RuntimeProviderError::FileReadFailed,
                         "cannot open runtime artifact: '" + ref.m_Path.string() + "'");
    }
    Sha256State state;
    std::array<char, 65536> buffer = {};
    while (input)
    {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize k_Got = input.gcount();
        if (k_Got > 0)
        {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- byte view for SHA-256.
            state.Update(reinterpret_cast<const uint8_t*>(buffer.data()), static_cast<size_t>(k_Got));
        }
    }
    if (input.bad())
    {
        return MakeError(RuntimeProviderError::FileReadFailed,
                         "error reading runtime artifact: '" + ref.m_Path.string() + "'");
    }
    std::string actual = state.FinishHex();
    if (actual != ref.m_Sha256)
    {
        return MakeError(RuntimeProviderError::DigestMismatch, "runtime artifact SHA-256 mismatch for '" +
                                                                   ref.m_Path.string() + "': expected " + ref.m_Sha256 +
                                                                   ", got " + actual);
    }
    return actual;
}

auto ResolveEmbeddedRuntime(std::string_view llvmTriple, const RuntimeVariantKey& variant)
    -> std::expected<ResolvedRuntime, RuntimeError>
{
    const std::string k_VariantName = variant.VariantName();
    if (k_VariantName.empty())
    {
        return MakeError(RuntimeProviderError::InvalidVariant,
                         "address and thread sanitizers cannot both be enabled for a runtime variant");
    }
    if (llvmTriple.empty() || EmbeddedRuntimeTriple() != llvmTriple)
    {
        return MakeError(RuntimeProviderError::TargetMismatch,
                         "no embedded runtime for target triple '" + std::string(llvmTriple) + "'");
    }
    if (variant.m_ThreadSanitizer && !EmbeddedRuntimeHasTsan())
    {
        return MakeError(RuntimeProviderError::VariantMissing, "TSan runtime variant '" + k_VariantName +
                                                                   "' is unavailable for '" + std::string(llvmTriple) +
                                                                   "'");
    }
    if (variant.m_AddressSanitizer && !EmbeddedRuntimeHasAsan())
    {
        return MakeError(RuntimeProviderError::VariantMissing, "ASan runtime variant '" + k_VariantName +
                                                                   "' is unavailable for '" + std::string(llvmTriple) +
                                                                   "'");
    }
    const std::string_view k_RuntimeBytes = EmbeddedRuntime(llvmTriple, variant.m_Optimized, variant.m_TraceResources,
                                                            variant.m_AddressSanitizer, variant.m_ThreadSanitizer);
    const std::string_view k_BuiltinsBytes = EmbeddedInt128(llvmTriple);
    if (k_RuntimeBytes.empty() || k_BuiltinsBytes.empty())
    {
        return MakeError(RuntimeProviderError::VariantMissing, "embedded runtime variant '" + k_VariantName +
                                                                   "' missing for '" + std::string(llvmTriple) + "'");
    }
    return ResolvedRuntime{
        std::string(llvmTriple),
        k_VariantName,
        true,
        k_RuntimeBytes,
        k_BuiltinsBytes,
        {},
        {},
        RuntimeSha256Hex(k_RuntimeBytes),
        RuntimeSha256Hex(k_BuiltinsBytes),
        k_ExpectedRuntimeAbi,
    };
}

auto ResolveExternalRuntime(const ExternalRuntimeBundle& bundle, std::string_view llvmTriple,
                            const RuntimeVariantKey& variant, uint32_t expectedRuntimeAbi)
    -> std::expected<ResolvedRuntime, RuntimeError>
{
    const std::string k_VariantName = variant.VariantName();
    if (k_VariantName.empty())
    {
        return MakeError(RuntimeProviderError::InvalidVariant,
                         "address and thread sanitizers cannot both be enabled for a runtime variant");
    }
    if (llvmTriple.empty() || bundle.m_TargetTriple != llvmTriple)
    {
        return MakeError(RuntimeProviderError::TargetMismatch, "external SDK runtime target mismatch: expected '" +
                                                                   std::string(llvmTriple) + "', got '" +
                                                                   bundle.m_TargetTriple + "'");
    }
    if (bundle.m_RuntimeAbi != expectedRuntimeAbi)
    {
        return MakeError(RuntimeProviderError::AbiMismatch,
                         "external SDK runtime ABI mismatch for '" + bundle.m_TargetTriple + "': expected " +
                             std::to_string(expectedRuntimeAbi) + ", got " + std::to_string(bundle.m_RuntimeAbi));
    }
    std::unordered_set<std::string_view> seenVariants;
    const RuntimeArtifactRef* selectedVariant = nullptr;
    for (const auto& [k_EntryName, k_EntryRef] : bundle.m_Variants)
    {
        if (!seenVariants.insert(k_EntryName).second)
        {
            return MakeError(RuntimeProviderError::DuplicateRuntime, "duplicate runtime variant '" + k_EntryName +
                                                                         "' in external SDK for '" +
                                                                         bundle.m_TargetTriple + "'");
        }
        if (k_EntryName == k_VariantName)
        {
            selectedVariant = &k_EntryRef;
        }
    }
    if (selectedVariant == nullptr)
    {
        return MakeError(RuntimeProviderError::VariantMissing, "external SDK for '" + bundle.m_TargetTriple +
                                                                   "' lacks runtime variant '" + k_VariantName + "'");
    }
    if (bundle.m_Builtins.m_Path.empty())
    {
        return MakeError(RuntimeProviderError::FileMissing,
                         "external SDK for '" + bundle.m_TargetTriple + "' lacks builtins archive path");
    }
    if (SameNormalizedPath(selectedVariant->m_Path, bundle.m_Builtins.m_Path))
    {
        return MakeError(RuntimeProviderError::DuplicateRuntime,
                         "external SDK runtime object and builtins archive refer to the same file: '" +
                             selectedVariant->m_Path.string() + "'");
    }
    const auto k_RuntimeDigest = VerifyRuntimeFile(*selectedVariant, expectedRuntimeAbi);
    if (!k_RuntimeDigest)
    {
        return std::unexpected(k_RuntimeDigest.error());
    }
    const auto k_BuiltinsDigest = VerifyRuntimeFile(bundle.m_Builtins, expectedRuntimeAbi);
    if (!k_BuiltinsDigest)
    {
        return std::unexpected(k_BuiltinsDigest.error());
    }
    return ResolvedRuntime{
        bundle.m_TargetTriple,
        k_VariantName,
        false,
        {},
        {},
        selectedVariant->m_Path,
        bundle.m_Builtins.m_Path,
        *k_RuntimeDigest,
        *k_BuiltinsDigest,
        bundle.m_RuntimeAbi,
    };
}

auto ResolveRuntimeForTarget(std::string_view llvmTriple, const RuntimeVariantKey& variant,
                             const ExternalRuntimeBundle* externalSdk, uint32_t expectedRuntimeAbi)
    -> std::expected<ResolvedRuntime, RuntimeError>
{
    if (externalSdk != nullptr)
    {
        return ResolveExternalRuntime(*externalSdk, llvmTriple, variant, expectedRuntimeAbi);
    }
    return ResolveEmbeddedRuntime(llvmTriple, variant);
}
} // namespace Agni
