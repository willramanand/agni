#ifndef AGNI_SRC_PACKAGE_WORKSPACE_H_
#define AGNI_SRC_PACKAGE_WORKSPACE_H_

#include <optional>
#include <string>
#include <vector>

#include "project.hpp"

namespace crux::project::internal {

// D-B20 workspaces: `[workspace] members = ["dir", ..]` in a root manifest
// (with or without its own `[package]`) shares one agni.lock at the workspace
// root across the members.
struct Workspace {
  fs::path root;  // canonical; holds agni.lock
  std::vector<fs::path>
      members;  // canonical member roots, the root package (if any) first
  bool virtual_root = false;  // no `[package]` at the root
};

fs::path LocateGitPackage(const fs::path& checkout,
                          const std::string& package_name,
                          const std::string& url);

// Where the lock lives and which member roots it covers (none outside a
// workspace).
struct LockScope {
  std::optional<Workspace> workspace;
  fs::path root;
  fs::path logical_root;
  std::vector<fs::path> members;
  std::vector<fs::path> logical_members;
};

LockScope FindLockScope(const fs::path& root,
                        const fs::path& logical_root = {});

void MemberView(Graph& graph, const fs::path& root, const LockScope& scope);

void RefuseVirtualRoot(const LockScope& scope, const fs::path& root,
                       const char* command);

}  // namespace crux::project::internal

#endif  // AGNI_SRC_PACKAGE_WORKSPACE_H_
