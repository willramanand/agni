#include "link/StdBundle.hpp"

#include <algorithm>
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
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

auto PrepareStdBundle(const Digest& secret, std::string_view triple, std::string_view arch,
                      std::vector<StdBundleMember> members, const Fs::path& cacheRoot, const Fs::path& stagingOutput,
                      StatIndex* statIndex, bool coffIndexed, bool* cacheHit) -> std::optional<Fs::path>
{
    if (cacheHit)
    {
        *cacheHit = false;
    }
    if (members.size() < k_StdBundleMinObjects)
    {
        return std::nullopt;
    }
    if (const auto k_BundleEnv = TryEnvironmentValue("AGNI_INTERNAL_STD_BUNDLE"); k_BundleEnv && *k_BundleEnv == "off")
    {
        return std::nullopt;
    }
    std::sort(members.begin(), members.end(),
              [](const StdBundleMember& a, const StdBundleMember& b)
              {
                  if (a.m_CguKey != b.m_CguKey)
                  {
                      return a.m_CguKey < b.m_CguKey;
                  }
                  return a.m_ProductDigest < b.m_ProductDigest;
              });
    if (cacheRoot.empty())
    {
        if (!WriteStdBundleArchive(secret, members, stagingOutput, coffIndexed))
        {
            std::error_code ec;
            Fs::remove(stagingOutput, ec);
            return std::nullopt;
        }
        return stagingOutput;
    }

    if (!TryRequireNoLinks(cacheRoot, Fs::path("bundles"), "bundle cache directory"))
    {
        return std::nullopt;
    }
    const Fs::path k_BundlesDir = cacheRoot / "bundles";
    std::error_code ec;
    const auto k_DirSt = Fs::symlink_status(k_BundlesDir, ec);
    if (!ec && Fs::exists(k_DirSt) && !Fs::is_directory(k_DirSt))
    {
        return std::nullopt;
    }
    if (ec || !Fs::exists(k_DirSt))
    {
        ec.clear();
        Fs::create_directories(k_BundlesDir, ec);
        if (ec)
        {
            return std::nullopt;
        }
    }
    if (!TryRequireNoLinks(cacheRoot, Fs::path("bundles"), "bundle cache directory"))
    {
        return std::nullopt;
    }

    const std::string k_Hex = ToHex(StdBundleKey(secret, triple, arch, members));
    const std::string k_BundleName = k_Hex + (coffIndexed ? ".lib" : ".a");
    const std::string k_MetaName = k_Hex + ".sha";
    if (!TryRequireNoLinks(k_BundlesDir, Fs::path(k_BundleName), "bundle cache file") ||
        !TryRequireNoLinks(k_BundlesDir, Fs::path(k_MetaName), "bundle metadata file"))
    {
        return std::nullopt;
    }
    Fs::path bundlePath = k_BundlesDir / k_BundleName;
    const Fs::path k_MetaPath = k_BundlesDir / k_MetaName;

    const auto k_VerifyExisting = [&](const FileDigest& expected) -> bool
    {
        if (!QueryFileStat(bundlePath))
        {
            return false;
        }

        return MatchesCachedProduct(secret, statIndex, bundlePath, k_StdBundleMaxBytes, expected);
    };

    if (QueryFileStat(k_MetaPath))
    {
        const auto k_MetaRead = ReadBounded(k_MetaPath, k_StdBundleMaxMetaBytes);
        if (k_MetaRead.m_Status == BoundedRead::Status::Ok)
        {
            if (const auto k_Expected = ParseStdBundleMeta(secret, k_Hex, k_MetaRead.m_Text);
                k_Expected && k_VerifyExisting(*k_Expected))
            {
                if (cacheHit)
                {
                    *cacheHit = true;
                }
                return bundlePath;
            }
        }
    }

    const std::string k_Suffix = LinkInternal::BundleUniqueSuffix();
    const Fs::path k_StagedBundle = k_BundlesDir / ("." + k_Hex + ".tmp-" + k_Suffix);
    const auto k_Written = WriteStdBundleArchive(secret, members, k_StagedBundle, coffIndexed);
    if (!k_Written)
    {
        Fs::remove(k_StagedBundle, ec);
        return std::nullopt;
    }
    if (!LinkInternal::PublishBundleBestEffort(k_StagedBundle, bundlePath))
    {
        if (k_VerifyExisting(*k_Written))
        {
            return bundlePath;
        }
        if (WriteStdBundleArchive(secret, members, stagingOutput, coffIndexed))
        {
            return stagingOutput;
        }
        return std::nullopt;
    }
    const Fs::path k_StagedMeta = k_BundlesDir / ("." + k_Hex + ".sha.tmp-" + k_Suffix);
    const std::string k_MetaText = FormatStdBundleMeta(secret, k_Hex, *k_Written);
    if (!k_MetaText.empty() && TryWriteWholeFile(k_StagedMeta, k_MetaText))
    {
        (void)LinkInternal::PublishBundleBestEffort(k_StagedMeta, k_MetaPath);
    }
    else
    {
        Fs::remove(k_StagedMeta, ec);
    }
    return bundlePath;
}

} // namespace Agni
