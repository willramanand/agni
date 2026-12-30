#pragma once
#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "base/Digest.hpp"
#include "cache/InputManifest.hpp"
#include "cache/Products.hpp"

namespace Agni
{
struct BuildIdentity;
struct CacheState;
struct FileRequest;
struct Program;
struct Timings;
struct WarmRecheck;

// The depfile needs the same vendor inputs as the no-op probe. The warm
// cache can reuse the source digests already computed for the manifest.
struct RecordedInputs
{
    std::vector<Digest> m_SavedSourceDigests;
    std::vector<InputFile> m_VendorFiles;
};

// Publish last, with the output lock held, after object and executable
// publication. Remove any old manifest when the build cannot be recorded.
struct InputPublication
{
    const FileRequest& m_FileRequest;
    const BuildIdentity& m_BuildIdentity;
    const Program& m_Program;
    CacheState& m_CacheState;
    Timings& m_Timings;
    const std::filesystem::path* m_SdkRoot = nullptr;
    [[nodiscard]]
    auto Write(const std::filesystem::path& inputManifestFile, const std::filesystem::path& requestSlot,
               const std::filesystem::path& slot, const std::vector<std::string>& vendorNeeded, const WarmRecheck& warm,
               const std::optional<FileDigest>& linkedProduct, size_t cguCount) const
        -> std::expected<RecordedInputs, std::string>;

private:
    [[nodiscard]]
    auto RecordVendorFiles(const std::vector<std::string>& vendorNeeded, std::vector<InputFile>& vendorFiles) const
        -> std::expected<bool, std::string>;
    auto RecordSources(InputManifest& record, const WarmRecheck& warm) const -> std::vector<Digest>;
};
} // namespace Agni
