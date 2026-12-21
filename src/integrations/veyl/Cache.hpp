#pragma once

#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "base/Hash.hpp"
#include "package/Error.hpp"
#include "protocol/Json.hpp"

namespace Agni::Project
{
struct Graph;
namespace VeylCache
{
auto CompatibleVersion(const std::string& version) -> bool;
void Part(Hasher& key, std::string_view field);
[[nodiscard]]
auto TreeHash(const std::filesystem::path& root) -> std::expected<std::string, Error>;
[[nodiscard]]
auto Attach(Graph& graph, const std::string& sdkVersion, const std::filesystem::path& src)
    -> std::expected<std::string, Error>;
[[nodiscard]]
auto Generation(const std::filesystem::path& cache, const Agni::Protocol::Json& current, const char* key)
    -> std::expected<std::optional<std::filesystem::path>, Error>;
auto Matches(const Agni::Protocol::Json& current, const char* field, const std::string& value) -> bool;
} // namespace VeylCache

// Read-only. A cold, incompatible or damaged cache never starts a build.
// Track both profile pointers because either can become the next visible
// revision.
[[nodiscard]]
auto TryAttachProjectCache(Graph& graph, const std::function<void(const std::filesystem::path&)>& watch)
    -> std::expected<std::filesystem::path, Error>;
} // namespace Agni::Project
