#include "driver/InputPublication.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "base/Digest.hpp"
#include "cache/InputManifest.hpp"
#include "cache/Manifest.hpp"
#include "cache/Products.hpp"
#include "daemon/WarmProgram.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/CacheState.hpp"
#include "driver/Dependencies.hpp"
#include "driver/FileRequest.hpp"
#include "driver/WarmRecheck.hpp"
#include "link/VendorNotices.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "Noop.hpp"
#include "platform/Files.hpp"
#include "platform/VendorCatalog.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"

namespace Agni
{
namespace Fs = std::filesystem;
auto InputPublication::RecordVendorFiles(const std::vector<std::string>& vendorNeeded,
                                         std::vector<InputFile>& vendorFiles) const -> std::expected<bool, std::string>
{
    // H1.3a: debug / remap builds record one too (their level is a context
    // field).
    // D-C38 (D-C36 follow-up): a vendored build records the vendored install
    // files, the archives it linked and its notices file as inputs, so an
    // unchanged vendored build takes the no-op too; any of them unreadable -> no
    // manifest (CGU-hit path).
    bool vendorRecorded = true;
    if (m_CacheState.k_UseStore && !vendorNeeded.empty())
    {
        std::error_code sdkVendorEc;
        const std::optional<Fs::path> k_SdkVendor =
            (m_SdkRoot != nullptr && Fs::is_directory(*m_SdkRoot / "vendor", sdkVendorEc))
                ? std::optional<Fs::path>(*m_SdkRoot / "vendor")
                : std::nullopt;
        const auto k_VendorDirRes =
            k_SdkVendor ? std::expected<Fs::path, std::string>(*k_SdkVendor) : TryVendorRoot(m_FileRequest.m_Target);
        if (!k_VendorDirRes)
        {
            return std::unexpected(k_VendorDirRes.error());
        }
        const auto& vendorDir = *k_VendorDirRes;
        const auto k_Link = VendorLinkInputs(vendorNeeded, vendorDir, m_FileRequest.m_Target);
        vendorRecorded = k_Link.m_Error.empty();
        const auto k_IsVendorArchive = [&](const Fs::path& file)
        {
            return std::find(k_Link.m_Archives.begin(), k_Link.m_Archives.end(), file) != k_Link.m_Archives.end();
        };
        for (const auto& file : VendorNoopInputs(k_Link, vendorDir, m_FileRequest.m_Output))
        {
            const auto k_Limit = k_IsVendorArchive(file) ? k_ObjectSizeLimit : static_cast<uint64_t>(SourceSizeLimit());
            const auto k_Digest = m_CacheState.m_StatIndex.ProductDigestOf(file, k_Limit);
            if (!k_Digest || !vendorRecorded)
            {
                vendorRecorded = false;
                break;
            }
            m_Timings.m_Counters.m_BytesHashed += k_Digest->m_Size;
            vendorFiles.push_back({file.string(), k_Digest->m_Size, k_Digest->m_Digest});
        }
    }

    return vendorRecorded;
}
auto InputPublication::RecordSources(InputManifest& record, const WarmRecheck& warm) const -> std::vector<Digest>
{
    const size_t k_UnitCount = m_Program.m_Units.size();
    std::vector<Digest> sourceDigests(k_UnitCount);
    if (warm.m_Reused && warm.m_Cached && warm.m_Cached->m_Secret == m_CacheState.k_Secret &&
        warm.m_Cached->m_SourceDigests.size() == k_UnitCount)
    {
        sourceDigests = warm.m_Cached->m_SourceDigests;
        for (const size_t k_U : warm.m_DirtyUnits)
        {
            if (k_U < k_UnitCount)
            {
                sourceDigests[k_U] = ProductDigest(m_CacheState.k_Secret, m_Program.m_Units[k_U]->m_Source->m_Text);
            }
        }
    }
    else
    {
        RunPool(m_FileRequest.m_Jobs ? std::min(m_FileRequest.m_Jobs, k_UnitCount) : DefaultWorkers(k_UnitCount),
                k_UnitCount,
                [&](size_t i)
                {
                    sourceDigests[i] = ProductDigest(m_CacheState.k_Secret, m_Program.m_Units[i]->m_Source->m_Text);
                    return true;
                });
    }
    for (size_t i = 0; i < k_UnitCount; ++i)
    {
        const auto& unit = m_Program.m_Units[i];
        const auto& textNow = unit->m_Source->m_Text;
        m_Timings.m_Counters.m_BytesHashed += textNow.size();
        record.m_Files.push_back({unit->m_Source->m_Path, textNow.size(), sourceDigests[i]});
        // L4 (D642): the bytes this build embedded (not a re-read), so an edit to
        // an embedded file is never a no-op hit.
        for (const auto& file : unit->m_Embedded)
        {
            m_Timings.m_Counters.m_BytesHashed += file.m_Bytes.size();
            record.m_Files.push_back(
                {file.m_Path, file.m_Bytes.size(), ProductDigest(m_CacheState.k_Secret, file.m_Bytes)});
        }
    }

    return sourceDigests;
}
auto InputPublication::Write(const Fs::path& inputManifestFile, const Fs::path& requestSlot, const Fs::path& slot,
                             const std::vector<std::string>& vendorNeeded, const WarmRecheck& warm,
                             const std::optional<FileDigest>& linkedProduct, size_t cguCount) const
    -> std::expected<RecordedInputs, std::string>
{
    RecordedInputs result;
    if (requestSlot != slot)
    {
        if (const auto k_LinksOk = TryCheckCacheLinks(m_FileRequest.m_CacheRoot, requestSlot); !k_LinksOk)
        {
            return std::unexpected(k_LinksOk.error());
        }
    }
    std::optional<std::string> text;
    const auto k_CguManifest =
        ReadBounded(m_CacheState.k_ManifestFile, ManifestSizeBound(ManifestReadEntries(cguCount)));
    const auto k_Executable =
        linkedProduct ? linkedProduct : FileProductDigest(m_CacheState.k_Secret, m_FileRequest.m_Output, UINT64_MAX);
    const auto k_VendorRecordedRes = RecordVendorFiles(vendorNeeded, result.m_VendorFiles);
    if (!k_VendorRecordedRes)
    {
        return std::unexpected(k_VendorRecordedRes.error());
    }
    const bool k_VendorRecorded = *k_VendorRecordedRes;
    if (m_CacheState.k_UseStore && k_VendorRecorded && k_CguManifest.m_Status == BoundedRead::Status::Ok &&
        k_Executable)
    {
        InputManifest record;
        record.m_Context = InputContext(m_CacheState.k_Secret, NoopContextFields(m_BuildIdentity.m_Request));
        record.m_Output = m_FileRequest.m_Output.string();
        record.m_CguManifest = ProductDigest(m_CacheState.k_Secret, k_CguManifest.m_Text);
        record.m_CguCount = cguCount;
        record.m_Executable = k_Executable->m_Digest;
        record.m_Files.reserve(m_Program.m_Units.size());
        // P2 b1: the source digests on the pool (-j), recorded in unit order.
        result.m_SavedSourceDigests = RecordSources(record, warm);
        record.m_Files.insert(record.m_Files.end(), result.m_VendorFiles.begin(), result.m_VendorFiles.end());
        if (!m_CacheState.m_PlacedDevDepsRuntime.empty() && m_CacheState.m_PlacedDevDepsDigest)
        {
            m_Timings.m_Counters.m_BytesHashed += m_CacheState.m_PlacedDevDepsDigest->m_Size;
            record.m_Files.push_back({m_CacheState.m_PlacedDevDepsRuntime.string(),
                                      m_CacheState.m_PlacedDevDepsDigest->m_Size,
                                      m_CacheState.m_PlacedDevDepsDigest->m_Digest});
            for (const auto& [k_ExtraPath, k_ExtraDig] : m_CacheState.m_PlacedDevDepsExtra)
            {
                m_Timings.m_Counters.m_BytesHashed += k_ExtraDig.m_Size;
                record.m_Files.push_back({k_ExtraPath.string(), k_ExtraDig.m_Size, k_ExtraDig.m_Digest});
            }
        }
        record.m_Probes = UniqueInputProbes(m_Program);
        text = FormatInputManifest(m_CacheState.k_Secret, record, InputManifestSizeBound());
    }
    if (text)
    {
        std::error_code ec;
        Fs::create_directories(inputManifestFile.parent_path(), ec);
        if (auto wr = TryReplaceFileContents(inputManifestFile, *text); !wr)
        {
            return std::unexpected(wr.error());
        }
    }
    else
    {
        std::error_code ignored;
        Fs::remove(inputManifestFile, ignored);
    }

    return result;
}
} // namespace Agni
