#ifndef AGNI_SRC_PACKAGE_WORKSPACE_H_
#define AGNI_SRC_PACKAGE_WORKSPACE_H_

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "package/error.h"
#include "package/package_graph.h"

namespace crux::project::internal {

// D-B20 workspaces: `[workspace] members = ["dir", ..]` in a root manifest
// (with or without its own `[package]`) shares one agni.lock at the workspace
// root across the members.
struct Workspace {
  std::filesystem::path root;  // canonical; holds agni.lock
  std::vector<std::filesystem::path>
      members;  // canonical member roots, the root package (if any) first
  bool virtual_root = false;  // no `[package]` at the root
};

[[nodiscard]] std::expected<std::filesystem::path, Error> LocateGitPackage(
    const std::filesystem::path& checkout, const std::string& package_name,
    const std::string& url);

// Where the lock lives and which member roots it covers (none outside a
// workspace).
struct LockScope {
  std::optional<Workspace> workspace;
  std::filesystem::path root;
  std::filesystem::path logical_root;
  std::vector<std::filesystem::path> members;
  std::vector<std::filesystem::path> logical_members;
};

[[nodiscard]] std::expected<LockScope, Error> FindLockScope(
    const std::filesystem::path& root,
    const std::filesystem::path& logical_root = {});

void MemberView(Graph& graph, const std::filesystem::path& root,
                const LockScope& scope);

[[nodiscard]] std::expected<void, Error> RefuseVirtualRoot(
    const LockScope& scope, const std::filesystem::path& root,
    const char* command);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_WORKSPACE_H_
