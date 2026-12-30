#pragma once
#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>

#include "base/Digest.hpp"
#include "cache/Products.hpp"

namespace Agni
{
struct BuildIdentity;
struct CacheState;
struct CguArtifacts;
struct FilePlan;
struct FileRequest;
struct LinkRuntime;
struct RemoveOnExit;
struct ScratchDirectory;
struct SharedDependencies;
struct Source;
struct Timings;

// Capture the staged executable under the output lock. Publish required
// side products before replacing the output, then its stamp and notices.
// The driver retains cleanup guards for all staging paths on failure.
struct LinkPublication
{
    const FileRequest& m_FileRequest;
    const FilePlan& m_FilePlan;
    const BuildIdentity& m_BuildIdentity;
    const LinkRuntime& m_Runtime;
    const CguArtifacts& m_Artifacts;
    CacheState& m_CacheState;
    const ScratchDirectory& m_Staging;
    const RemoveOnExit& m_StagedOutput;
    const RemoveOnExit& m_StagedImplib;
    const RemoveOnExit& m_StagedPdb;
    const std::filesystem::path& m_StagedRuntime;
    const std::filesystem::path& m_StagedIrs;
    const std::filesystem::path& m_Cache;
    const std::string& m_ReloadNonce;
    bool m_IsReloadable;

    [[nodiscard]]
    auto Publish(Source& source, Timings& timings, const SharedDependencies& shared,
                 std::optional<FileDigest>& linkedProduct) const -> std::expected<Digest, std::string>;

private:
    [[nodiscard]]
    auto PublishIr() const -> std::expected<void, std::string>;
    [[nodiscard]]
    auto PublishRuntime() const -> std::expected<void, std::string>;
    [[nodiscard]]
    auto PublishPdb() const -> std::expected<void, std::string>;
    [[nodiscard]]
    auto PublishSanitizer() const -> std::expected<void, std::string>;
    [[nodiscard]]
    auto PublishImportLibrary() const -> std::expected<void, std::string>;
    [[nodiscard]]
    auto PublishSharedDependencies(const SharedDependencies& shared) const -> std::expected<void, std::string>;
};
} // namespace Agni
