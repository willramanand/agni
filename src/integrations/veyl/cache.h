#ifndef AGNI_SRC_INTEGRATIONS_VEYL_CACHE_H_
#define AGNI_SRC_INTEGRATIONS_VEYL_CACHE_H_

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "base/hash.h"
#include "protocol/Json.hpp"

namespace crux::project {
struct Graph;
namespace veyl_cache {
bool CompatibleVersion(const std::string& version);
void Part(Hasher& key, std::string_view field);
std::string TreeHash(const std::filesystem::path& root);
std::string Attach(Graph& graph, const std::string& sdk_version,
                   const std::filesystem::path& src);
std::optional<std::filesystem::path> Generation(
    const std::filesystem::path& cache, const Agni::Protocol::Json& current,
    const char* key);
bool Matches(const Agni::Protocol::Json& current, const char* field,
             const std::string& value);
}  // namespace veyl_cache

// Read-only. A cold, incompatible or damaged cache never starts a build.
// Track both profile pointers because either can become the next visible
// revision.
std::filesystem::path AttachProjectCache(
    Graph& graph,
    const std::function<void(const std::filesystem::path&)>& watch);
}  // namespace crux::project

#endif  // AGNI_SRC_INTEGRATIONS_VEYL_CACHE_H_
