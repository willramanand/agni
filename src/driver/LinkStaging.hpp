#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace Agni
{

// Scratch directories belong to one cache slot. The caller holds its lock.
struct ScratchDirectory
{
    explicit ScratchDirectory(std::filesystem::path directory);
    ~ScratchDirectory();
    ScratchDirectory(const ScratchDirectory&) = delete;
    auto operator=(const ScratchDirectory&) -> ScratchDirectory& = delete;

    std::filesystem::path m_Path;
    std::optional<std::string> m_Error;
};

// Removes a staged file unless the caller published it by renaming it.
struct RemoveOnExit
{
    explicit RemoveOnExit(std::filesystem::path file);
    ~RemoveOnExit();
    RemoveOnExit(const RemoveOnExit&) = delete;
    auto operator=(const RemoveOnExit&) -> RemoveOnExit& = delete;

    std::filesystem::path m_Path;
};

struct StagedLink
{
    std::filesystem::path m_Executable, m_Pdb;
};

// Hold the output lock through publication. A stable staging name keeps
// paths recorded in debug information identical across rebuilds.
auto StageLinkOutput(const std::filesystem::path& output) -> StagedLink;

// Process id and a unique counter for temporary names and reloadable images.
auto UniqueStagingSuffix() -> std::string;

} // namespace Agni
