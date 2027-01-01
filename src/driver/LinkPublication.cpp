#include "driver/LinkPublication.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "backend/IrFailure.hpp"
#include "base/Digest.hpp"
#include "cache/ObjectStore.hpp"
#include "cache/Products.hpp"
#include "driver/ArtifactValidation.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/CacheState.hpp"
#include "driver/CguArtifacts.hpp"
#include "driver/EmitUnit.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/LinkRuntime.hpp"
#include "driver/LinkStaging.hpp"
#include "driver/SharedDependencies.hpp"
#include "link/DevDeps.hpp"
#include "link/LinkOptions.hpp"
#include "link/VendorNotices.hpp"
#include "Noop.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "source/SourceFile.hpp"
#include "StageTimer.hpp"
#include "support/Fingerprint.hpp"
#include "Target.hpp"

namespace Agni
{
namespace Fs = std::filesystem;
auto LinkPublication::PublishIr() const -> std::expected<void, std::string>
{
    std::error_code ignored;
    const auto k_CguCount = m_Artifacts.m_Keys.size();
    // Files of a CGU index this build does not have (an earlier build of the slot
    // had
    // more CGUs): `<prefix><n><suffix>` with n >= cgu_count.
    const auto k_RemoveStale = [&](const Fs::path& directory, const std::string& prefix, const std::string& suffix)
    {
        std::vector<Fs::path> stale;
        for (Fs::directory_iterator it(directory, ignored), end; !ignored && it != end; it.increment(ignored))
        {
            const auto& entry = *it;
            const auto k_Name = entry.path().filename().string();
            if (k_Name.size() <= prefix.size() + suffix.size() || !k_Name.starts_with(prefix) ||
                !k_Name.ends_with(suffix))
            {
                continue;
            }
            const auto k_Digits = k_Name.substr(prefix.size(), k_Name.size() - prefix.size() - suffix.size());
            if (!std::all_of(k_Digits.begin(), k_Digits.end(),
                             [](char c)
                             {
                                 return c >= '0' && c <= '9';
                             }) ||
                k_Digits.size() > 18 || std::stoull(k_Digits) >= k_CguCount)
            {
                stale.push_back(entry.path());
            }
        }
        for (const auto& file : stale)
        {
            Fs::remove(file, ignored);
        }
    };
    if (m_FileRequest.m_EmitLlvm)
    {
        std::error_code dirEc;
        Fs::create_directories(m_CacheState.k_IrDirectory, dirEc);
        if (dirEc)
        {
            return std::unexpected("cannot create IR directory " + m_CacheState.k_IrDirectory.string() + ": " +
                                   dirEc.message());
        }
        for (size_t i = 0; i < k_CguCount; ++i)
        {
            if (auto pub = TryPublishFile(m_StagedIrs / IrName(i), m_CacheState.k_IrDirectory / IrName(i)); !pub)
            {
                return std::unexpected(pub.error());
            }
        }
        k_RemoveStale(m_CacheState.k_IrDirectory, "", ".ll");
    }
    else
    {
        // No ir/ unless asked for: an older one would describe another build.
        Fs::remove_all(m_CacheState.k_IrDirectory, ignored);
    }
    return {};
}
auto LinkPublication::PublishRuntime() const -> std::expected<void, std::string>
{
    std::error_code ignored;
    // Kept in the slot (unrecorded: the executable record covers its content) for
    // link-only experiments (`panic.o` contract).
    if (Fs::exists(m_StagedRuntime, ignored))
    {
        if (auto pub = TryPublishFile(m_StagedRuntime, m_CacheState.k_RuntimeObject); !pub)
        {
            return std::unexpected(pub.error());
        }
    }
    else
    {
        const auto k_ExistingRt = QueryFileStat(m_CacheState.k_RuntimeObject)
                                      ? m_CacheState.m_StatIndex.RawFingerprintOf(m_CacheState.k_RuntimeObject,
                                                                                  m_FilePlan.m_RuntimeBytes.size() + 1)
                                      : std::nullopt;
        if (!k_ExistingRt || *k_ExistingRt != m_BuildIdentity.m_RuntimeFp)
        {
            if (auto wr = TryWriteWholeFile(m_StagedRuntime, m_FilePlan.m_RuntimeBytes); !wr)
            {
                return std::unexpected(wr.error());
            }
            if (auto pub = TryPublishFile(m_StagedRuntime, m_CacheState.k_RuntimeObject); !pub)
            {
                return std::unexpected(pub.error());
            }
        }
    }
    return {};
}
auto LinkPublication::PublishPdb() const -> std::expected<void, std::string>
{
    std::error_code ignored;

    auto pdb = m_IsReloadable ? m_FileRequest.m_Output.parent_path() /
                                    (m_FileRequest.m_Output.stem().string() + "-" + m_ReloadNonce + ".pdb")
                              : m_FileRequest.m_Output;
    if (!m_IsReloadable)
    {
        pdb.replace_extension(".pdb");
    }
    if (Fs::exists(m_StagedPdb.m_Path, ignored))
    {
        if (auto pub = TryPublishFile(m_StagedPdb.m_Path, pdb); !pub)
        {
            return std::unexpected(pub.error());
        }
    }
    else if (!m_IsReloadable && std::string_view(m_FilePlan.m_Selected->m_Os) == "windows")
    {
        // A debug-off build retires the PDB an earlier debug build left.
        Fs::remove(pdb, ignored);
    }
    return {};
}
auto LinkPublication::PublishSanitizer() const -> std::expected<void, std::string>
{
    if (!SanitizeKeyHasAddress(m_FileRequest.m_Sanitize) || std::string_view(m_FilePlan.m_Selected->m_Os) != "windows")
    {
        return {};
    }
    const auto k_Dll = AsanRuntimeDll();
    const auto k_DstDll = m_FileRequest.m_Output.parent_path() / k_Dll.filename();
    bool needPublish =
        SanitizerRuntimeMissing(*m_FilePlan.m_Selected, m_FileRequest.m_Sanitize, m_FileRequest.m_Output);
    if (!needPublish)
    {
        // Equal length does not prove runtime identity; verify cached BLAKE3 content identity.
        std::error_code sizeEc;
        const auto k_SrcSize = Fs::file_size(k_Dll, sizeEc);
        const std::uint64_t k_Limit =
            sizeEc ? 0 : (k_SrcSize < UINT64_MAX ? static_cast<std::uint64_t>(k_SrcSize) + 1 : UINT64_MAX);
        const auto k_SrcFp = !sizeEc ? m_CacheState.m_StatIndex.RawFingerprintOf(k_Dll, k_Limit) : std::nullopt;
        const auto k_DstFp = !sizeEc ? m_CacheState.m_StatIndex.RawFingerprintOf(k_DstDll, k_Limit) : std::nullopt;
        needPublish = !k_SrcFp || !k_DstFp || *k_SrcFp != *k_DstFp;
    }
    if (needPublish)
    {
        // H1.5 (D510): the ASan DLL beside the executable (the loader's first
        // search dir), copied from the configured absolute path, never found on
        // PATH; before the executable, so a published sanitized exe always has its
        // runtime.
        const RemoveOnExit k_StagedDll(m_FileRequest.m_Output.parent_path() /
                                       ("." + k_Dll.filename().string() + (".agni-staged-") + UniqueStagingSuffix()));
        std::error_code copyEc;
        Fs::copy_file(k_Dll, k_StagedDll.m_Path, Fs::copy_options::overwrite_existing, copyEc);
        if (copyEc)
        {
            return std::unexpected("cannot copy sanitizer runtime " + k_Dll.string() + ": " + copyEc.message());
        }
        if (auto pub = TryPublishFile(k_StagedDll.m_Path, k_DstDll); !pub)
        {
            // A concurrent sibling build (e.g. parallel `tests/*.agni`) may have
            // already published the identical DLL and started a test process holding
            // it open. Verify exact BLAKE3 content match before accepting the
            // existing DLL.
            if (SanitizerRuntimeMissing(*m_FilePlan.m_Selected, m_FileRequest.m_Sanitize, m_FileRequest.m_Output))
            {
                return std::unexpected(pub.error());
            }
            std::error_code ec;
            const auto k_SrcSize = Fs::file_size(k_Dll, ec);
            if (ec)
            {
                return std::unexpected(pub.error());
            }
            const auto k_DstSize = Fs::file_size(k_DstDll, ec);
            if (ec || k_DstSize != k_SrcSize)
            {
                return std::unexpected(pub.error());
            }
            const auto k_DstFp = TryFileFingerprint(k_DstDll);
            const auto k_SrcFp = TryFileFingerprint(k_Dll);
            if (!k_DstFp || !k_SrcFp || *k_DstFp != *k_SrcFp)
            {
                return std::unexpected(pub.error());
            }
        }
    }
    return {};
}
auto LinkPublication::PublishImportLibrary() const -> std::expected<void, std::string>
{
    std::error_code ignored;
    if (Fs::exists(m_StagedImplib.m_Path, ignored))
    {
        auto implib = m_FileRequest.m_Output;
        implib.replace_extension(".lib");
        if (auto pub = TryPublishFile(m_StagedImplib.m_Path, implib); !pub)
        {
            return std::unexpected(pub.error());
        }
    }
    return {};
}
auto LinkPublication::PublishSharedDependencies(const SharedDependencies& shared) const
    -> std::expected<void, std::string>
{
    const auto& devDepsResult = shared.m_Result;
    std::error_code ignored;
    if (devDepsResult)
    {
        const auto k_PlaceRuntime = [&](const Fs::path& srcRt,
                                        const FileDigest& expectedDig) -> std::expected<Fs::path, std::string>
        {
            Fs::path dstRt = m_FileRequest.m_Output.parent_path() / srcRt.filename();
            bool needPlace = true;
            if (QueryFileStat(dstRt))
            {
                const auto k_Existing = m_CacheState.m_StatIndex.ProductDigestOf(dstRt, k_DevDepsMaxBytes);
                if (k_Existing && k_Existing->m_Size == expectedDig.m_Size &&
                    DigestEqual(k_Existing->m_Digest, expectedDig.m_Digest))
                {
                    needPlace = false;
                }
            }
            if (needPlace)
            {
                const RemoveOnExit k_StagedRtLib(
                    m_FileRequest.m_Output.parent_path() /
                    ("." + dstRt.filename().string() + (".agni-staged-") + UniqueStagingSuffix()));
                std::error_code copyEc;
                Fs::copy_file(srcRt, k_StagedRtLib.m_Path, Fs::copy_options::overwrite_existing, copyEc);
                if (copyEc)
                {
                    return std::unexpected("cannot copy dev-deps runtime " + srcRt.string() + ": " + copyEc.message());
                }
                if (auto pub = TryPublishFile(k_StagedRtLib.m_Path, dstRt); !pub)
                {
                    const auto k_Existing = FileProductDigest(m_CacheState.k_Secret, dstRt, k_DevDepsMaxBytes);
                    if (!k_Existing || k_Existing->m_Size != expectedDig.m_Size ||
                        !DigestEqual(k_Existing->m_Digest, expectedDig.m_Digest))
                    {
                        return std::unexpected(pub.error());
                    }
                }
            }
            return dstRt;
        };

        auto dst0 = k_PlaceRuntime(devDepsResult->m_RuntimeLib, devDepsResult->m_RuntimeDigest);
        if (!dst0)
        {
            return std::unexpected(dst0.error());
        }
        m_CacheState.m_PlacedDevDepsRuntime = *dst0;
        m_CacheState.m_PlacedDevDepsDigest = devDepsResult->m_RuntimeDigest;
        m_CacheState.m_PlacedDevDepsExtra.clear();
        std::vector<DevDepsSidecarEntry> sidecarEntries;
        sidecarEntries.push_back({devDepsResult->m_RuntimeLib.filename().string(), devDepsResult->m_RuntimeDigest});
        for (const auto& extra : devDepsResult->m_ExtraShards)
        {
            auto dstExtra = k_PlaceRuntime(extra.m_RuntimeLib, extra.m_RuntimeDigest);
            if (!dstExtra)
            {
                return std::unexpected(dstExtra.error());
            }
            m_CacheState.m_PlacedDevDepsExtra.emplace_back(*dstExtra, extra.m_RuntimeDigest);
            sidecarEntries.push_back({extra.m_RuntimeLib.filename().string(), extra.m_RuntimeDigest});
        }
        if (m_CacheState.k_UseStore)
        {
            if (auto ok = TryRequireNoLinks(m_Cache, Fs::path("dev-deps-sidecar"), "dev-deps sidecar"); !ok)
            {
                return std::unexpected(ok.error());
            }
            if (auto wr = TryReplaceFileContents(m_CacheState.k_DevDepsSidecarFile,
                                                 FormatDevDepsSidecar(m_CacheState.k_Secret, sidecarEntries));
                !wr)
            {
                return std::unexpected(wr.error());
            }
        }
    }
    else if (m_CacheState.k_UseStore)
    {
        if (m_FilePlan.m_DevSharedDepsActive)
        {
            if (auto ok = TryRequireNoLinks(m_Cache, Fs::path("dev-deps-sidecar"), "dev-deps sidecar"); !ok)
            {
                return std::unexpected(ok.error());
            }
            if (auto wr = TryReplaceFileContents(m_CacheState.k_DevDepsSidecarFile,
                                                 FormatDevDepsSidecarNone(m_CacheState.k_Secret));
                !wr)
            {
                return std::unexpected(wr.error());
            }
        }
        else
        {
            Fs::remove(m_CacheState.k_DevDepsSidecarFile, ignored);
        }
    }
    return {};
}
auto LinkPublication::Publish(Source& /*source*/, Timings& timings, const SharedDependencies& shared,
                              std::optional<FileDigest>& linkedProduct) const -> std::expected<Digest, std::string>
{
    if (std::string_view(m_FilePlan.m_Selected->m_Os) == "linux")
    {
        const bool k_IsCrossLink = std::string_view(m_FilePlan.m_Selected->m_Name) != HostTarget().m_Name;
        const std::string k_Soname =
            (m_FileRequest.m_LibraryKind == "shared" || m_FileRequest.m_LibraryKind == "reloadable")
                ? m_FileRequest.m_Output.filename().string()
                : std::string{};
        if (auto validated =
                ValidateLinkedArtifact(m_StagedOutput.m_Path, *m_FilePlan.m_Selected, m_FileRequest.m_LibraryKind,
                                       m_FileRequest.m_TestBuild, k_IsCrossLink, k_Soname);
            !validated)
        {
            return std::unexpected(validated.error());
        }
    }
    // The executable record, taken before publication: re-reading the published
    // path
    // afterwards could hash another writer's file.
    const auto k_Linked =
        timings.Measure("exe_record",
                        [&]
                        {
                            FileDigest product;
                            auto record = ExecutableRecord(m_CacheState.k_Secret, m_BuildIdentity.m_LinkIdentity,
                                                           m_Artifacts.m_Keys, m_StagedOutput.m_Path, &product);
                            if (record)
                            {
                                linkedProduct = product;
                            }
                            return record;
                        });
    if (!k_Linked)
    {
        return std::unexpected("cannot read the linked executable " + m_StagedOutput.m_Path.string());
    }
    StageScope publish("publish");
    std::error_code ignored;
    if (auto r = PublishIr(); !r)
    {
        return std::unexpected(r.error());
    }
    if (auto r = PublishRuntime(); !r)
    {
        return std::unexpected(r.error());
    }
    if (auto r = PublishPdb(); !r)
    {
        return std::unexpected(r.error());
    }
    if (auto r = PublishSanitizer(); !r)
    {
        return std::unexpected(r.error());
    }
    if (auto r = PublishImportLibrary(); !r)
    {
        return std::unexpected(r.error());
    }
    if (auto r = PublishSharedDependencies(shared); !r)
    {
        return std::unexpected(r.error());
    }
    if (auto pub = TryPublishFile(m_StagedOutput.m_Path, m_FileRequest.m_Output); !pub)
    {
        return std::unexpected(pub.error());
    }
    if (m_IsReloadable)
    {
        const auto k_StagedStamp = m_Staging.m_Path / "reload.stamp";
        if (auto wr = TryWriteWholeFile(k_StagedStamp,
                                        m_ReloadNonce + "\n" + m_FileRequest.m_Output.filename().string() + "\n");
            !wr)
        {
            return std::unexpected(wr.error());
        }
        if (auto pub = TryPublishFile(k_StagedStamp, Fs::path(m_FileRequest.m_Output.string() + ".reload")); !pub)
        {
            return std::unexpected(pub.error());
        }
    }
    // D-C8 / D-C34: `<output>.THIRD_PARTY_NOTICES.txt` when vendored C linked; a
    // build without it retires the one an earlier build wrote.
    if (std::string noticesError; !WriteThirdPartyNotices(m_FileRequest.m_Output, m_Runtime.m_Vendored.m_Libs,
                                                          m_Runtime.m_VendorDir, noticesError))
    {
        return std::unexpected(noticesError);
    }
    // A good build retires the slot's earlier failed module.
    Fs::remove(FailedIrPath(m_Cache), ignored);
    publish.Stop();

    return *k_Linked;
}
} // namespace Agni
