#ifndef AGNI_SRC_DRIVER_LINK_STAGING_H_
#define AGNI_SRC_DRIVER_LINK_STAGING_H_

#include <filesystem>
#include <optional>
#include <string>

namespace crux {

// Scratch directories belong to one cache slot. The caller holds its lock.
struct ScratchDirectory {
  explicit ScratchDirectory(std::filesystem::path directory);
  ~ScratchDirectory();
  ScratchDirectory(const ScratchDirectory&) = delete;
  ScratchDirectory& operator=(const ScratchDirectory&) = delete;

  std::filesystem::path path;
  std::optional<std::string> error;
};

// Removes a staged file unless the caller published it by renaming it.
struct RemoveOnExit {
  explicit RemoveOnExit(std::filesystem::path file);
  ~RemoveOnExit();
  RemoveOnExit(const RemoveOnExit&) = delete;
  RemoveOnExit& operator=(const RemoveOnExit&) = delete;

  std::filesystem::path path;
};

struct StagedLink {
  std::filesystem::path executable, pdb;
};

// Hold the output lock through publication. A stable staging name keeps
// paths recorded in debug information identical across rebuilds.
StagedLink StageLinkOutput(const std::filesystem::path& output);

// Process id and a unique counter for temporary names and reloadable images.
std::string UniqueStagingSuffix();

}  // namespace crux

#endif  // AGNI_SRC_DRIVER_LINK_STAGING_H_
