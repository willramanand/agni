#include "link/DevIndex.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/Products.hpp"
#include "link/CacheFiles.hpp"
#include "link/CoffBytes.hpp"
#include "link/CoffInspection.hpp"
#include "link/DevDeps.hpp"
#include "link/DevPartition.hpp"
#include "link/LinkPlan.hpp"
#include "link/StdBundle.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
constexpr std::string_view k_DevDepsIdxHeader = "agni-dev-deps-idx-2\n";
constexpr std::size_t k_DevDepsDataBloomBytes = 16384;  // 131,072 bits
constexpr std::size_t k_DevDepsUndefBloomBytes = 16384; // 131,072 bits (Rules 3 & 4)
constexpr std::size_t k_DevDepsIdxPayloadBytes = 32U + k_DevDepsDataBloomBytes + k_DevDepsUndefBloomBytes;
constexpr std::size_t k_DevDepsIdxTotalBytes = k_DevDepsIdxHeader.size() + k_HashSize + k_DevDepsIdxPayloadBytes;

auto DevDepsIdxMac(const Digest& secret, std::string_view payload) -> Digest
{
    Hasher h(secret);
    h.Update("agni-dev-deps-idx-mac-2\n");
    h.Update(payload);
    return h.GetDigest();
}

void BloomAdd(char* bits, std::size_t numBytes, std::string_view sym)
{
    const Digest k_D = HashBytes(sym);
    const std::uint32_t k_Mask = static_cast<std::uint32_t>(numBytes * 8U - 1U);
    for (std::size_t k = 0; k < 5U; ++k)
    {
        const std::uint32_t k_W = LinkInternal::ReadLe32(k_D.data() + k * 4U) & k_Mask;
        const auto k_Byte = static_cast<unsigned int>(static_cast<std::uint8_t>(bits[k_W >> 3U])) | (1U << (k_W & 7U));
        bits[k_W >> 3U] = static_cast<char>(static_cast<std::uint8_t>(k_Byte));
    }
}

auto BloomMightContain(const char* bits, std::size_t numBytes, std::string_view sym) -> bool
{
    const Digest k_D = HashBytes(sym);
    const std::uint32_t k_Mask = static_cast<std::uint32_t>(numBytes * 8U - 1U);
    for (std::size_t k = 0; k < 5U; ++k)
    {
        const std::uint32_t k_W = LinkInternal::ReadLe32(k_D.data() + k * 4U) & k_Mask;
        if ((static_cast<unsigned int>(static_cast<std::uint8_t>(bits[k_W >> 3U])) & (1U << (k_W & 7U))) == 0U)
        {
            return false;
        }
    }
    return true;
}
} // namespace

auto TryDevDepsFastHitWindows(const Digest& secret, const DevDepsKeyInput& allCandidatesKey,
                              const std::vector<CoffSymbolSummary>& exeObjects, const Fs::path& cacheRoot,
                              StatIndex* statIndex) -> std::optional<DevDepsResult>
{
    if (cacheRoot.empty() || !SharedLinkAvailable())
    {
        return std::nullopt;
    }
    const std::size_t k_MinMembers = allCandidatesKey.m_HasDepPackages ? 1U : k_StdBundleMinObjects;
    if (allCandidatesKey.m_VendorMembers.empty() && allCandidatesKey.m_StdMembers.size() < k_MinMembers)
    {
        return std::nullopt;
    }
    if (!TryRequireNoLinks(cacheRoot, Fs::path("dev-deps"), "dev-deps cache directory"))
    {
        return std::nullopt;
    }
    const Fs::path k_DepsDir = cacheRoot / "dev-deps";
    const std::string k_Key32 = ToHex(DevDepsKey(secret, allCandidatesKey)).substr(0, 32);
    const std::string k_IdxName = "idx-" + k_Key32 + ".idx";
    if (!TryRequireNoLinks(k_DepsDir, Fs::path(k_IdxName), "dev-deps fast index"))
    {
        return std::nullopt;
    }
    const Fs::path k_IdxPath = k_DepsDir / k_IdxName;
    if (!QueryFileStat(k_IdxPath))
    {
        return std::nullopt;
    }
    const auto k_Read = ReadBounded(k_IdxPath, k_DevDepsIdxTotalBytes + 1U);
    if (k_Read.m_Status != BoundedRead::Status::Ok || k_Read.m_Text.size() != k_DevDepsIdxTotalBytes)
    {
        return std::nullopt;
    }
    const std::string_view k_Sv(k_Read.m_Text);
    if (!k_Sv.starts_with(k_DevDepsIdxHeader))
    {
        return std::nullopt;
    }
    Digest recordedMac{};
    std::memcpy(recordedMac.data(), k_Sv.data() + k_DevDepsIdxHeader.size(), k_HashSize);
    const std::string_view k_Payload = k_Sv.substr(k_DevDepsIdxHeader.size() + k_HashSize);
    if (!DigestEqual(recordedMac, DevDepsIdxMac(secret, k_Payload)))
    {
        return std::nullopt;
    }
    if (k_Payload.substr(0, 32) != k_Key32)
    {
        return std::nullopt;
    }
    const char* dataBloom = k_Payload.data() + 32U;
    const char* undefBloom = k_Payload.data() + 32U + k_DevDepsDataBloomBytes;
    // Zero-false-negative soundness check: if ANY EXE undef might collide with
    // DLL data or non-exportable code, or ANY EXE def might collide with DLL
    // undef, fall back to full scan.
    for (const auto& obj : exeObjects)
    {
        for (const auto& sym : obj.m_Undefined)
        {
            if (BloomMightContain(dataBloom, k_DevDepsDataBloomBytes, sym))
            {
                return std::nullopt;
            }
        }
        for (const auto& sym : obj.m_DefinedCode)
        {
            if (!LinkInternal::IsMsvcPrivateComdatSymbol(sym) &&
                BloomMightContain(undefBloom, k_DevDepsUndefBloomBytes, sym))
            {
                return std::nullopt;
            }
        }
        for (const auto& sym : obj.m_DefinedData)
        {
            if (!LinkInternal::IsMsvcPrivateComdatSymbol(sym) &&
                BloomMightContain(undefBloom, k_DevDepsUndefBloomBytes, sym))
            {
                return std::nullopt;
            }
        }
    }

    const std::string k_DllName = "dev-deps-" + k_Key32 + ".dll";
    const std::string k_LibName = "dev-deps-" + k_Key32 + ".lib";
    const std::string k_MetaName = k_Key32 + ".sha";
    if (!TryRequireNoLinks(k_DepsDir, Fs::path(k_DllName), "dev-deps shared library") ||
        !TryRequireNoLinks(k_DepsDir, Fs::path(k_LibName), "dev-deps import library") ||
        !TryRequireNoLinks(k_DepsDir, Fs::path(k_MetaName), "dev-deps metadata file"))
    {
        return std::nullopt;
    }
    const Fs::path k_DllPath = k_DepsDir / k_DllName;
    const Fs::path k_LibPath = k_DepsDir / k_LibName;
    const Fs::path k_MetaPath = k_DepsDir / k_MetaName;
    if (!QueryFileStat(k_MetaPath) || !QueryFileStat(k_DllPath) || !QueryFileStat(k_LibPath))
    {
        return std::nullopt;
    }
    const auto k_MetaRead = ReadBounded(k_MetaPath, k_DevDepsMaxMetaBytes);
    if (k_MetaRead.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    const auto k_Expected = ParseDevDepsMeta(secret, k_Key32, k_MetaRead.m_Text);
    if (!k_Expected || k_Expected->m_Implib.m_Size == 0)
    {
        return std::nullopt;
    }
    const auto k_VerifyFile = [&](const Fs::path& path, const FileDigest& exp)
    {
        return MatchesCachedProduct(secret, statIndex, path, k_DevDepsMaxBytes, exp);
    };
    if (!k_VerifyFile(k_DllPath, k_Expected->m_Dll) || !k_VerifyFile(k_LibPath, k_Expected->m_Implib))
    {
        return std::nullopt;
    }
    std::error_code touchEc;
    Fs::last_write_time(k_MetaPath, Fs::file_time_type::clock::now(), touchEc);
    return DevDepsResult{k_DllPath, k_LibPath, k_Expected->m_Dll, true, true, {}, k_DllPath.stem().string()};
}

void WriteDevDepsFastIndexWindows(const Digest& secret, const DevDepsKeyInput& allCandidatesKey,
                                  const std::vector<DevDepsCandidate>& candidates, const Fs::path& cacheRoot)
{
    if (cacheRoot.empty())
    {
        return;
    }
    if (!TryRequireNoLinks(cacheRoot, Fs::path("dev-deps"), "dev-deps cache directory"))
    {
        return;
    }
    const Fs::path k_DepsDir = cacheRoot / "dev-deps";
    const std::string k_Key32 = ToHex(DevDepsKey(secret, allCandidatesKey)).substr(0, 32);
    const std::string k_IdxName = "idx-" + k_Key32 + ".idx";
    if (!TryRequireNoLinks(k_DepsDir, Fs::path(k_IdxName), "dev-deps fast index"))
    {
        return;
    }

    std::string payload(k_DevDepsIdxPayloadBytes, '\0');
    std::memcpy(payload.data(), k_Key32.data(), 32U);
    char* dataBloom = payload.data() + 32U;
    char* undefBloom = payload.data() + 32U + k_DevDepsDataBloomBytes;
    for (const auto& c : candidates)
    {
        for (const auto& sym : c.m_Symbols.m_DefinedData)
        {
            BloomAdd(dataBloom, k_DevDepsDataBloomBytes, sym);
            // Rule 4: EXE defining any non-CRT symbol also defined in DLL must miss
            // fast path.
            if (!LinkInternal::IsMsvcPrivateComdatSymbol(sym))
            {
                BloomAdd(undefBloom, k_DevDepsUndefBloomBytes, sym);
            }
        }
        for (const auto& sym : c.m_Symbols.m_DefinedCode)
        {
            if (!IsExportableDevDepsSymbol(sym))
            {
                BloomAdd(dataBloom, k_DevDepsDataBloomBytes, sym);
            }
            // Rule 4: EXE defining any non-CRT code symbol also defined in DLL must
            // miss fast path.
            if (!LinkInternal::IsMsvcPrivateComdatSymbol(sym))
            {
                BloomAdd(undefBloom, k_DevDepsUndefBloomBytes, sym);
            }
        }
        for (const auto& sym : c.m_Symbols.m_Undefined)
        {
            if (!LinkInternal::IsMsvcPrivateComdatSymbol(sym))
            {
                BloomAdd(undefBloom, k_DevDepsUndefBloomBytes, sym);
            }
        }
    }
    const Digest k_Mac = DevDepsIdxMac(secret, payload);
    std::string bytes;
    bytes.reserve(k_DevDepsIdxTotalBytes);
    bytes.append(k_DevDepsIdxHeader);
    for (const std::uint8_t k_Byte : k_Mac)
    {
        bytes.push_back(static_cast<char>(k_Byte));
    }
    bytes.append(payload);

    const Fs::path k_Staged = k_DepsDir / ("." + k_IdxName + ".tmp-" + LinkInternal::BundleUniqueSuffix());
    // Best-effort fast-path index: failure only means next build runs exact COFF
    // scan.
    if (TryWriteWholeFile(k_Staged, bytes))
    {
        (void)LinkInternal::PublishBundleBestEffort(k_Staged, k_DepsDir / k_IdxName);
    }
}

} // namespace Agni
