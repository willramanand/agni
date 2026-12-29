#include "cli/ProductPublication.hpp"

#include <expected>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "cache/KeyFile.hpp"
#include "cache/ObjectStore.hpp"
#include "integrations/veyl/ProjectBuild.hpp"
#include "Noop.hpp"
#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "platform/Files.hpp"
#include "Progress.hpp"
#include "support/ToolName.hpp"

namespace Agni::Cli
{
namespace Fs = std::filesystem;

auto ProductPublication::GuardMetadata(const Fs::path& written, const char* what) const
    -> std::expected<void, Project::Error>
{
    for (const auto& [k_Id, k_Package] : m_Graph.m_Packages)
    {
        (void)k_Id;
        if (Agni::SamePath(written, k_Package.m_Root / "agni.toml") ||
            Agni::SamePath(written, k_Package.m_Root / "agni.lock"))
        {
            return std::unexpected(Project::Error("PKG0003", std::string(what) +
                                                                 " must not overwrite package metadata or a linked "
                                                                 "alias of it"));
        }
    }
    return {};
}

auto ProductPublication::Preflight(const Fs::path& destination) const -> std::expected<void, Project::Error>
{
    if (m_Integration)
    {
        if (!m_CopyTo.empty())
        {
            const auto k_InsideCopy = m_CopyTo.lexically_relative(m_Root);
            if (!k_InsideCopy.empty() && *k_InsideCopy.begin() == ".agni")
            {
                if (const auto k_Ok = Agni::TryRequireNoLinks(m_Root, k_InsideCopy, "copy_to directory"); !k_Ok)
                {
                    return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
                }
            }
            if (const auto k_Ok = GuardMetadata(m_CopyTo / destination.filename(), "copy output"); !k_Ok)
            {
                return k_Ok;
            }
            std::error_code ec;
            if (Fs::exists(m_CopyTo, ec) && !Fs::is_directory(m_CopyTo, ec))
            {
                return std::unexpected(
                    Project::Error("PKG0002", "cannot create copy_to directory: " + m_CopyTo.string()));
            }
        }
        if (const auto k_Ok = m_Integration->TryPreflight(destination, m_CopyTo); !k_Ok)
        {
            return k_Ok;
        }
    }
    return {};
}

auto ProductPublication::Publish(const Fs::path& destination, const std::string& header, const RuntimeSidecar& runtime,
                                 std::vector<std::string>& copied) const -> std::expected<void, Project::Error>
{
    if (m_CopyTo.empty())
    {
        if (m_Integration)
        {
            if (const auto k_Ok = m_Integration->TryDeploy(destination, m_CopyTo, copied); !k_Ok)
            {
                return k_Ok;
            }
        }
        return {};
    }
    const auto k_InsideCopy = m_CopyTo.lexically_relative(m_Root);
    if (!k_InsideCopy.empty() && *k_InsideCopy.begin() == ".agni")
    {
        if (const auto k_Ok = Agni::TryRequireNoLinks(m_Root, k_InsideCopy, "copy_to directory"); !k_Ok)
        {
            return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
        }
    }
    std::error_code dirEc;
    Fs::create_directories(m_CopyTo, dirEc);
    if (dirEc || !Fs::is_directory(m_CopyTo, dirEc))
    {
        return std::unexpected(Project::Error("PKG0002", "cannot create copy_to directory: " + m_CopyTo.string()));
    }
    const auto k_CopyArtifact = [&](const Fs::path& src, const char* what) -> std::expected<void, Project::Error>
    {
        std::error_code srcEc;
        if (src.empty() || !Fs::is_regular_file(src, srcEc) || srcEc)
        {
            return {};
        }
        const Fs::path k_DstFile = (m_CopyTo / src.filename()).lexically_normal();
        if (Agni::SamePath(src, k_DstFile))
        {
            return {};
        }
        if (const auto k_Ok = GuardMetadata(k_DstFile, what); !k_Ok)
        {
            return k_Ok;
        }
        const Fs::path k_Staged = m_CopyTo / ("." + k_DstFile.filename().string() + (".agni-copy.tmp"));
        std::error_code copyEc;
        Fs::copy_file(src, k_Staged, Fs::copy_options::overwrite_existing, copyEc);
        if (copyEc)
        {
            std::error_code ignored;
            Fs::remove(k_Staged, ignored);
            return std::unexpected(Project::Error("PKG0002", "cannot copy " + src.string() + " to " +
                                                                 k_DstFile.string() + ": " + copyEc.message()));
        }
        if (const auto k_Pub = Agni::TryPublishFile(k_Staged, k_DstFile); !k_Pub)
        {
            std::error_code ignored;
            Fs::remove(k_Staged, ignored);
            return std::unexpected(Project::Error("PKG0002", k_Pub.error()));
        }
        copied.push_back(k_DstFile.string());
        if (m_Verbose)
        {
            const std::lock_guard<std::mutex> k_Lock(m_VerboseMu);
            const Agni::Progress::Hold k_QuietProgress;
            std::cerr << '[' << Agni::k_ToolName << "] copied " << k_DstFile.string() << '\n';
        }
        return {};
    };
    copied.clear();
    // Validate and stage any dev-shared-deps runtime BEFORE publishing
    // `destination` so a failed check never leaves an orphan EXE without its DLL,
    // and verify the digest on the staged temp file to close any check-then-use
    // TOCTOU window.
    struct StagedDevDepsCopy
    {
        Fs::path m_Staged;
        Fs::path m_DstFile;
        bool m_Published = false;
        StagedDevDepsCopy(Fs::path staged, Fs::path dst, bool published)
            : m_Staged(std::move(staged)), m_DstFile(std::move(dst)), m_Published(published)
        {
        }
        StagedDevDepsCopy(const StagedDevDepsCopy&) = delete;
        auto operator=(const StagedDevDepsCopy&) -> StagedDevDepsCopy& = delete;
        StagedDevDepsCopy(StagedDevDepsCopy&& other) noexcept
            : m_Staged(std::move(other.m_Staged)), m_DstFile(std::move(other.m_DstFile)), m_Published(other.m_Published)
        {
            other.m_Published = true;
            other.m_Staged.clear();
        }
        auto operator=(StagedDevDepsCopy&&) -> StagedDevDepsCopy& = delete;
        ~StagedDevDepsCopy()
        {
            if (!m_Published && !m_Staged.empty())
            {
                std::error_code ignored;
                Fs::remove(m_Staged, ignored);
            }
        }
    };
    std::vector<StagedDevDepsCopy> stagedDevDeps;
    if (runtime.m_EffectiveDevSharedDeps)
    {
        std::error_code absEc;
        const auto k_AbsSrc = Fs::absolute(runtime.m_Source, absEc);
        if (absEc)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot resolve dev-shared-deps paths"));
        }
        const auto k_AbsDst = Fs::absolute(destination, absEc);
        if (absEc)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot resolve dev-shared-deps paths"));
        }
        const Fs::path k_Slot =
            Agni::CacheSlot(k_AbsSrc.lexically_normal().string(), k_AbsDst.lexically_normal(),
                            Agni::OptOption(runtime.m_Opt), false, runtime.m_SanitizeKey, runtime.m_EffectiveLto);
        const Fs::path k_SlotDir = runtime.m_CacheRoot / k_Slot;
        if (const auto k_Ok = Agni::TryRequireNoLinks(k_SlotDir, Fs::path("dev-deps-sidecar"), "dev-deps sidecar");
            !k_Ok)
        {
            return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
        }
        const auto k_Sc = Agni::ReadBounded(k_SlotDir / "dev-deps-sidecar", 8192);
        if (k_Sc.m_Status != Agni::BoundedRead::Status::Ok)
        {
            return std::unexpected(Project::Error("PKG0002",
                                                  "cannot copy dev-shared-deps runtime: missing or unreadable "
                                                  "dev-deps-sidecar"));
        }
        const auto k_SecretRes = Agni::LoadOrCreateCacheSecret();
        if (!k_SecretRes)
        {
            return std::unexpected(Project::Error("PKG0002", k_SecretRes.error()));
        }
        const auto k_Secret = *k_SecretRes;
        const auto k_Parsed = Agni::ParseDevDepsSidecar(k_Secret, k_Sc.m_Text);
        if (!k_Parsed)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot copy dev-shared-deps runtime: invalid or tampered "
                                                             "dev-deps-sidecar"));
        }
        if (k_Parsed->m_HasRuntime)
        {
            std::vector<Agni::DevDepsSidecarEntry> entries;
            entries.reserve(1U + k_Parsed->m_ExtraEntries.size());
            entries.push_back({k_Parsed->m_Filename, k_Parsed->m_Digest});
            entries.insert(entries.end(), k_Parsed->m_ExtraEntries.begin(), k_Parsed->m_ExtraEntries.end());
            for (const auto& entry : entries)
            {
                const Fs::path k_RtSrc = destination.parent_path() / entry.m_Filename;
                if (const auto k_Ok = Agni::TryRequireNoLinks(destination.parent_path(), Fs::path(entry.m_Filename),
                                                              "dev-shared-deps runtime");
                    !k_Ok)
                {
                    return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
                }
                std::error_code srcEc;
                if (!Fs::is_regular_file(k_RtSrc, srcEc) || srcEc)
                {
                    return std::unexpected(
                        Project::Error("PKG0002", "cannot copy dev-shared-deps runtime: missing adjacent runtime "
                                                  "library '" +
                                                      entry.m_Filename + "'"));
                }
                const Fs::path k_RtDst = (m_CopyTo / k_RtSrc.filename()).lexically_normal();
                if (!Agni::SamePath(k_RtSrc, k_RtDst))
                {
                    if (const auto k_Ok = GuardMetadata(k_RtDst, "copy dev-shared-deps runtime"); !k_Ok)
                    {
                        return k_Ok;
                    }
                    const Fs::path k_RtStaged = m_CopyTo / ("." + k_RtDst.filename().string() + (".agni-copy.tmp"));
                    std::error_code copyEc;
                    Fs::copy_file(k_RtSrc, k_RtStaged, Fs::copy_options::overwrite_existing, copyEc);
                    if (copyEc)
                    {
                        std::error_code ignored;
                        Fs::remove(k_RtStaged, ignored);
                        return std::unexpected(Project::Error("PKG0002", "cannot copy " + k_RtSrc.string() + " to " +
                                                                             k_RtDst.string() + ": " +
                                                                             copyEc.message()));
                    }
                    if (!Agni::MatchesDevRuntime(k_Secret, k_RtStaged, entry.m_Digest))
                    {
                        std::error_code ignored;
                        Fs::remove(k_RtStaged, ignored);
                        return std::unexpected(
                            Project::Error("PKG0002", "cannot copy dev-shared-deps runtime: adjacent runtime "
                                                      "library '" +
                                                          entry.m_Filename + "' failed integrity verification"));
                    }
                    stagedDevDeps.emplace_back(k_RtStaged, k_RtDst, false);
                }
                else
                {
                    if (!Agni::MatchesDevRuntime(k_Secret, k_RtSrc, entry.m_Digest))
                    {
                        return std::unexpected(
                            Project::Error("PKG0002", "cannot copy dev-shared-deps runtime: adjacent runtime "
                                                      "library '" +
                                                          entry.m_Filename + "' failed integrity verification"));
                    }
                }
            }
        }
    }
    if (m_Integration)
    {
        if (const auto k_Ok = m_Integration->TryDeploy(destination, m_CopyTo, copied); !k_Ok)
        {
            return k_Ok;
        }
    }
    if (const auto k_Ok = k_CopyArtifact(destination, "copy output"); !k_Ok)
    {
        return k_Ok;
    }
    if (!header.empty())
    {
        if (const auto k_Ok = k_CopyArtifact(Fs::path(header), "copy C header"); !k_Ok)
        {
            return k_Ok;
        }
    }
    const auto k_Ext = destination.extension();
    if (k_Ext == ".dll")
    {
        auto implib = destination;
        implib.replace_extension(".lib");
        if (const auto k_Ok = k_CopyArtifact(implib, "copy import library"); !k_Ok)
        {
            return k_Ok;
        }
    }
    if (k_Ext == ".exe" || k_Ext == ".dll")
    {
        auto pdb = destination;
        pdb.replace_extension(".pdb");
        if (const auto k_Ok = k_CopyArtifact(pdb, "copy PDB"); !k_Ok)
        {
            return k_Ok;
        }
    }
    for (auto& staged : stagedDevDeps)
    {
        if (const auto k_Pub = Agni::TryPublishFile(staged.m_Staged, staged.m_DstFile); !k_Pub)
        {
            return std::unexpected(Project::Error("PKG0002", k_Pub.error()));
        }
        staged.m_Published = true;
        copied.push_back(staged.m_DstFile.string());
        if (m_Verbose)
        {
            const std::lock_guard<std::mutex> k_Lock(m_VerboseMu);
            const Agni::Progress::Hold k_QuietProgress;
            std::cerr << '[' << Agni::k_ToolName << "] copied " << staged.m_DstFile.string() << '\n';
        }
    }
    return {};
}
} // namespace Agni::Cli
