#include "link/DevDeps.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/Products.hpp"
#include "link/CacheFiles.hpp"
#include "link/DevPartition.hpp"
#include "link/DevRetention.hpp"
#include "link/FlagMatch.hpp"
#include "link/LinkOptions.hpp"
#include "link/LinkPlan.hpp"
#include "link/StdBundle.hpp"
#include "link/WindowsCtor.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

auto PrepareDevDeps(const Digest& secret, const DevDepsKeyInput& input, const std::vector<std::string>& exportSymbols,
                    const Fs::path& runtimeObj, const Fs::path& int128Archive,
                    const std::vector<std::string>& systemLinkArgs, const Fs::path& cacheRoot,
                    const Fs::path& stagingDir, StatIndex* statIndex, bool windowsOs, std::size_t linkThreads,
                    bool* spawnedLinker) -> std::optional<DevDepsResult>
{
    if (spawnedLinker)
    {
        *spawnedLinker = false;
    }
    if (cacheRoot.empty() || !SharedLinkAvailable())
    {
        return std::nullopt;
    }
    const std::size_t k_MinMembers = input.m_HasDepPackages ? 1 : k_StdBundleMinObjects;
    if (input.m_VendorMembers.empty() && input.m_StdMembers.size() < k_MinMembers)
    {
        return std::nullopt;
    }
    if (windowsOs && (exportSymbols.empty() || exportSymbols.size() > k_DevDepsMaxExports))
    {
        return std::nullopt;
    }

    if (!TryRequireNoLinks(cacheRoot, Fs::path("dev-deps"), "dev-deps cache directory"))
    {
        return std::nullopt;
    }
    const Fs::path k_DepsDir = cacheRoot / "dev-deps";
    std::error_code ec;
    const auto k_DirSt = Fs::symlink_status(k_DepsDir, ec);
    if (!ec && Fs::exists(k_DirSt) && !Fs::is_directory(k_DirSt))
    {
        return std::nullopt;
    }
    if (ec || !Fs::exists(k_DirSt))
    {
        ec.clear();
        Fs::create_directories(k_DepsDir, ec);
        if (ec)
        {
            return std::nullopt;
        }
    }
    if (!TryRequireNoLinks(cacheRoot, Fs::path("dev-deps"), "dev-deps cache directory"))
    {
        return std::nullopt;
    }

    const std::string k_Key32 = ToHex(DevDepsKey(secret, input)).substr(0, 32);
    const std::string k_DllName = windowsOs ? ("dev-deps-" + k_Key32 + ".dll") : ("libdevdeps-" + k_Key32 + ".so");
    const std::string k_LibName = windowsOs ? ("dev-deps-" + k_Key32 + ".lib") : std::string();
    const std::string k_MetaName = k_Key32 + ".sha";

    if (!TryRequireNoLinks(k_DepsDir, Fs::path(k_DllName), "dev-deps shared library") ||
        (windowsOs && !TryRequireNoLinks(k_DepsDir, Fs::path(k_LibName), "dev-deps import library")) ||
        !TryRequireNoLinks(k_DepsDir, Fs::path(k_MetaName), "dev-deps metadata file"))
    {
        return std::nullopt;
    }

    const Fs::path k_DllPath = k_DepsDir / k_DllName;
    const Fs::path k_LibPath = windowsOs ? (k_DepsDir / k_LibName) : k_DllPath;
    const Fs::path k_MetaPath = k_DepsDir / k_MetaName;

    auto verifyFile = [&](const Fs::path& path, const FileDigest& expected) -> bool
    {
        if (!QueryFileStat(path))
        {
            return false;
        }

        return MatchesCachedProduct(secret, statIndex, path, k_DevDepsMaxBytes, expected);
    };
    const auto k_VerifyPair = [&](const DevDepsMeta& expected) -> bool
    {
        if (!verifyFile(k_DllPath, expected.m_Dll))
        {
            return false;
        }
        if (windowsOs)
        {
            if (expected.m_Implib.m_Size == 0 || !verifyFile(k_LibPath, expected.m_Implib))
            {
                return false;
            }
        }
        return true;
    };

    if (QueryFileStat(k_MetaPath))
    {
        const auto k_MetaRead = ReadBounded(k_MetaPath, k_DevDepsMaxMetaBytes);
        if (k_MetaRead.m_Status == BoundedRead::Status::Ok)
        {
            if (const auto k_Expected = ParseDevDepsMeta(secret, k_MetaRead.m_Text);
                k_Expected && k_VerifyPair(*k_Expected))
            {
                std::error_code touchEc;
                Fs::last_write_time(k_MetaPath, Fs::file_time_type::clock::now(), touchEc);
                return DevDepsResult{k_DllPath, k_LibPath, k_Expected->m_Dll, true, input.m_IncludeRuntime};
            }
        }
    }

    // Cache miss: link into uniquely named temp files in `deps_dir` (putting
    // `suffix` BEFORE
    // `.lib` so lld-link's sibling `.exp` file is uniquely named per
    // process/invocation).
    const std::string k_Suffix = LinkInternal::BundleUniqueSuffix();
    const Fs::path k_StagedDll = k_DepsDir / ("." + k_Key32 + "-" + k_Suffix + (windowsOs ? ".dll" : ".so"));
    const Fs::path k_StagedLib = windowsOs ? (k_DepsDir / ("." + k_Key32 + "-" + k_Suffix + ".lib")) : Fs::path();
    const Fs::path k_StagedExp = windowsOs ? (k_DepsDir / ("." + k_Key32 + "-" + k_Suffix + ".exp")) : Fs::path();

    const auto k_CleanupStaged = [&]()
    {
        std::error_code rmEc;
        Fs::remove(k_StagedDll, rmEc);
        if (!k_StagedLib.empty())
        {
            Fs::remove(k_StagedLib, rmEc);
        }
        if (!k_StagedExp.empty())
        {
            Fs::remove(k_StagedExp, rmEc);
        }
    };

    std::vector<std::string> dllInputs;
    dllInputs.reserve(input.m_StdMembers.size() + input.m_VendorMembers.size() + 8);
    for (const auto& m : input.m_StdMembers)
    {
        dllInputs.push_back(m.m_Path.string());
    }
    if (input.m_IncludeRuntime && !runtimeObj.empty())
    {
        dllInputs.push_back(runtimeObj.string());
    }
    Fs::path ctorObjPath;
    if (windowsOs && input.m_IncludeRuntime && input.m_Arch == "x86_64")
    {
        ctorObjPath = stagingDir / ("dev-deps-mark-exe-" + k_Suffix + ".obj");
        if (!TryWriteWholeFile(ctorObjPath, LinkInternal::MakeWindowsMarkExecutableCtorObj()))
        {
            return std::nullopt;
        }
        dllInputs.push_back(ctorObjPath.string());
    }
    if (!input.m_VendorMembers.empty())
    {
        if (!windowsOs)
        {
            dllInputs.emplace_back("--whole-archive");
        }
        for (const auto& v : input.m_VendorMembers)
        {
            dllInputs.push_back(v.m_Path.string());
        }
        if (!windowsOs)
        {
            dllInputs.emplace_back("--no-whole-archive");
        }
    }
    if (!int128Archive.empty())
    {
        dllInputs.push_back(int128Archive.string());
    }

    std::vector<std::string> dllExtra;
    if (windowsOs)
    {
        const Fs::path k_DefPath = stagingDir / ("dev-deps-" + k_Suffix + ".def");
        std::string defText = "LIBRARY \"" + k_DllName + "\"\nEXPORTS\n";
        for (const auto& sym : exportSymbols)
        {
            defText += "  \"";
            defText += sym;
            defText += "\"\n";
        }
        if (!TryWriteWholeFile(k_DefPath, defText))
        {
            return std::nullopt;
        }
        dllExtra.push_back("/DEF:" + k_DefPath.string());
        dllExtra.push_back("/IMPLIB:" + k_StagedLib.string());
        if (!ctorObjPath.empty())
        {
            dllExtra.emplace_back("/INCLUDE:agni_dev_deps_mark_exe_ctor");
        }
    }
    else
    {
        dllExtra.push_back("-soname=" + k_DllName);
        dllExtra.emplace_back("--no-undefined");
    }
    const auto k_Tuned = ReleaseLinkArguments(0);
    dllExtra.insert(dllExtra.end(), k_Tuned.begin(), k_Tuned.end());
    const auto k_ThreadArgs = LinkerThreadArguments(windowsOs ? "windows" : "linux", linkThreads);
    dllExtra.insert(dllExtra.end(), k_ThreadArgs.begin(), k_ThreadArgs.end());
    if (windowsOs)
    {
        const auto k_CrtArgs = WindowsDevDepsDynamicCrtArgs();
        dllExtra.insert(dllExtra.end(), k_CrtArgs.begin(), k_CrtArgs.end());
    }
    dllExtra.insert(dllExtra.end(), systemLinkArgs.begin(), systemLinkArgs.end());
    if (windowsOs && !input.m_VendorMembers.empty())
    {
        // Exporting all code symbols of a vendored C archive (e.g. aws-lc socket
        // BIOs) can pull archive members that import standard Windows SDK
        // libraries beyond what the user's current call graph reached; import
        // libs add zero overhead when unreferenced.
        for (const char* sdkLib : {"ws2_32.lib", "advapi32.lib", "bcrypt.lib", "crypt32.lib"})
        {
            if (std::none_of(dllExtra.begin(), dllExtra.end(),
                             [&](const std::string& a)
                             {
                                 return LinkInternal::AsciiIContains(a, sdkLib);
                             }))
            {
                dllExtra.emplace_back(sdkLib);
            }
        }
    }

    const auto k_Cmd =
        SharedLinkCommand(dllInputs, k_StagedDll, stagingDir / ("dev-deps-" + k_Suffix + ".rsp"), dllExtra);
    if (!k_Cmd)
    {
        return std::nullopt;
    }
    if (spawnedLinker)
    {
        *spawnedLinker = true;
    }
    const auto k_LinkRes = TryCaptureProcess(*k_Cmd, 1U << 20U, false, 0, nullptr, nullptr, nullptr, nullptr, true);
    if (!k_LinkRes || k_LinkRes->m_ExitCode != 0)
    {
        k_CleanupStaged();
        return std::nullopt;
    }
    const auto k_DllDigest = FileProductDigest(secret, k_StagedDll, k_DevDepsMaxBytes);
    if (!k_DllDigest || k_DllDigest->m_Size == 0)
    {
        k_CleanupStaged();
        return std::nullopt;
    }
    FileDigest libDigest{};
    if (windowsOs)
    {
        const auto k_Ld = FileProductDigest(secret, k_StagedLib, k_DevDepsMaxBytes);
        if (!k_Ld || k_Ld->m_Size == 0)
        {
            k_CleanupStaged();
            return std::nullopt;
        }
        libDigest = *k_Ld;
        std::error_code rmEc;
        Fs::remove(k_StagedExp, rmEc);
    }
    const DevDepsMeta k_Meta{*k_DllDigest, libDigest};
    if (!LinkInternal::PublishBundleBestEffort(k_StagedDll, k_DllPath))
    {
        if (!verifyFile(k_DllPath, k_Meta.m_Dll))
        {
            k_CleanupStaged();
            return std::nullopt;
        }
    }
    if (windowsOs)
    {
        if (!LinkInternal::PublishBundleBestEffort(k_StagedLib, k_LibPath))
        {
            if (!verifyFile(k_LibPath, k_Meta.m_Implib))
            {
                k_CleanupStaged();
                return std::nullopt;
            }
        }
    }
    const Fs::path k_StagedMeta = k_DepsDir / ("." + k_Key32 + ".sha.tmp-" + k_Suffix);
    if (TryWriteWholeFile(k_StagedMeta, FormatDevDepsMeta(secret, k_Meta)))
    {
        (void)LinkInternal::PublishBundleBestEffort(k_StagedMeta, k_MetaPath);
    }
    else
    {
        Fs::remove(k_StagedMeta, ec);
    }
    LinkInternal::TrimDevDepsCache(k_DepsDir, k_Key32);
    return DevDepsResult{k_DllPath, k_LibPath, k_Meta.m_Dll, false, input.m_IncludeRuntime};
}

auto WindowsDevDepsDynamicCrtArgs() -> std::vector<std::string>
{
    return {
        "/NODEFAULTLIB:libcmt",
        "/NODEFAULTLIB:libcmtd",
        "/NODEFAULTLIB:libvcruntime",
        "/NODEFAULTLIB:libvcruntimed",
        "/NODEFAULTLIB:libucrt",
        "/NODEFAULTLIB:libucrtd",
        "msvcrt.lib",
        "vcruntime.lib",
        "ucrt.lib",
    };
}

} // namespace Agni
