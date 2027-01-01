#include "cli/ProductPublication.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "cache/KeyFile.hpp"
#include "cache/ObjectStore.hpp"
#include "integrations/veyl/ProjectBuild.hpp"
#include "Noop.hpp"
#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "platform/Files.hpp"
#include "platform/ProcessTuning.hpp"
#include "Progress.hpp"
#include "support/ToolName.hpp"

namespace Agni::Cli
{
namespace Fs = std::filesystem;

namespace
{
auto UniqueCopyTempPath(const Fs::path& dir, std::string_view name, std::string_view role, std::uint64_t seq,
                        unsigned int salt) -> Fs::path
{
    return dir /
           ("." + std::string(name) + ".agni-" + std::string(role) + "-" + std::to_string(Agni::NativeProcessId()) +
            "-" + std::to_string(seq) + "-" + std::to_string(salt) + ".tmp");
}

auto TryCopyIntoExclusivePath(const Fs::path& src, const Fs::path& staged, bool& alreadyExists)
    -> std::expected<void, std::string>
{
    alreadyExists = false;
#ifdef _WIN32
    HANDLE inFile = CreateFileW(src.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (inFile == INVALID_HANDLE_VALUE)
    {
        return std::unexpected("cannot open " + src.string() + " (error " + std::to_string(GetLastError()) + ")");
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(inFile) != FILE_TYPE_DISK || !GetFileInformationByHandle(inFile, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
    {
        CloseHandle(inFile);
        return std::unexpected(src.string() + " is not a regular file");
    }
    HANDLE outFile = CreateFileW(staged.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                 FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (outFile == INVALID_HANDLE_VALUE)
    {
        const DWORD k_Err = GetLastError();
        CloseHandle(inFile);
        alreadyExists = (k_Err == ERROR_FILE_EXISTS || k_Err == ERROR_ALREADY_EXISTS);
        return std::unexpected("cannot create staging file " + staged.string() + " (error " + std::to_string(k_Err) +
                               ")");
    }
    std::string buffer(65536, '\0');
    bool ok = true;
    while (ok)
    {
        DWORD readBytes = 0;
        if (!ReadFile(inFile, buffer.data(), static_cast<DWORD>(buffer.size()), &readBytes, nullptr))
        {
            ok = false;
            break;
        }
        if (readBytes == 0)
        {
            break;
        }
        DWORD offset = 0;
        while (ok && offset < readBytes)
        {
            DWORD writtenBytes = 0;
            ok = WriteFile(outFile, buffer.data() + offset, readBytes - offset, &writtenBytes, nullptr) &&
                 writtenBytes != 0;
            offset += writtenBytes;
        }
    }
    CloseHandle(inFile);
    ok = CloseHandle(outFile) && ok;
#else
    int inFile = -1;
    do
    {
        inFile = ::open(src.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY);
    } while (inFile < 0 && errno == EINTR);
    if (inFile < 0)
    {
        return std::unexpected("cannot open " + src.string() + ": errno " + std::to_string(errno));
    }
    struct stat info{};
    if (::fstat(inFile, &info) != 0 || !S_ISREG(info.st_mode))
    {
        ::close(inFile);
        return std::unexpected(src.string() + " is not a regular file");
    }
    int outFile = -1;
    do
    {
        outFile = ::open(staged.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    } while (outFile < 0 && errno == EINTR);
    if (outFile < 0)
    {
        const int k_Err = errno;
        ::close(inFile);
        alreadyExists = (k_Err == EEXIST);
        return std::unexpected("cannot create staging file " + staged.string() + ": errno " + std::to_string(k_Err));
    }
    bool ok = ::fchmod(outFile, info.st_mode & 07777U) == 0;
    std::string buffer(65536, '\0');
    while (ok)
    {
        const auto k_Read = ::read(inFile, buffer.data(), buffer.size());
        if (k_Read < 0 && errno == EINTR)
        {
            continue;
        }
        if (k_Read < 0)
        {
            ok = false;
            break;
        }
        if (k_Read == 0)
        {
            break;
        }
        std::size_t offset = 0;
        const auto k_Total = static_cast<std::size_t>(k_Read);
        while (ok && offset < k_Total)
        {
            const auto k_Written = ::write(outFile, buffer.data() + offset, k_Total - offset);
            if (k_Written < 0 && errno == EINTR)
            {
                continue;
            }
            ok = k_Written > 0;
            offset += ok ? static_cast<std::size_t>(k_Written) : 0;
        }
    }
    ::close(inFile);
    ok = ::close(outFile) == 0 && ok;
#endif
    if (!ok)
    {
        std::error_code ignored;
        Fs::remove(staged, ignored);
        return std::unexpected("cannot copy " + src.string() + " to staging file " + staged.string());
    }
    return {};
}

auto TryStageExclusiveCopy(const Fs::path& src, const Fs::path& dstDir, std::string_view dstName, std::string_view role)
    -> std::expected<Fs::path, std::string>
{
    static std::atomic<std::uint64_t> copySeq{0};
    const std::uint64_t k_Seq = copySeq.fetch_add(1, std::memory_order_relaxed) + 1;
    std::random_device random;
    std::string lastError = "cannot allocate unique staging file for " + (dstDir / dstName).string();
    for (std::size_t attempt = 0; attempt < 32; ++attempt)
    {
        Fs::path candidate = UniqueCopyTempPath(dstDir, dstName, role, k_Seq, random());
        bool alreadyExists = false;
        const auto k_Copied = TryCopyIntoExclusivePath(src, candidate, alreadyExists);
        if (k_Copied)
        {
            return candidate;
        }
        lastError = k_Copied.error();
        if (!alreadyExists)
        {
            break;
        }
    }
    return std::unexpected(lastError);
}

auto TryBackupExclusive(const Fs::path& dstFile) -> std::expected<Fs::path, std::string>
{
    static std::atomic<std::uint64_t> backupSeq{0};
    const std::uint64_t k_Seq = backupSeq.fetch_add(1, std::memory_order_relaxed) + 1;
    const Fs::path k_Dir = dstFile.parent_path();
    const std::string k_Name = dstFile.filename().string();
    std::random_device random;
    for (std::size_t attempt = 0; attempt < 32; ++attempt)
    {
        Fs::path backup = UniqueCopyTempPath(k_Dir, k_Name, "backup", k_Seq, random());
        std::error_code ec;
        Fs::create_hard_link(dstFile, backup, ec);
        if (!ec)
        {
            return backup;
        }
        if (ec == std::errc::file_exists)
        {
            continue;
        }
        bool alreadyExists = false;
        const auto k_Copied = TryCopyIntoExclusivePath(dstFile, backup, alreadyExists);
        if (k_Copied)
        {
            return backup;
        }
        if (!alreadyExists)
        {
            return std::unexpected("cannot back up " + dstFile.string() + ": " + k_Copied.error());
        }
    }
    return std::unexpected("cannot allocate unique backup file for " + dstFile.string());
}

struct StagedArtifact
{
    Fs::path m_Staged;
    Fs::path m_DstFile;
    Fs::path m_Backup;
    bool m_HadPrior = false;
    bool m_BackupOwned = false;
    bool m_Published = false;

    StagedArtifact(Fs::path staged, Fs::path dst) : m_Staged(std::move(staged)), m_DstFile(std::move(dst))
    {
    }
    StagedArtifact(const StagedArtifact&) = delete;
    auto operator=(const StagedArtifact&) -> StagedArtifact& = delete;
    StagedArtifact(StagedArtifact&& other) noexcept
        : m_Staged(std::move(other.m_Staged)), m_DstFile(std::move(other.m_DstFile)),
          m_Backup(std::move(other.m_Backup)), m_HadPrior(other.m_HadPrior), m_BackupOwned(other.m_BackupOwned),
          m_Published(other.m_Published)
    {
        other.m_Staged.clear();
        other.m_Backup.clear();
        other.m_BackupOwned = false;
        other.m_Published = true;
    }
    auto operator=(StagedArtifact&&) -> StagedArtifact& = delete;
    ~StagedArtifact()
    {
        std::error_code ignored;
        if (!m_Staged.empty())
        {
            Fs::remove(m_Staged, ignored);
        }
        if (m_BackupOwned && !m_Backup.empty())
        {
            Fs::remove(m_Backup, ignored);
        }
    }
};
} // namespace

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
        const auto k_LinkStatus = Fs::symlink_status(m_CopyTo, ec);
        if (ec && ec != std::errc::no_such_file_or_directory)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot inspect copy_to directory: " + m_CopyTo.string()));
        }
        if (!ec && Fs::exists(k_LinkStatus) && !Fs::is_directory(k_LinkStatus))
        {
            if (Fs::is_symlink(k_LinkStatus))
            {
                std::error_code targetEc;
                const auto k_TargetStatus = Fs::status(m_CopyTo, targetEc);
                if (!targetEc && Fs::is_directory(k_TargetStatus))
                {
                    // Valid symlink-to-directory outside `.agni` (final artifact
                    // destinations are still validated individually).
                }
                else
                {
                    return std::unexpected(
                        Project::Error("PKG0002", "cannot create copy_to directory: " + m_CopyTo.string()));
                }
            }
            else
            {
                return std::unexpected(
                    Project::Error("PKG0002", "cannot create copy_to directory: " + m_CopyTo.string()));
            }
        }
    }
    if (m_Integration)
    {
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
    copied.clear();
    std::vector<StagedArtifact> stagedArtifacts;
    const auto k_CheckUniqueAndNotDir = [&](const Fs::path& dstFile,
                                            const char* what) -> std::expected<void, Project::Error>
    {
        if (const auto k_Ok = GuardMetadata(dstFile, what); !k_Ok)
        {
            return k_Ok;
        }
        for (const auto& existing : stagedArtifacts)
        {
            if (Agni::SamePath(existing.m_DstFile, dstFile))
            {
                return std::unexpected(Project::Error("PKG0002", std::string(what) +
                                                                     " destination conflicts with another copied "
                                                                     "artifact: " +
                                                                     dstFile.string()));
            }
        }
        std::error_code stEc;
        const auto k_St = Fs::symlink_status(dstFile, stEc);
        if (stEc && stEc != std::errc::no_such_file_or_directory)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot inspect copy destination " + dstFile.string() +
                                                                 ": " + stEc.message()));
        }
        if (!stEc && Fs::is_directory(k_St))
        {
            return std::unexpected(Project::Error("PKG0002", "cannot replace directory at " + dstFile.string()));
        }
        return {};
    };
    const auto k_StageArtifact = [&](const Fs::path& src, const char* what) -> std::expected<void, Project::Error>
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
        if (const auto k_Ok = k_CheckUniqueAndNotDir(k_DstFile, what); !k_Ok)
        {
            return k_Ok;
        }
        auto staged = TryStageExclusiveCopy(src, m_CopyTo, k_DstFile.filename().string(), "copy");
        if (!staged)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot copy " + src.string() + " to " +
                                                                 k_DstFile.string() + ": " + staged.error()));
        }
        stagedArtifacts.emplace_back(std::move(*staged), k_DstFile);
        return {};
    };
    // Stage and validate EVERY artifact (including dev-shared-deps runtimes)
    // into exclusively owned temp files BEFORE publishing any destination, then
    // commit with rollback so a runtime/sidecar failure never leaves mixed
    // generations.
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
                    if (const auto k_Ok = k_CheckUniqueAndNotDir(k_RtDst, "copy dev-shared-deps runtime"); !k_Ok)
                    {
                        return k_Ok;
                    }
                    auto rtStaged = TryStageExclusiveCopy(k_RtSrc, m_CopyTo, k_RtDst.filename().string(), "copy");
                    if (!rtStaged)
                    {
                        return std::unexpected(Project::Error("PKG0002", "cannot copy " + k_RtSrc.string() + " to " +
                                                                             k_RtDst.string() + ": " +
                                                                             rtStaged.error()));
                    }
                    if (!Agni::MatchesDevRuntime(k_Secret, *rtStaged, entry.m_Digest))
                    {
                        std::error_code ignored;
                        Fs::remove(*rtStaged, ignored);
                        return std::unexpected(
                            Project::Error("PKG0002", "cannot copy dev-shared-deps runtime: adjacent runtime "
                                                      "library '" +
                                                          entry.m_Filename + "' failed integrity verification"));
                    }
                    stagedArtifacts.emplace_back(std::move(*rtStaged), k_RtDst);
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
    if (const auto k_Ok = k_StageArtifact(destination, "copy output"); !k_Ok)
    {
        return k_Ok;
    }
    if (!header.empty())
    {
        if (const auto k_Ok = k_StageArtifact(Fs::path(header), "copy C header"); !k_Ok)
        {
            return k_Ok;
        }
    }
    const auto k_Ext = destination.extension();
    if (k_Ext == ".dll")
    {
        auto implib = destination;
        implib.replace_extension(".lib");
        if (const auto k_Ok = k_StageArtifact(implib, "copy import library"); !k_Ok)
        {
            return k_Ok;
        }
    }
    if (k_Ext == ".exe" || k_Ext == ".dll")
    {
        auto pdb = destination;
        pdb.replace_extension(".pdb");
        if (const auto k_Ok = k_StageArtifact(pdb, "copy PDB"); !k_Ok)
        {
            return k_Ok;
        }
    }
    if (m_Integration)
    {
        if (const auto k_Ok = m_Integration->TryDeploy(destination, m_CopyTo, copied); !k_Ok)
        {
            return k_Ok;
        }
    }
    // Back up every pre-existing destination before publishing the new set so
    // any publish failure (including runtime sidecars) restores the prior
    // usable generation intact.
    for (auto& staged : stagedArtifacts)
    {
        std::error_code stEc;
        const auto k_St = Fs::symlink_status(staged.m_DstFile, stEc);
        if (stEc && stEc != std::errc::no_such_file_or_directory)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot inspect copy destination " +
                                                                 staged.m_DstFile.string() + ": " + stEc.message()));
        }
        if (!stEc && Fs::is_directory(k_St))
        {
            return std::unexpected(
                Project::Error("PKG0002", "cannot replace directory at " + staged.m_DstFile.string()));
        }
        if (!stEc && Fs::exists(k_St))
        {
            auto backup = TryBackupExclusive(staged.m_DstFile);
            if (!backup)
            {
                return std::unexpected(Project::Error("PKG0002", backup.error()));
            }
            staged.m_Backup = std::move(*backup);
            staged.m_HadPrior = true;
            staged.m_BackupOwned = true;
        }
    }
    for (std::size_t idx = 0; idx < stagedArtifacts.size(); ++idx)
    {
        auto& staged = stagedArtifacts[idx];
        const Fs::path k_StagedPath = staged.m_Staged;
        staged.m_Staged.clear();
        if (const auto k_Pub = Agni::TryPublishFile(k_StagedPath, staged.m_DstFile); !k_Pub)
        {
            std::string errorMessage = k_Pub.error();
            for (std::size_t rollbackIdx = idx; rollbackIdx > 0; --rollbackIdx)
            {
                auto& prev = stagedArtifacts[rollbackIdx - 1];
                if (!prev.m_Published)
                {
                    continue;
                }
                if (prev.m_HadPrior)
                {
                    const Fs::path k_BackupPath = prev.m_Backup;
                    prev.m_Backup.clear();
                    prev.m_BackupOwned = false;
                    if (const auto k_Restore = Agni::TryPublishFile(k_BackupPath, prev.m_DstFile); !k_Restore)
                    {
                        errorMessage += "; rollback failed for " + prev.m_DstFile.string() + ": " + k_Restore.error();
                    }
                }
                else
                {
                    std::error_code rmEc;
                    Fs::remove(prev.m_DstFile, rmEc);
                }
                prev.m_Published = false;
            }
            return std::unexpected(Project::Error("PKG0002", errorMessage));
        }
        staged.m_Published = true;
    }
    for (const auto& staged : stagedArtifacts)
    {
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
