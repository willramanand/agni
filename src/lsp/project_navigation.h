#ifndef AGNI_SRC_LSP_PROJECT_NAVIGATION_H_
#define AGNI_SRC_LSP_PROJECT_NAVIGATION_H_

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "protocol/Json.hpp"

namespace crux::project {
struct Error;
struct Graph;
}

namespace crux::lsp {
enum class NavigationKind {
  kDefinition,
  kHover,
  kReferences,
  kPrepareRename,
  kRename
};
struct OpenSnapshot {
  std::string_view uri, text;
  int64_t version;
};

// All views and callbacks are borrowed for one synchronous query. Only
// the server knows the document store and client capabilities.
struct NavigationQuery {
  NavigationKind kind;
  const Agni::Protocol::Json& params;
  const std::filesystem::path& path;
  std::string_view key, text;
  bool utf8, document_changes;
  std::function<std::optional<OpenSnapshot>(const std::string&)> open;
  std::function<bool(const std::string&)> editable;
  std::function<void(std::string)> refuse;
};

// Loaded with the project snapshot and carried by that analysis revision.
// An empty optional falls through to native navigation. A refused edit
// calls refuse and returns a handled JSON null, preventing fallback.
struct ProjectNavigation {
  std::filesystem::path index;
  std::optional<Agni::Protocol::Json> (*request)(const std::filesystem::path&,
                                                 const NavigationQuery&);
};

std::expected<std::optional<ProjectNavigation>, project::Error>
TryLoadProjectNavigation(
    project::Graph& graph,
    const std::function<void(const std::filesystem::path&)>& watch);
std::optional<ProjectNavigation> LoadProjectNavigation(
    project::Graph& graph,
    const std::function<void(const std::filesystem::path&)>& watch);
}  // namespace crux::lsp

#endif  // AGNI_SRC_LSP_PROJECT_NAVIGATION_H_
