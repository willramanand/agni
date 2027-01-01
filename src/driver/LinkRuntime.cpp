#include "driver/LinkRuntime.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>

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
#include <unistd.h>
#endif

#include "cache/Products.hpp"
#include "cache/StatIndex.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/CacheState.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/LinkDemands.hpp"
#include "driver/LinkStaging.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "platform/VendorCatalog.hpp"
#include "source/SourceFile.hpp"
#include "StageTimer.hpp"
#include "Target.hpp"

namespace Agni
{
namespace Fs = std::filesystem;
namespace
{
// The embedded runtime + builtins archive: reused content-addressed from
// `<cache_root>/embedded-runtime/` when persistent incremental caching is
// active (never `<cache_root>/runtime/`, verified via `require_no_links` +
// `stat_index` or streaming BLAKE3, atomic temp+publish on miss), falling back
// to private staging.

auto TryWriteExclusiveTemp(const Fs::path& path, std::string_view bytes, bool& alreadyExists) -> bool
{
    alreadyExists = false;
#ifdef _WIN32
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        const DWORD k_Err = GetLastError();
        alreadyExists = (k_Err == ERROR_FILE_EXISTS || k_Err == ERROR_ALREADY_EXISTS);
        return false;
    }
    std::size_t total = 0;
    bool written = true;
    while (written && total < bytes.size())
    {
        DWORD chunk = 0;
        const auto k_Request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - total, 1U << 20U));
        written = WriteFile(file, bytes.data() + total, k_Request, &chunk, nullptr) && chunk != 0;
        total += chunk;
    }
    written = CloseHandle(file) && written;
#else
    int file = -1;
    do
    {
        file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    } while (file < 0 && errno == EINTR);
    if (file < 0)
    {
        alreadyExists = (errno == EEXIST);
        return false;
    }
    std::size_t total = 0;
    bool written = true;
    while (written && total < bytes.size())
    {
        const auto k_Chunk = ::write(file, bytes.data() + total, bytes.size() - total);
        if (k_Chunk < 0 && errno == EINTR)
        {
            continue;
        }
        written = k_Chunk > 0;
        total += written ? static_cast<std::size_t>(k_Chunk) : 0;
    }
    written = ::close(file) == 0 && written;
#endif
    if (!written)
    {
        // We created this file exclusively; remove our partial entry.
        std::error_code ignored;
        Fs::remove(path, ignored);
        return false;
    }
    return true;
}

auto Materialize(const Fs::path& root, StatIndex& statIndex, bool usePersistentLinkCache,
                 const Fs::path& stagedFallback, const std::string& cachedName, std::string_view bytes,
                 const std::string& expectedFp, Source& source) -> Fs::path
{
    if (usePersistentLinkCache)
    {
        struct OwnedTemp
        {
            Fs::path m_Path;
            OwnedTemp() = default;
            OwnedTemp(const OwnedTemp&) = delete;
            auto operator=(const OwnedTemp&) -> OwnedTemp& = delete;
            OwnedTemp(OwnedTemp&&) = delete;
            auto operator=(OwnedTemp&&) -> OwnedTemp& = delete;
            ~OwnedTemp()
            {
                if (!m_Path.empty())
                {
                    std::error_code ignored;
                    Fs::remove(m_Path, ignored);
                }
            }
        };
        std::error_code ec;
        if (TryRequireNoLinks(root, Fs::path("embedded-runtime"), "embedded runtime cache directory"))
        {
            const Fs::path k_RtDir = root / "embedded-runtime";
            const auto k_DirSt = Fs::symlink_status(k_RtDir, ec);
            const bool k_NotDir = !ec && Fs::exists(k_DirSt) && !Fs::is_directory(k_DirSt);
            if (!k_NotDir)
            {
                if (ec || !Fs::exists(k_DirSt))
                {
                    ec.clear();
                    Fs::create_directories(k_RtDir, ec);
                }
                if (!ec && TryRequireNoLinks(root, Fs::path("embedded-runtime"), "embedded runtime cache directory") &&
                    TryRequireNoLinks(k_RtDir, Fs::path(cachedName), "embedded runtime cache file"))
                {
                    const Fs::path k_Cached = k_RtDir / cachedName;
                    const auto k_Verified = [&]()
                    {
                        if (!QueryFileStat(k_Cached))
                        {
                            return false;
                        }
                        const auto k_Actual = statIndex.RawFingerprintOf(k_Cached, bytes.size() + 1);
                        return k_Actual && *k_Actual == expectedFp;
                    };
                    if (k_Verified())
                    {
                        return k_Cached;
                    }
                    OwnedTemp ownedTmp;
                    std::random_device random;
                    for (std::size_t attempt = 0; attempt < 32; ++attempt)
                    {
                        const Fs::path k_Candidate = k_RtDir / ("." + cachedName + ".tmp-" + UniqueStagingSuffix() +
                                                                "-" + std::to_string(random()));
                        bool alreadyExists = false;
                        if (TryWriteExclusiveTemp(k_Candidate, bytes, alreadyExists))
                        {
                            ownedTmp.m_Path = k_Candidate;
                            break;
                        }
                        if (!alreadyExists)
                        {
                            break;
                        }
                    }
                    if (!ownedTmp.m_Path.empty())
                    {
                        if (TryPublishFile(ownedTmp.m_Path, k_Cached))
                        {
                            ownedTmp.m_Path.clear();
                            return k_Cached;
                        }
                        // TryPublishFile already unlinks ownedTmp.m_Path on failure.
                        ownedTmp.m_Path.clear();
                        if (k_Verified())
                        {
                            return k_Cached;
                        }
                    }
                }
            }
        }
    }
    if (auto wr = TryWriteWholeFile(stagedFallback, bytes); !wr)
    {
        RecordFailure(source, Diagnostic{"E9000", wr.error(), {0, 0}, source.Locate({0, 0})});
        return {};
    }
    return stagedFallback;
}
} // namespace

LinkRuntime::LinkRuntime(const FileRequest& fileRequest, const FilePlan& filePlan, const BuildIdentity& buildIdentity,
                         CacheState& cacheState, const ProgramLinkDemands& linkDemands, Source& source,
                         const Fs::path& stagedRuntime, const Fs::path& stagedInt128, bool usePersistentLinkCache)
{
    const auto& vendorNeeded = linkDemands.m_VendorNeeded;
    StageScope runtimeStage("runtime_stage");
    m_LinkedRuntime = !filePlan.m_ExternalRuntimePath.empty()
                          ? filePlan.m_ExternalRuntimePath
                          : Materialize(fileRequest.m_CacheRoot, cacheState.m_StatIndex, usePersistentLinkCache,
                                        stagedRuntime, "rt-" + buildIdentity.m_RuntimeFp + ".o",
                                        filePlan.m_RuntimeBytes, buildIdentity.m_RuntimeFp, source);
    if (m_LinkedRuntime.empty())
    {
        m_Ok = false;
        return;
    }
    // Vendored C (history.md#vendored-c step 6 slice 2, D-C35): the used modules'
    // `links` closure, every library before its deps, each archive once, after
    // the objects that call them and before the 128-bit helpers. No vendored
    // module -> nothing added and no file access, so the line is byte-identical
    // to a build without vendored C.
    if (!vendorNeeded.empty())
    {
        const std::string_view k_TargetName = filePlan.m_Selected->m_Name;
        if (filePlan.m_VerifiedSdk)
        {
            m_VendorDir = filePlan.m_VerifiedSdk->m_Root / "vendor";
            const std::string k_Provider = !filePlan.m_VerifiedSdk->m_Manifest.m_Id.empty()
                                               ? ("sdk:" + filePlan.m_VerifiedSdk->m_Manifest.m_Id)
                                               : ("sdk:" + filePlan.m_VerifiedSdk->m_Root.string());
            const std::string_view k_ExpectedTriple = filePlan.m_Triple
                                                          ? std::string_view(filePlan.m_Triple)
                                                          : std::string_view(filePlan.m_Selected->m_LlvmTriple);
            const std::string_view k_ExpectedAbi =
                filePlan.m_Selected->m_Abi ? std::string_view(filePlan.m_Selected->m_Abi) : std::string_view{};
            m_Vendored = VendorLinkInputsStrict(vendorNeeded, m_VendorDir, k_TargetName, k_ExpectedTriple,
                                                k_ExpectedAbi, k_Provider);
        }
        else
        {
            const auto k_VendorDirRes = TryVendorRoot(k_TargetName);
            if (!k_VendorDirRes)
            {
                RecordFailure(source, Diagnostic{"E9000", k_VendorDirRes.error(), {0, 0}, source.Locate({0, 0})});
                m_Ok = false;
                return;
            }
            m_VendorDir = *k_VendorDirRes;
            m_Vendored = VendorLinkInputs(vendorNeeded, m_VendorDir, filePlan.m_Selected->m_Name);
        }
    }
    else
    {
        m_VendorDir.clear();
        m_Vendored = {};
    }
    if (!m_Vendored.m_Error.empty())
    {
        RecordFailure(
            source,
            Diagnostic{"E9002", "cannot link vendored C: " + m_Vendored.m_Error, {0, 0}, source.Locate({0, 0})});
        m_Ok = false;
        return;
    }
    // R1d step 2 (D531): the 128-bit helpers, after every object that may call
    // them (an archive resolves only earlier references) and before the
    // toolchain's own libraries, so ours win over libgcc / clang_rt.
    m_LinkedInt128 = !filePlan.m_ExternalBuiltinsPath.empty()
                         ? filePlan.m_ExternalBuiltinsPath
                         : Materialize(fileRequest.m_CacheRoot, cacheState.m_StatIndex, usePersistentLinkCache,
                                       stagedInt128, "builtins-" + buildIdentity.m_Int128Fp + ".a",
                                       filePlan.m_Int128Bytes, buildIdentity.m_Int128Fp, source);
    if (m_LinkedInt128.empty())
    {
        m_Ok = false;
        return;
    }
    runtimeStage.Stop();

    // L5.1b: OS import libraries from reached `@link::library` externs plus any
    // OS system libraries required by linked vendored C static archives, once
    // each, unless
    // `--link-lib` already named them.
    const auto k_AddSystemLink = [&](std::string_view system)
    {
        if (std::find(fileRequest.m_LinkLibraries.begin(), fileRequest.m_LinkLibraries.end(), system) ==
                fileRequest.m_LinkLibraries.end() &&
            std::find(m_SystemLinks.begin(), m_SystemLinks.end(), system) == m_SystemLinks.end())
        {
            m_SystemLinks.emplace_back(system);
            m_SystemLinkArgs.push_back(LinkLibraryArgument(*filePlan.m_Selected, system));
        }
    };
    for (const auto& system : linkDemands.m_SystemLinks)
    {
        k_AddSystemLink(system);
    }
    for (const auto& vlib : m_Vendored.m_Libs)
    {
        for (const auto k_System : VendorArchiveSystemLinks(vlib, filePlan.m_Selected->m_Os))
        {
            k_AddSystemLink(k_System);
        }
    }
}
} // namespace Agni
