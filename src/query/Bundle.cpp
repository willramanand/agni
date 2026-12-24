#include "query/Bundle.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__clang__) || defined(__GNUC__)
#include <cpuid.h>
#endif
#endif

#include "DiagnosticRender.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "protocol/Json.hpp"
#include "query/QueryTypes.hpp"

namespace Agni::Query
{
namespace
{

namespace Fs = std::filesystem;

constexpr size_t k_MaxStdIndexFileBytes = size_t{32} * 1024 * 1024;

auto NormalizeDir(const Fs::path& dir) -> Fs::path
{
    std::error_code ec;
    const Fs::path k_Canonical = Fs::canonical(dir, ec);
    return ec ? dir.lexically_normal() : k_Canonical;
}

auto HasBundleManifest(const Fs::path& dir) -> bool
{
    std::error_code ec;
    if (!Fs::is_directory(dir, ec) || ec)
    {
        return false;
    }
    ec.clear();
    return Fs::is_regular_file(dir / "bundle.json", ec) && !ec;
}

auto MakeQueryError(std::string_view code, std::string message) -> QueryError
{
    return QueryError{
        .m_Code = std::string(code),
        .m_Message = std::move(message),
        .m_CauseCode = std::nullopt,
        .m_Candidates = {},
        .m_NextArgv = {},
    };
}

auto LoadBundleManifest(Fs::path& outRoot, Protocol::Json& outManifest) -> std::optional<QueryError>
{
    const auto k_Root = LocateBundleDir();
    if (!k_Root.has_value())
    {
        return MakeQueryError("bundle_missing", "agent bundle not found; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    const Fs::path k_ManifestPath = *k_Root / "bundle.json";
    const BoundedRead k_ManifestRead = ReadBounded(k_ManifestPath, k_MaxBundleFileBytes);
    if (k_ManifestRead.m_Status == BoundedRead::Status::TooLarge)
    {
        return MakeQueryError("index_mismatch",
                              "agent bundle manifest exceeds size limit; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }
    if (k_ManifestRead.m_Status != BoundedRead::Status::Ok)
    {
        return MakeQueryError("bundle_missing",
                              "cannot read agent bundle manifest; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    auto parsedManifest = Protocol::TryParseJson(k_ManifestRead.m_Text);
    if (!parsedManifest.m_Value.has_value() || !parsedManifest.m_Value->IsObject())
    {
        return MakeQueryError("index_mismatch",
                              "invalid agent bundle manifest JSON; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    const std::string* const k_Version = parsedManifest.m_Value->StringAt("schema_version");
    if (k_Version == nullptr || *k_Version != k_QuerySchemaVersion)
    {
        return MakeQueryError("index_mismatch", "incompatible agent bundle schema_version; expected \"" +
                                                    std::string(k_QuerySchemaVersion) +
                                                    "\"; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    outRoot = *k_Root;
    outManifest = std::move(*parsedManifest.m_Value);
    return std::nullopt;
}

#if defined(__x86_64__) || defined(_M_X64)

auto CpuSupportsShaNi() noexcept -> bool
{
    static const bool k_Supported = []() noexcept -> bool
    {
        constexpr uint32_t k_Ssse3Bit = 1U << 9U;
        constexpr uint32_t k_Sse41Bit = 1U << 19U;
        constexpr uint32_t k_ShaBit = 1U << 29U;
#if defined(_MSC_VER)
        int cpuInfo[4] = {};
        __cpuid(cpuInfo, 0);
        if (cpuInfo[0] < 7)
        {
            return false;
        }
        __cpuid(cpuInfo, 1);
        const auto k_Leaf1Ecx = static_cast<uint32_t>(cpuInfo[2]);
        if ((k_Leaf1Ecx & k_Ssse3Bit) == 0U || (k_Leaf1Ecx & k_Sse41Bit) == 0U)
        {
            return false;
        }
        __cpuidex(cpuInfo, 7, 0);
        const auto k_Leaf7Ebx = static_cast<uint32_t>(cpuInfo[1]);
        return (k_Leaf7Ebx & k_ShaBit) != 0U;
#else
        unsigned int eax = 0;
        unsigned int ebx = 0;
        unsigned int ecx = 0;
        unsigned int edx = 0;
        if (__get_cpuid_max(0, nullptr) < 7)
        {
            return false;
        }
        if (__get_cpuid(1, &eax, &ebx, &ecx, &edx) == 0)
        {
            return false;
        }
        if ((ecx & k_Ssse3Bit) == 0U || (ecx & k_Sse41Bit) == 0U)
        {
            return false;
        }
        __cpuid_count(7, 0, eax, ebx, ecx, edx);
        return (ebx & k_ShaBit) != 0U;
#endif
    }();
    return k_Supported;
}

auto LoadVec128(const void* src) noexcept -> __m128i
{
    __m128i vec{};
    std::memcpy(&vec, src, sizeof(vec));
    return vec;
}

void StoreVec128(void* dst, __m128i vec) noexcept
{
    std::memcpy(dst, &vec, sizeof(vec));
}

#if defined(__clang__) || defined(__GNUC__)
__attribute__((target("sha,sse4.1,ssse3")))
#endif
auto Sha256HexShaNi(std::string_view data) -> std::string
{
    static constexpr std::array<uint32_t, 64> k_K = {
        0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
        0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
        0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
        0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
        0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
        0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
        0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
        0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

    alignas(16) std::array<uint32_t, 8> state = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                                                 0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};

    __m128i s0 = LoadVec128(state.data());
    __m128i s1 = LoadVec128(state.data() + 4);
    {
        const __m128i k_Tmp = _mm_shuffle_epi32(s0, 0xB1);
        s1 = _mm_shuffle_epi32(s1, 0x1B);
        s0 = _mm_alignr_epi8(k_Tmp, s1, 8);
        s1 = _mm_blend_epi16(s1, k_Tmp, 0xF0);
    }

    const __m128i k_ShufMask = _mm_set_epi64x(0x0c0d0e0f08090a0bULL, 0x0405060700010203ULL);

    std::array<uint8_t, 128> tail{};
    const char* const k_Ptr = data.data();
    const size_t k_Remaining = data.size();
    const size_t k_TotalBlocks = k_Remaining / 64;
    const size_t k_Rem = k_Remaining % 64;
    if (k_Rem > 0)
    {
        std::memcpy(tail.data(), k_Ptr + k_TotalBlocks * 64, k_Rem);
    }
    tail[k_Rem] = 0x80U;
    const size_t k_TailBlocks = (k_Rem < 56) ? 1U : 2U;
    const uint64_t k_TotalBits = static_cast<uint64_t>(data.size()) * 8U;
    const size_t k_LenOff = k_TailBlocks * 64 - 8;
    for (size_t i = 0; i < 8; ++i)
    {
        tail[k_LenOff + i] = static_cast<uint8_t>((k_TotalBits >> (56U - i * 8U)) & 0xFFU);
    }

#define AGNI_SHA256_ROUNDS4(w, kOff)                                                                                   \
    do                                                                                                                 \
    {                                                                                                                  \
        __m128i msg = _mm_add_epi32((w), LoadVec128(k_K.data() + (kOff)));                                             \
        s1 = _mm_sha256rnds2_epu32(s1, s0, msg);                                                                       \
        msg = _mm_shuffle_epi32(msg, 0x0E);                                                                            \
        s0 = _mm_sha256rnds2_epu32(s0, s1, msg);                                                                       \
    } while (false)

    const size_t k_AllBlocks = k_TotalBlocks + k_TailBlocks;
    for (size_t bi = 0; bi < k_AllBlocks; ++bi)
    {
        const void* const k_Block = (bi < k_TotalBlocks)
                                        ? static_cast<const void*>(k_Ptr + bi * 64)
                                        : static_cast<const void*>(tail.data() + (bi - k_TotalBlocks) * 64);
        const auto* const k_BlockBytes = static_cast<const char*>(k_Block);
        const __m128i k_AbefSave = s0;
        const __m128i k_CdghSave = s1;

        __m128i m0 = _mm_shuffle_epi8(LoadVec128(k_BlockBytes), k_ShufMask);
        __m128i m1 = _mm_shuffle_epi8(LoadVec128(k_BlockBytes + 16), k_ShufMask);
        __m128i m2 = _mm_shuffle_epi8(LoadVec128(k_BlockBytes + 32), k_ShufMask);
        __m128i m3 = _mm_shuffle_epi8(LoadVec128(k_BlockBytes + 48), k_ShufMask);

        AGNI_SHA256_ROUNDS4(m0, 0);
        AGNI_SHA256_ROUNDS4(m1, 4);
        m0 = _mm_sha256msg1_epu32(m0, m1);
        AGNI_SHA256_ROUNDS4(m2, 8);
        m1 = _mm_sha256msg1_epu32(m1, m2);
        AGNI_SHA256_ROUNDS4(m3, 12);

        m0 = _mm_sha256msg2_epu32(_mm_add_epi32(m0, _mm_alignr_epi8(m3, m2, 4)), m3);
        m2 = _mm_sha256msg1_epu32(m2, m3);
        AGNI_SHA256_ROUNDS4(m0, 16);

        m1 = _mm_sha256msg2_epu32(_mm_add_epi32(m1, _mm_alignr_epi8(m0, m3, 4)), m0);
        m3 = _mm_sha256msg1_epu32(m3, m0);
        AGNI_SHA256_ROUNDS4(m1, 20);

        m2 = _mm_sha256msg2_epu32(_mm_add_epi32(m2, _mm_alignr_epi8(m1, m0, 4)), m1);
        m0 = _mm_sha256msg1_epu32(m0, m1);
        AGNI_SHA256_ROUNDS4(m2, 24);

        m3 = _mm_sha256msg2_epu32(_mm_add_epi32(m3, _mm_alignr_epi8(m2, m1, 4)), m2);
        m1 = _mm_sha256msg1_epu32(m1, m2);
        AGNI_SHA256_ROUNDS4(m3, 28);

        m0 = _mm_sha256msg2_epu32(_mm_add_epi32(m0, _mm_alignr_epi8(m3, m2, 4)), m3);
        m2 = _mm_sha256msg1_epu32(m2, m3);
        AGNI_SHA256_ROUNDS4(m0, 32);

        m1 = _mm_sha256msg2_epu32(_mm_add_epi32(m1, _mm_alignr_epi8(m0, m3, 4)), m0);
        m3 = _mm_sha256msg1_epu32(m3, m0);
        AGNI_SHA256_ROUNDS4(m1, 36);

        m2 = _mm_sha256msg2_epu32(_mm_add_epi32(m2, _mm_alignr_epi8(m1, m0, 4)), m1);
        m0 = _mm_sha256msg1_epu32(m0, m1);
        AGNI_SHA256_ROUNDS4(m2, 40);

        m3 = _mm_sha256msg2_epu32(_mm_add_epi32(m3, _mm_alignr_epi8(m2, m1, 4)), m2);
        m1 = _mm_sha256msg1_epu32(m1, m2);
        AGNI_SHA256_ROUNDS4(m3, 44);

        m0 = _mm_sha256msg2_epu32(_mm_add_epi32(m0, _mm_alignr_epi8(m3, m2, 4)), m3);
        m2 = _mm_sha256msg1_epu32(m2, m3);
        AGNI_SHA256_ROUNDS4(m0, 48);

        m1 = _mm_sha256msg2_epu32(_mm_add_epi32(m1, _mm_alignr_epi8(m0, m3, 4)), m0);
        m3 = _mm_sha256msg1_epu32(m3, m0);
        AGNI_SHA256_ROUNDS4(m1, 52);

        m2 = _mm_sha256msg2_epu32(_mm_add_epi32(m2, _mm_alignr_epi8(m1, m0, 4)), m1);
        AGNI_SHA256_ROUNDS4(m2, 56);

        m3 = _mm_sha256msg2_epu32(_mm_add_epi32(m3, _mm_alignr_epi8(m2, m1, 4)), m2);
        AGNI_SHA256_ROUNDS4(m3, 60);

        s0 = _mm_add_epi32(s0, k_AbefSave);
        s1 = _mm_add_epi32(s1, k_CdghSave);
    }

#undef AGNI_SHA256_ROUNDS4

    {
        const __m128i k_Tmp = _mm_shuffle_epi32(s0, 0x1B);
        s1 = _mm_shuffle_epi32(s1, 0xB1);
        s0 = _mm_blend_epi16(k_Tmp, s1, 0xF0);
        s1 = _mm_alignr_epi8(s1, k_Tmp, 8);
    }
    StoreVec128(state.data(), s0);
    StoreVec128(state.data() + 4, s1);

    static constexpr char k_Hex[] = "0123456789abcdef";
    std::string out(64, '0');
    for (size_t i = 0; i < 8; ++i)
    {
        for (size_t j = 0; j < 4; ++j)
        {
            const uint8_t k_Byte = static_cast<uint8_t>((state[i] >> (24U - j * 8U)) & 0xFFU);
            out[(i * 4 + j) * 2] = k_Hex[k_Byte >> 4U];
            out[(i * 4 + j) * 2 + 1] = k_Hex[k_Byte & 0x0FU];
        }
    }
    return out;
}

auto Sha256HexFast(std::string_view data) -> std::string
{
    if (CpuSupportsShaNi())
    {
        return Sha256HexShaNi(data);
    }
    return Sha256Hex(data);
}

#else

auto Sha256HexFast(std::string_view data) -> std::string
{
    return Sha256Hex(data);
}

#endif

auto LoadVerifiedText(const Fs::path& root, const Protocol::Json& manifest, std::string_view fileName, size_t maxBytes,
                      std::string& outText) -> std::optional<QueryError>
{
    const Protocol::Json* const k_Files = manifest.Get("files");
    if (k_Files == nullptr || !k_Files->IsObject())
    {
        return MakeQueryError(
            "index_mismatch",
            "agent bundle manifest missing \"files\" object; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    const Protocol::Json* const k_Entry = k_Files->Get(fileName);
    const std::string* const k_ExpectedSha =
        k_Entry != nullptr && k_Entry->IsObject() ? k_Entry->StringAt("sha256") : nullptr;
    if (k_ExpectedSha == nullptr || k_ExpectedSha->empty())
    {
        return MakeQueryError("index_mismatch", "agent bundle manifest missing sha256 entry for " +
                                                    std::string(fileName) +
                                                    "; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    const Fs::path k_FilePath = root / Fs::path{fileName};
    BoundedRead read = ReadBounded(k_FilePath, maxBytes);
    if (read.m_Status == BoundedRead::Status::TooLarge)
    {
        return MakeQueryError("index_mismatch", "agent bundle file exceeds size limit: " + std::string(fileName) +
                                                    "; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }
    if (read.m_Status != BoundedRead::Status::Ok)
    {
        return MakeQueryError("bundle_missing", "missing or unreadable agent bundle file: " + std::string(fileName) +
                                                    "; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    const std::string k_ActualSha = Sha256HexFast(read.m_Text);
    if (k_ActualSha != *k_ExpectedSha)
    {
        return MakeQueryError("index_mismatch", "SHA-256 mismatch for agent bundle file " + std::string(fileName) +
                                                    "; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    outText = std::move(read.m_Text);
    return std::nullopt;
}

auto LoadVerifiedFile(const Fs::path& root, const Protocol::Json& manifest, std::string_view fileName, size_t maxBytes,
                      Protocol::Json& out) -> std::optional<QueryError>
{
    std::string text;
    if (auto err = LoadVerifiedText(root, manifest, fileName, maxBytes, text))
    {
        return err;
    }

    Protocol::JsonLimits limits{};
    if (maxBytes > k_MaxBundleFileBytes)
    {
        limits.m_MaxString = maxBytes;
        limits.m_MaxArray = 200000;
        limits.m_MaxNodes = 2000000;
    }

    auto parsed = Protocol::TryParseJson(text, limits);
    if (!parsed.m_Value.has_value())
    {
        return MakeQueryError("index_mismatch",
                              "invalid JSON in agent bundle file " + std::string(fileName) + ": " + parsed.m_Error);
    }

    out = std::move(*parsed.m_Value);
    return std::nullopt;
}

} // namespace

auto LocateBundleDir() -> std::optional<Fs::path>
{
    const auto k_EnvValue = TryEnvironmentValue("AGNI_AGENT_BUNDLE_DIR");
    if (!k_EnvValue)
    {
        return std::nullopt;
    }
    if (k_EnvValue->has_value() && !(*k_EnvValue)->empty())
    {
        const Fs::path k_Override{**k_EnvValue};
        if (HasBundleManifest(k_Override))
        {
            return NormalizeDir(k_Override);
        }
        // Do not fall back when AGNI_AGENT_BUNDLE_DIR is explicitly set.
        return std::nullopt;
    }

    const auto k_ExePath = TryExecutablePath();
    if (!k_ExePath)
    {
        return std::nullopt;
    }
    const Fs::path k_ExeDir = k_ExePath->parent_path();
    const std::array<Fs::path, 3> k_Candidates = {
        k_ExeDir / ".." / "share" / "agni" / "agents",
        k_ExeDir / ".." / "data" / "agents",
        k_ExeDir / ".." / ".." / "data" / "agents",
    };
    for (const auto& candidate : k_Candidates)
    {
        if (HasBundleManifest(candidate))
        {
            return NormalizeDir(candidate);
        }
    }
    return std::nullopt;
}

auto LoadAgentBundle(bool requireGuide, bool requireExamples, bool requireExplainLinks) -> BundleResult
{
    LoadedBundle bundle;
    if (auto err = LoadBundleManifest(bundle.m_Root, bundle.m_Manifest))
    {
        return BundleResult{.m_Bundle = std::nullopt, .m_Error = std::move(err)};
    }

    if (requireGuide)
    {
        if (auto err =
                LoadVerifiedFile(bundle.m_Root, bundle.m_Manifest, "guide.json", k_MaxBundleFileBytes, bundle.m_Guide))
        {
            return BundleResult{.m_Bundle = std::nullopt, .m_Error = std::move(err)};
        }
    }
    if (requireExamples)
    {
        if (auto err = LoadVerifiedFile(bundle.m_Root, bundle.m_Manifest, "examples.json", k_MaxBundleFileBytes,
                                        bundle.m_Examples))
        {
            return BundleResult{.m_Bundle = std::nullopt, .m_Error = std::move(err)};
        }
    }
    if (requireExplainLinks)
    {
        if (auto err = LoadVerifiedFile(bundle.m_Root, bundle.m_Manifest, "explain_links.json", k_MaxBundleFileBytes,
                                        bundle.m_ExplainLinks))
        {
            return BundleResult{.m_Bundle = std::nullopt, .m_Error = std::move(err)};
        }
    }

    return BundleResult{.m_Bundle = std::move(bundle), .m_Error = std::nullopt};
}

auto LoadAgentStdIndex(std::string_view targetName, bool loadCoverage) -> StdIndexBundleResult
{
    Fs::path root;
    Protocol::Json manifest;
    if (auto err = LoadBundleManifest(root, manifest))
    {
        return StdIndexBundleResult{
            .m_StdIndexText = std::nullopt,
            .m_StdCoverage = std::nullopt,
            .m_Error = std::move(err),
            .m_NotInManifest = false,
        };
    }

    const Protocol::Json* const k_Files = manifest.Get("files");
    if (k_Files == nullptr || !k_Files->IsObject())
    {
        return StdIndexBundleResult{
            .m_StdIndexText = std::nullopt,
            .m_StdCoverage = std::nullopt,
            .m_Error = MakeQueryError(
                "index_mismatch",
                "agent bundle manifest missing \"files\" object; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR"),
            .m_NotInManifest = false,
        };
    }

    std::string chosenIndexFile;
    if (!targetName.empty())
    {
        const std::string k_TargetIndexFile = "std-index-" + std::string(targetName) + ".json";
        if (k_Files->Get(k_TargetIndexFile) != nullptr)
        {
            chosenIndexFile = k_TargetIndexFile;
        }
    }
    if (chosenIndexFile.empty() && k_Files->Get("std-index.json") != nullptr)
    {
        chosenIndexFile = "std-index.json";
    }
    if (chosenIndexFile.empty())
    {
        return StdIndexBundleResult{
            .m_StdIndexText = std::nullopt,
            .m_StdCoverage = std::nullopt,
            .m_Error = std::nullopt,
            .m_NotInManifest = true,
        };
    }

    std::string stdIndexText;
    if (auto err = LoadVerifiedText(root, manifest, chosenIndexFile, k_MaxStdIndexFileBytes, stdIndexText))
    {
        return StdIndexBundleResult{
            .m_StdIndexText = std::nullopt,
            .m_StdCoverage = std::nullopt,
            .m_Error = std::move(err),
            .m_NotInManifest = false,
        };
    }

    std::optional<Protocol::Json> stdCoverage;
    if (loadCoverage && k_Files->Get("std-coverage.json") != nullptr)
    {
        Protocol::Json coverageJson;
        if (auto err = LoadVerifiedFile(root, manifest, "std-coverage.json", k_MaxStdIndexFileBytes, coverageJson))
        {
            return StdIndexBundleResult{
                .m_StdIndexText = std::nullopt,
                .m_StdCoverage = std::nullopt,
                .m_Error = std::move(err),
                .m_NotInManifest = false,
            };
        }
        stdCoverage = std::move(coverageJson);
    }

    return StdIndexBundleResult{
        .m_StdIndexText = std::move(stdIndexText),
        .m_StdCoverage = std::move(stdCoverage),
        .m_Error = std::nullopt,
        .m_NotInManifest = false,
    };
}

} // namespace Agni::Query
