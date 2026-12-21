#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"

namespace Agni::Project::Internal
{

// D-B20 workspaces: `[workspace] members = ["dir", ..]` in a root manifest
// (with or without its own `[package]`) shares one agni.lock at the workspace
// root across the members.
struct Workspace
{
    std::filesystem::path m_Root;                 // canonical; holds agni.lock
    std::vector<std::filesystem::path> m_Members; // canonical member roots, the root package (if any) first
    bool m_VirtualRoot = false;                   // no `[package]` at the root
};

[[nodiscard]]
auto LocateGitPackage(const std::filesystem::path& checkout, const std::string& packageName, const std::string& url)
    -> std::expected<std::filesystem::path, Error>;

// Where the lock lives and which member roots it covers (none outside a
// workspace).
struct LockScope
{
    std::optional<Workspace> m_Workspace;
    std::filesystem::path m_Root;
    std::filesystem::path m_LogicalRoot;
    std::vector<std::filesystem::path> m_Members;
    std::vector<std::filesystem::path> m_LogicalMembers;
};

[[nodiscard]]
auto FindLockScope(const std::filesystem::path& root, const std::filesystem::path& logicalRoot = {})
    -> std::expected<LockScope, Error>;

void MemberView(Graph& graph, const std::filesystem::path& root, const LockScope& scope);

[[nodiscard]]
auto RefuseVirtualRoot(const LockScope& scope, const std::filesystem::path& root, const char* command)
    -> std::expected<void, Error>;

} // namespace Agni::Project::Internal
