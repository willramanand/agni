#pragma once
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace Agni
{
struct CacheState;
struct CguArtifacts;
struct FilePlan;
struct FileRequest;
struct Partition;
struct Program;
struct Source;
struct Timings;
struct WarmRecheck;

// Serialize in module and partition order regardless of worker count.
// Return source fingerprints for the daemon's next warm recheck.
struct BuildMetadata
{
    const FileRequest& m_FileRequest;
    const Program& m_Program;
    const Partition& m_Cgus;
    const CacheState& m_CacheState;
    const CguArtifacts& m_Artifacts;
    Timings& m_Timings;
    [[nodiscard]]
    auto Write(const Source& source, const FilePlan& filePlan, const WarmRecheck& warm,
               const std::filesystem::path& cache) const -> std::expected<std::vector<std::string>, std::string>;

private:
    [[nodiscard]]
    auto FingerprintSources(const WarmRecheck& warm) const -> std::vector<std::string>;
    void AppendUnits(std::string& metadata, const std::vector<std::string>& sourceFingerprints) const;
    void AppendObjects(std::string& metadata, std::optional<std::string>& buildRecord) const;
};
} // namespace Agni
