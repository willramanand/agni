#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "protocol/Json.hpp"

namespace Agni::Project
{
struct Error;
struct Graph;
} // namespace Agni::Project

namespace Agni::Lsp
{
enum class NavigationKind
{
    Definition,
    Hover,
    References,
    PrepareRename,
    Rename
};
struct OpenSnapshot
{
    std::string_view m_Uri, m_Text;
    int64_t m_Version;
};

// All views and callbacks are borrowed for one synchronous query. Only
// the server knows the document store and client capabilities.
struct NavigationQuery
{
    NavigationKind m_Kind;
    const Agni::Protocol::Json& m_Params;
    const std::filesystem::path& m_Path;
    std::string_view m_Key, m_Text;
    bool m_Utf8, m_DocumentChanges;
    std::function<std::optional<OpenSnapshot>(const std::string&)> m_Open;
    std::function<bool(const std::string&)> m_Editable;
    std::function<void(std::string)> m_Refuse;
};

// Loaded with the project snapshot and carried by that analysis revision.
// An empty optional falls through to native navigation. A refused edit
// calls refuse and returns a handled JSON null, preventing fallback.
struct ProjectNavigation
{
    std::filesystem::path m_Index;
    std::optional<Agni::Protocol::Json> (*m_Request)(const std::filesystem::path&, const NavigationQuery&);
};

auto TryLoadProjectNavigation(Project::Graph& graph, const std::function<void(const std::filesystem::path&)>& watch)
    -> std::expected<std::optional<ProjectNavigation>, Project::Error>;
} // namespace Agni::Lsp
