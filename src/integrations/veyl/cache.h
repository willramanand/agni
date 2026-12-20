#ifndef AGNI_SRC_INTEGRATIONS_VEYL_CACHE_H_
#define AGNI_SRC_INTEGRATIONS_VEYL_CACHE_H_

#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "base/hash.h"
#include "package/error.h"
#include "protocol/Json.hpp"

namespace crux::project {
struct Graph;
namespace veyl_cache {
bool CompatibleVersion(const std::string& version);
void Part(Hasher& key, std::string_view field);
[[nodiscard]] std::expected<std::string, Error> TreeHash(
    const std::filesystem::path& root);
[[nodiscard]] std::expected<std::string, Error> Attach(
    Graph& graph, const std::string& sdk_version,
    const std::filesystem::path& src);
[[nodiscard]] std::expected<std::optional<std::filesystem::path>, Error>
Generation(const std::filesystem::path& cache,
           const Agni::Protocol::Json& current, const char* key);
bool Matches(const Agni::Protocol::Json& current, const char* field,
             const std::string& value);
}  // namespace veyl_cache

// Read-only. A cold, incompatible or damaged cache never starts a build.
// Track both profile pointers because either can become the next visible
// revision.
[[nodiscard]] std::expected<std::filesystem::path, Error>
TryAttachProjectCache(
    Graph& graph,
    const std::function<void(const std::filesystem::path&)>& watch);
std::filesystem::path AttachProjectCache(
    Graph& graph,
    const std::function<void(const std::filesystem::path&)>& watch);
}  // namespace crux::project

#endif  // AGNI_SRC_INTEGRATIONS_VEYL_CACHE_H_
