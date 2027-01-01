#include "link/DevDeps.hpp"

#include <algorithm>
#include <cstddef>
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

namespace
{
auto IsWindowsGnuTriple(std::string_view triple) -> bool
{
    return LinkInternal::AsciiIContains(triple, "windows-gnu") || LinkInternal::AsciiIContains(triple, "mingw");
}

void AppendGnuImplibArgs(std::vector<std::string>& extra, const Fs::path& implibPath)
{
    const std::string k_Implib = implibPath.generic_string();
    if (k_Implib.find(',') == std::string::npos)
    {
        extra.push_back("-Wl,--out-implib," + k_Implib);
    }
    else
    {
        extra.emplace_back("-Xlinker");
        extra.emplace_back("--out-implib");
        extra.emplace_back("-Xlinker");
        extra.push_back(k_Implib);
    }
}

void AppendGnuVendorSysLibs(std::vector<std::string>& extra)
{
    for (const std::string_view k_LibName : {"ws2_32", "advapi32", "bcrypt", "crypt32"})
    {
        const std::string k_DashL = "-l" + std::string(k_LibName);
        const std::string k_DotLib = std::string(k_LibName) + ".lib";
        if (std::none_of(extra.begin(), extra.end(),
                         [&](const std::string& a)
                         {
                             return a == k_DashL || LinkInternal::AsciiIContains(a, k_DotLib);
                         }))
        {
            extra.push_back(k_DashL);
        }
    }
}
} // namespace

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

    const bool k_GnuWindows = windowsOs && IsWindowsGnuTriple(input.m_Triple);
    const std::string k_Key32 = ToHex(DevDepsKey(secret, input)).substr(0, 32);
    const std::string k_DllName = windowsOs ? ("dev-deps-" + k_Key32 + ".dll") : ("libdevdeps-" + k_Key32 + ".so");
    const std::string k_LibExt = k_GnuWindows ? ".dll.a" : ".lib";
    const std::string k_LibName = windowsOs ? ("dev-deps-" + k_Key32 + k_LibExt) : std::string();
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
            if (const auto k_Expected = ParseDevDepsMeta(secret, k_Key32, k_MetaRead.m_Text);
                k_Expected && k_VerifyPair(*k_Expected))
            {
                std::error_code touchEc;
                Fs::last_write_time(k_MetaPath, Fs::file_time_type::clock::now(), touchEc);
                return DevDepsResult{k_DllPath,
                                     k_LibPath,
                                     k_Expected->m_Dll,
                                     true,
                                     input.m_IncludeRuntime,
                                     {},
                                     input.m_IncludeRuntime ? k_DllPath.stem().string() : std::string()};
            }
        }
    }

    // Cache miss: link into uniquely named temp files in `deps_dir` (putting
    // `suffix` BEFORE
    // `.lib` so lld-link's sibling `.exp` file is uniquely named per
    // process/invocation).
    const std::string k_Suffix = LinkInternal::BundleUniqueSuffix();
    const Fs::path k_StagedDll = k_DepsDir / ("." + k_Key32 + "-" + k_Suffix + (windowsOs ? ".dll" : ".so"));
    const Fs::path k_StagedLib = windowsOs ? (k_DepsDir / ("." + k_Key32 + "-" + k_Suffix + k_LibExt)) : Fs::path();
    const Fs::path k_StagedExp =
        (windowsOs && !k_GnuWindows) ? (k_DepsDir / ("." + k_Key32 + "-" + k_Suffix + ".exp")) : Fs::path();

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
        if (!windowsOs || k_GnuWindows)
        {
            dllInputs.emplace_back("--whole-archive");
        }
        for (const auto& v : input.m_VendorMembers)
        {
            dllInputs.push_back(v.m_Path.string());
        }
        if (!windowsOs || k_GnuWindows)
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
        if (k_GnuWindows)
        {
            dllInputs.push_back(k_DefPath.generic_string());
            AppendGnuImplibArgs(dllExtra, k_StagedLib);
            if (!ctorObjPath.empty())
            {
                dllExtra.emplace_back("-Wl,--undefined=agni_dev_deps_mark_exe_ctor");
            }
        }
        else
        {
            dllExtra.push_back("/DEF:" + k_DefPath.string());
            dllExtra.push_back("/IMPLIB:" + k_StagedLib.string());
            if (!ctorObjPath.empty())
            {
                dllExtra.emplace_back("/INCLUDE:agni_dev_deps_mark_exe_ctor");
            }
        }
    }
    else
    {
        dllExtra.push_back("-soname=" + k_DllName);
        dllExtra.emplace_back("--no-undefined");
    }
    const auto k_Tuned = k_GnuWindows ? ReleaseLinkArguments("linux", 0) : ReleaseLinkArguments(0);
    dllExtra.insert(dllExtra.end(), k_Tuned.begin(), k_Tuned.end());
    const auto k_ThreadArgs = LinkerThreadArguments((!windowsOs || k_GnuWindows) ? "linux" : "windows", linkThreads);
    dllExtra.insert(dllExtra.end(), k_ThreadArgs.begin(), k_ThreadArgs.end());
    if (windowsOs && !k_GnuWindows)
    {
        const auto k_CrtArgs = WindowsDevDepsDynamicCrtArgs();
        dllExtra.insert(dllExtra.end(), k_CrtArgs.begin(), k_CrtArgs.end());
    }
    dllExtra.insert(dllExtra.end(), systemLinkArgs.begin(), systemLinkArgs.end());
    if (windowsOs && !input.m_VendorMembers.empty())
    {
        if (k_GnuWindows)
        {
            AppendGnuVendorSysLibs(dllExtra);
        }
        else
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
    }

    const auto k_Cmd =
        SharedLinkCommand(dllInputs, k_StagedDll, stagingDir / ("dev-deps-" + k_Suffix + ".rsp"), dllExtra,
                          k_GnuWindows ? std::string_view(input.m_Triple) : std::string_view{});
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
        if (!k_StagedExp.empty())
        {
            Fs::remove(k_StagedExp, rmEc);
        }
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
    const std::string k_MetaText = FormatDevDepsMeta(secret, k_Key32, k_Meta);
    if (!k_MetaText.empty() && TryWriteWholeFile(k_StagedMeta, k_MetaText))
    {
        (void)LinkInternal::PublishBundleBestEffort(k_StagedMeta, k_MetaPath);
    }
    else
    {
        Fs::remove(k_StagedMeta, ec);
    }
    LinkInternal::TrimDevDepsCache(k_DepsDir, k_Key32);
    return DevDepsResult{k_DllPath,
                         k_LibPath,
                         k_Meta.m_Dll,
                         false,
                         input.m_IncludeRuntime,
                         {},
                         input.m_IncludeRuntime ? k_DllPath.stem().string() : std::string()};
}

auto PrepareDevDepsShardedWindows(const Digest& secret, const DevDepsKeyInput& combinedInput,
                                  const std::vector<DevDepsShardInput>& shards, const Fs::path& runtimeObj,
                                  const Fs::path& int128Archive, const std::vector<std::string>& systemLinkArgs,
                                  const Fs::path& cacheRoot, const Fs::path& stagingDir, StatIndex* statIndex,
                                  std::size_t linkThreads, std::size_t* spawnedLinkers) -> std::optional<DevDepsResult>
{
    if (spawnedLinkers != nullptr)
    {
        *spawnedLinkers = 0;
    }
    if (shards.size() < 2U || cacheRoot.empty() || !SharedLinkAvailable() || !ArchiveAvailable())
    {
        return std::nullopt;
    }
    for (const auto& shard : shards)
    {
        if (shard.m_ExportSymbols.empty() || shard.m_ExportSymbols.size() > k_DevDepsMaxExports)
        {
            return std::nullopt;
        }
    }
    const std::size_t k_Count = shards.size();
    std::size_t runtimeShardCount = 0;
    std::size_t runtimeShardIndex = k_Count;
    for (std::size_t s = 0; s < k_Count; ++s)
    {
        if (shards[s].m_IncludeRuntime)
        {
            ++runtimeShardCount;
            runtimeShardIndex = s;
        }
    }
    if ((combinedInput.m_IncludeRuntime && runtimeShardCount != 1U) ||
        (!combinedInput.m_IncludeRuntime && runtimeShardCount != 0U))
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

    const bool k_GnuWindows = IsWindowsGnuTriple(combinedInput.m_Triple);
    if (k_GnuWindows)
    {
        // Pass 1 uses MSVC `ImportLibFromDefCommand` (`lld-link /LIB /DEF:`), which cannot
        // run against a GNU/UCRT target; fall back cleanly to non-sharded / static linking.
        return std::nullopt;
    }
    const std::string k_LibExt = ".lib";
    const Digest k_BaseKey = DevDepsKey(secret, combinedInput);
    Hasher shardKeyHasher(secret);
    shardKeyHasher.Update("agni-dev-deps-shards-1\n");
    shardKeyHasher.Update(k_BaseKey.data(), k_BaseKey.size());
    shardKeyHasher.UpdateField(std::to_string(k_Count));
    shardKeyHasher.UpdateField(combinedInput.m_IncludeRuntime ? std::to_string(runtimeShardIndex) : "none");
    for (std::size_t s = 0; s < k_Count; ++s)
    {
        const auto& shard = shards[s];
        shardKeyHasher.UpdateField(std::to_string(s));
        shardKeyHasher.UpdateField(shard.m_IncludeRuntime ? "rt=1" : "rt=0");

        std::vector<StdBundleMember> stdSorted = shard.m_StdMembers;
        std::sort(stdSorted.begin(), stdSorted.end(),
                  [](const StdBundleMember& a, const StdBundleMember& b)
                  {
                      if (a.m_CguKey != b.m_CguKey)
                      {
                          return a.m_CguKey < b.m_CguKey;
                      }
                      return a.m_ProductDigest < b.m_ProductDigest;
                  });
        shardKeyHasher.UpdateField("std:" + std::to_string(stdSorted.size()));
        for (const auto& m : stdSorted)
        {
            shardKeyHasher.Update(m.m_CguKey.data(), m.m_CguKey.size());
            shardKeyHasher.Update(m.m_ProductDigest.data(), m.m_ProductDigest.size());
        }

        std::vector<DevDepsVendorMember> vendorSorted = shard.m_VendorMembers;
        std::sort(vendorSorted.begin(), vendorSorted.end(),
                  [](const DevDepsVendorMember& a, const DevDepsVendorMember& b)
                  {
                      if (a.m_Name != b.m_Name)
                      {
                          return a.m_Name < b.m_Name;
                      }
                      return a.m_RawDigest < b.m_RawDigest;
                  });
        shardKeyHasher.UpdateField("vendor:" + std::to_string(vendorSorted.size()));
        for (const auto& v : vendorSorted)
        {
            shardKeyHasher.UpdateField(v.m_Name);
            shardKeyHasher.UpdateField(v.m_RawDigest);
        }

        std::vector<std::string_view> exportsSorted(shard.m_ExportSymbols.begin(), shard.m_ExportSymbols.end());
        std::sort(exportsSorted.begin(), exportsSorted.end());
        exportsSorted.erase(std::unique(exportsSorted.begin(), exportsSorted.end()), exportsSorted.end());
        shardKeyHasher.UpdateField("exports:" + std::to_string(exportsSorted.size()));
        for (const std::string_view k_Sym : exportsSorted)
        {
            shardKeyHasher.UpdateField(k_Sym);
        }
    }
    const std::string k_Key32 = ToHex(shardKeyHasher.GetDigest()).substr(0, 32);
    std::vector<std::string> dllNames(k_Count);
    std::vector<Fs::path> dllPaths(k_Count);
    std::vector<Fs::path> libPaths(k_Count);
    std::vector<Fs::path> metaPaths(k_Count);
    std::string libName;
    for (std::size_t s = 0; s < k_Count; ++s)
    {
        const std::string k_Tag = k_Key32 + "-s" + std::to_string(s);
        dllNames[s] = "dev-deps-" + k_Tag + ".dll";
        libName = "dev-deps-";
        libName += k_Tag;
        libName += k_LibExt;
        const std::string k_MetaName = k_Tag + ".sha";
        if (!TryRequireNoLinks(k_DepsDir, Fs::path(dllNames[s]), "dev-deps shard library") ||
            !TryRequireNoLinks(k_DepsDir, Fs::path(libName), "dev-deps shard import library") ||
            !TryRequireNoLinks(k_DepsDir, Fs::path(k_MetaName), "dev-deps shard metadata"))
        {
            return std::nullopt;
        }
        dllPaths[s] = k_DepsDir / dllNames[s];
        libPaths[s] = k_DepsDir / libName;
        metaPaths[s] = k_DepsDir / k_MetaName;
    }

    const auto k_VerifyFile = [&](const Fs::path& path, const FileDigest& expected) -> bool
    {
        if (!QueryFileStat(path))
        {
            return false;
        }
        return MatchesCachedProduct(secret, statIndex, path, k_DevDepsMaxBytes, expected);
    };

    const std::string k_RuntimeDllStem =
        combinedInput.m_IncludeRuntime ? dllPaths[runtimeShardIndex].stem().string() : std::string();

    // Fast path: all shard metas and binaries match.
    bool allHit = true;
    std::vector<DevDepsMeta> hitMetas(k_Count);
    for (std::size_t s = 0; s < k_Count; ++s)
    {
        if (!QueryFileStat(metaPaths[s]))
        {
            allHit = false;
            break;
        }
        const auto k_Read = ReadBounded(metaPaths[s], k_DevDepsMaxMetaBytes);
        if (k_Read.m_Status != BoundedRead::Status::Ok)
        {
            allHit = false;
            break;
        }
        const std::string k_Tag = k_Key32 + "-s" + std::to_string(s);
        const auto k_Parsed = ParseDevDepsMeta(secret, k_Tag, k_Read.m_Text);
        if (!k_Parsed || k_Parsed->m_Implib.m_Size == 0 || !k_VerifyFile(dllPaths[s], k_Parsed->m_Dll) ||
            !k_VerifyFile(libPaths[s], k_Parsed->m_Implib))
        {
            allHit = false;
            break;
        }
        hitMetas[s] = *k_Parsed;
    }
    if (allHit)
    {
        const auto k_Now = Fs::file_time_type::clock::now();
        for (std::size_t s = 0; s < k_Count; ++s)
        {
            std::error_code touchEc;
            Fs::last_write_time(metaPaths[s], k_Now, touchEc);
        }
        DevDepsResult res{dllPaths[0], libPaths[0],     hitMetas[0].m_Dll, true, combinedInput.m_IncludeRuntime,
                          {},          k_RuntimeDllStem};
        res.m_ExtraShards.reserve(k_Count - 1U);
        for (std::size_t s = 1; s < k_Count; ++s)
        {
            res.m_ExtraShards.push_back(DevDepsShardArtifact{dllPaths[s], libPaths[s], hitMetas[s].m_Dll});
        }
        return res;
    }

    // Pass 1: write `.def` files and build pure import libraries via `lld-link /LIB /DEF:`
    // so mutual calls across shards resolve cleanly in Pass 2.
    const std::string k_Suffix = LinkInternal::BundleUniqueSuffix();
    std::vector<Fs::path> defPaths(k_Count);
    std::vector<Fs::path> preLibPaths(k_Count);
    std::vector<Fs::path> stagedDlls(k_Count);
    std::vector<Fs::path> stagedLibs(k_Count);
    std::vector<Fs::path> stagedExps(k_Count);
    const auto k_CleanupAll = [&]()
    {
        std::error_code rmEc;
        for (std::size_t s = 0; s < k_Count; ++s)
        {
            if (!stagedDlls[s].empty())
            {
                Fs::remove(stagedDlls[s], rmEc);
            }
            if (!stagedLibs[s].empty())
            {
                Fs::remove(stagedLibs[s], rmEc);
            }
            if (!stagedExps[s].empty())
            {
                Fs::remove(stagedExps[s], rmEc);
            }
        }
    };

    for (std::size_t s = 0; s < k_Count; ++s)
    {
        defPaths[s] = stagingDir / ("dev-deps-s" + std::to_string(s) + "-" + k_Suffix + ".def");
        preLibPaths[s] = stagingDir / ("dev-deps-s" + std::to_string(s) + "-" + k_Suffix + ".pre.lib");
        std::string stagedStem = ".";
        stagedStem += k_Key32;
        stagedStem += "-s";
        stagedStem += std::to_string(s);
        stagedStem += '-';
        stagedStem += k_Suffix;
        stagedDlls[s] = k_DepsDir / (stagedStem + ".dll");
        stagedLibs[s] = k_DepsDir / (stagedStem + k_LibExt);
        stagedExps[s] = k_GnuWindows ? Fs::path() : (k_DepsDir / (stagedStem + ".exp"));

        std::string defText = "LIBRARY \"" + dllNames[s] + "\"\nEXPORTS\n";
        for (const auto& sym : shards[s].m_ExportSymbols)
        {
            defText += "  \"";
            defText += sym;
            defText += "\"\n";
        }
        if (!TryWriteWholeFile(defPaths[s], defText))
        {
            k_CleanupAll();
            return std::nullopt;
        }
        const auto k_ImpCmd = ImportLibFromDefCommand(defPaths[s], combinedInput.m_Arch, preLibPaths[s]);
        if (!k_ImpCmd)
        {
            k_CleanupAll();
            return std::nullopt;
        }
        if (spawnedLinkers != nullptr)
        {
            ++(*spawnedLinkers);
        }
        const auto k_ImpRes =
            TryCaptureProcess(*k_ImpCmd, 1U << 20U, false, 0, nullptr, nullptr, nullptr, nullptr, true);
        if (!k_ImpRes || k_ImpRes->m_ExitCode != 0)
        {
            k_CleanupAll();
            return std::nullopt;
        }
    }

    // Pass 2: link each shard DLL against its own objects + every other shard's `.pre.lib`.
    Fs::path ctorObjPath;
    if (combinedInput.m_IncludeRuntime && combinedInput.m_Arch == "x86_64")
    {
        ctorObjPath = stagingDir / ("dev-deps-mark-exe-" + k_Suffix + ".obj");
        if (!TryWriteWholeFile(ctorObjPath, LinkInternal::MakeWindowsMarkExecutableCtorObj()))
        {
            k_CleanupAll();
            return std::nullopt;
        }
    }

    std::vector<DevDepsMeta> builtMetas(k_Count);
    for (std::size_t s = 0; s < k_Count; ++s)
    {
        const auto& shard = shards[s];
        std::vector<std::string> dllInputs;
        dllInputs.reserve(shard.m_StdMembers.size() + shard.m_VendorMembers.size() + k_Count + 4U);
        for (const auto& m : shard.m_StdMembers)
        {
            dllInputs.push_back(m.m_Path.string());
        }
        if (shard.m_IncludeRuntime && !runtimeObj.empty())
        {
            dllInputs.push_back(runtimeObj.string());
            if (!ctorObjPath.empty())
            {
                dllInputs.push_back(ctorObjPath.string());
            }
        }
        for (const auto& v : shard.m_VendorMembers)
        {
            dllInputs.push_back(v.m_Path.string());
        }
        if (!int128Archive.empty())
        {
            dllInputs.push_back(int128Archive.string());
        }
        for (std::size_t other = 0; other < k_Count; ++other)
        {
            if (other != s)
            {
                dllInputs.push_back(preLibPaths[other].string());
            }
        }

        std::vector<std::string> dllExtra;
        if (k_GnuWindows)
        {
            dllInputs.push_back(defPaths[s].generic_string());
            AppendGnuImplibArgs(dllExtra, stagedLibs[s]);
            if (shard.m_IncludeRuntime && !ctorObjPath.empty())
            {
                dllExtra.emplace_back("-Wl,--undefined=agni_dev_deps_mark_exe_ctor");
            }
        }
        else
        {
            dllExtra.push_back("/DEF:" + defPaths[s].string());
            dllExtra.push_back("/IMPLIB:" + stagedLibs[s].string());
            if (shard.m_IncludeRuntime && !ctorObjPath.empty())
            {
                dllExtra.emplace_back("/INCLUDE:agni_dev_deps_mark_exe_ctor");
            }
        }
        const auto k_Tuned = k_GnuWindows ? ReleaseLinkArguments("linux", 0) : ReleaseLinkArguments(0);
        dllExtra.insert(dllExtra.end(), k_Tuned.begin(), k_Tuned.end());
        const auto k_ThreadArgs = LinkerThreadArguments(k_GnuWindows ? "linux" : "windows", linkThreads);
        dllExtra.insert(dllExtra.end(), k_ThreadArgs.begin(), k_ThreadArgs.end());
        if (!k_GnuWindows)
        {
            const auto k_CrtArgs = WindowsDevDepsDynamicCrtArgs();
            dllExtra.insert(dllExtra.end(), k_CrtArgs.begin(), k_CrtArgs.end());
        }
        dllExtra.insert(dllExtra.end(), systemLinkArgs.begin(), systemLinkArgs.end());
        if (!shard.m_VendorMembers.empty())
        {
            if (k_GnuWindows)
            {
                AppendGnuVendorSysLibs(dllExtra);
            }
            else
            {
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
        }

        const auto k_Cmd = SharedLinkCommand(
            dllInputs, stagedDlls[s], stagingDir / ("dev-deps-s" + std::to_string(s) + "-" + k_Suffix + ".rsp"),
            dllExtra, k_GnuWindows ? std::string_view(combinedInput.m_Triple) : std::string_view{});
        if (!k_Cmd)
        {
            k_CleanupAll();
            return std::nullopt;
        }
        if (spawnedLinkers != nullptr)
        {
            ++(*spawnedLinkers);
        }
        const auto k_LinkRes = TryCaptureProcess(*k_Cmd, 1U << 20U, false, 0, nullptr, nullptr, nullptr, nullptr, true);
        if (!k_LinkRes || k_LinkRes->m_ExitCode != 0)
        {
            k_CleanupAll();
            return std::nullopt;
        }
        const auto k_DllDig = FileProductDigest(secret, stagedDlls[s], k_DevDepsMaxBytes);
        const auto k_LibDig = FileProductDigest(secret, stagedLibs[s], k_DevDepsMaxBytes);
        if (!k_DllDig || k_DllDig->m_Size == 0 || !k_LibDig || k_LibDig->m_Size == 0)
        {
            k_CleanupAll();
            return std::nullopt;
        }
        std::error_code rmEc;
        if (!stagedExps[s].empty())
        {
            Fs::remove(stagedExps[s], rmEc);
        }
        builtMetas[s] = DevDepsMeta{*k_DllDig, *k_LibDig};
    }

    for (std::size_t s = 0; s < k_Count; ++s)
    {
        if (!LinkInternal::PublishBundleBestEffort(stagedDlls[s], dllPaths[s]) &&
            !k_VerifyFile(dllPaths[s], builtMetas[s].m_Dll))
        {
            k_CleanupAll();
            return std::nullopt;
        }
        if (!LinkInternal::PublishBundleBestEffort(stagedLibs[s], libPaths[s]) &&
            !k_VerifyFile(libPaths[s], builtMetas[s].m_Implib))
        {
            k_CleanupAll();
            return std::nullopt;
        }
        std::string metaStem = ".";
        metaStem += k_Key32;
        metaStem += "-s";
        metaStem += std::to_string(s);
        metaStem += ".sha.tmp-";
        metaStem += k_Suffix;
        const Fs::path k_StagedMeta = k_DepsDir / metaStem;
        const std::string k_Tag = k_Key32 + "-s" + std::to_string(s);
        const std::string k_MetaText = FormatDevDepsMeta(secret, k_Tag, builtMetas[s]);
        if (!k_MetaText.empty() && TryWriteWholeFile(k_StagedMeta, k_MetaText))
        {
            (void)LinkInternal::PublishBundleBestEffort(k_StagedMeta, metaPaths[s]);
        }
        else
        {
            Fs::remove(k_StagedMeta, ec);
        }
    }

    LinkInternal::TrimDevDepsCache(k_DepsDir, k_Key32);
    DevDepsResult res{dllPaths[0], libPaths[0],     builtMetas[0].m_Dll, false, combinedInput.m_IncludeRuntime,
                      {},          k_RuntimeDllStem};
    res.m_ExtraShards.reserve(k_Count - 1U);
    for (std::size_t s = 1; s < k_Count; ++s)
    {
        res.m_ExtraShards.push_back(DevDepsShardArtifact{dllPaths[s], libPaths[s], builtMetas[s].m_Dll});
    }
    return res;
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
