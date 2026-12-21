#pragma once
#include <filesystem>
#include <string>
#include <vector>

#include "platform/VendorCatalog.hpp"

namespace Agni
{
struct BuildIdentity;
struct CacheState;
struct FilePlan;
struct FileRequest;
struct ProgramLinkDemands;
struct Source;

// Own paths and arguments through the native link and notices publication.
// Cached files are optional. The caller owns private fallback staging.
struct LinkRuntime
{
    LinkRuntime(const FileRequest& fileRequest, const FilePlan& filePlan, const BuildIdentity& buildIdentity,
                CacheState& cacheState, const ProgramLinkDemands& linkDemands, Source& source,
                const std::filesystem::path& stagedRuntime, const std::filesystem::path& stagedInt128,
                bool usePersistentLinkCache);

    std::filesystem::path m_LinkedRuntime;
    std::filesystem::path m_LinkedInt128;
    std::filesystem::path m_VendorDir;
    VendorLink m_Vendored;
    std::vector<std::string> m_SystemLinks;
    std::vector<std::string> m_SystemLinkArgs;
    bool m_Ok = true;
};
} // namespace Agni
