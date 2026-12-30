#pragma once
#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>
#include <vector>

namespace Agni
{
struct CHeader;
struct FilePlan;
struct FileRequest;
struct LinkRuntime;
struct Program;
struct RemoveOnExit;
struct ScratchDirectory;
struct SharedDependencies;
struct Source;
struct Timings;

// Keep command preparation outside the measured subprocess interval.
// The link progress scope belongs to the driver through publication.
struct NativeCommand
{
    std::vector<std::string> m_Arguments;
    size_t m_CpuBudget;
    auto Execute(Source& source, Timings& timings) const -> bool;
};

// Borrows the staged output names for response files and debug paths.
struct NativeCommandPlan
{
    const FileRequest& m_FileRequest;
    const FilePlan& m_FilePlan;
    const Program& m_Program;
    const CHeader& m_LibraryHeader;
    const LinkRuntime& m_Runtime;
    const ScratchDirectory& m_Staging;
    const RemoveOnExit& m_StagedOutput;
    const RemoveOnExit& m_StagedImplib;
    const RemoveOnExit& m_StagedPdb;
    const std::filesystem::path& m_Cache;
    const std::string& m_ReloadNonce;
    bool m_WindowsOs;
    bool m_IsReloadable;
    [[nodiscard]]
    auto Prepare(Source& source, const SharedDependencies& shared, const std::vector<std::string>& linkInputs,
                 size_t linkThreads) const -> std::expected<NativeCommand, std::string>;

private:
    [[nodiscard]]
    auto AddCommonOptions(std::vector<std::string>& linkExtra) const -> std::expected<void, std::string>;
    void AddSharedDependencies(const SharedDependencies& shared, std::vector<std::string>& linkExtra) const;
    auto AddExports(Source& source, const SharedDependencies& shared, std::vector<std::string>& linkExtra) const
        -> bool;
    [[nodiscard]]
    auto AddTuning(size_t linkThreads, std::vector<std::string>& linkExtra) const -> std::expected<size_t, std::string>;
};
} // namespace Agni
