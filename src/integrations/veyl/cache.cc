#include "integrations/veyl/cache.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/hash.h"
#include "git_source.hpp"
#include "integrations/veyl/manifest.h"
#include "package/error.h"
#include "package/package_graph.h"
#include "platform/files.h"
#include "protocol/Json.hpp"

namespace crux::project {
namespace fs = std::filesystem;
using Agni::Protocol::Json;
using Agni::Protocol::TryParseJson;
namespace veyl_cache {
bool CompatibleVersion(const std::string& version) {
  const auto parsed = parse_semver(version);
  return parsed && parsed->pre.empty() &&
         version.find('+') == std::string::npos &&
         (parsed->major > 0 || parsed->minor >= 3);
}

void Part(Hasher& key, std::string_view field) {
  key.Update(std::to_string(field.size())).Update(":").Update(field);
}

std::string TreeHash(const fs::path& root) {
  Hasher key;
  std::set<fs::path> files;
  for (const auto& entry : fs::recursive_directory_iterator(root)) {
    if (entry.is_symlink()) {
      throw Error("PKG0003", "unexpected link in Veyl artifacts: " +
                                 entry.path().string());
    }
    if (entry.is_regular_file() && entry.path() != root / "symbols.json") {
      files.insert(entry.path());
    }
  }
  for (const auto& path : files) {
    Part(key, path.lexically_relative(root).generic_string());
    Part(key, ReadWholeFile(path));
  }
  return key.GetHexDigest();
}

std::string Attach(Graph& graph, const std::string& sdk_version,
                   const fs::path& src) {
  const auto& options = *graph.project_inputs.at(graph.entry);
  auto& owner = graph.packages.at(graph.entry);
  Package generated;
  generated.name = options.module;
  generated.id = "veyl_generated_" + generated.name;
  generated.version = sdk_version;
  generated.root = generated.logical_root = generated.source_root =
      fs::canonical(src);
  generated.entry = generated.root / "lib.agni";
  if (!options.models.empty()) {
    generated.dependencies.emplace("veyl_host", graph.entry);
  }
  const auto id = generated.id;
  if (!owner.dependencies.emplace(generated.name, id).second ||
      !graph.packages.emplace(id, std::move(generated)).second) {
    throw Error("PKG0001", "[veyl].module conflicts with a project dependency");
  }
  return id;
}
std::optional<fs::path> Generation(const fs::path& cache, const Json& current,
                                   const char* key) {
  const auto n = current.IntegerAt(key);
  if (!n || *n < 1) {
    return std::nullopt;
  }
  auto path = cache / std::to_string(*n);
  RequireNoLinks(cache, path.filename(), "Veyl generation");
  if (!fs::is_directory(path)) {
    return std::nullopt;
  }
  return path;
}

bool Matches(const Json& current, const char* field, const std::string& value) {
  auto previous = current.StringAt(field);
  return previous && *previous == value;
}

}  // namespace veyl_cache

std::filesystem::path AttachProjectCache(
    Graph& graph,
    const std::function<void(const std::filesystem::path&)>& watch) {
  if (!graph.project_inputs.contains(graph.entry)) return {};
  const auto& owner = graph.packages.at(graph.entry);
  std::vector<fs::path> watched;
  for (const auto* profile : {"dev", "release"}) {
    watched.push_back(owner.root / ".agni/veyl" / profile / "current.json");
    watch(watched.back());
  }
  for (const auto& pointer : watched) {
    const auto cache = pointer.parent_path();
    if (!fs::is_regular_file(pointer)) {
      continue;
    }
    RequireNoLinks(owner.root, pointer.lexically_relative(owner.root),
                   "Veyl build cache");
    const auto published_outcome = TryParseJson(ReadWholeFile(pointer, 16384));
    if (!published_outcome.m_Value) {
      throw std::runtime_error(published_outcome.m_Error);
    }
    const auto& published = *published_outcome.m_Value;
    const auto revision = veyl_cache::Generation(cache, published, "revision");
    const auto sources = veyl_cache::Generation(cache, published, "sources");
    const auto sdk_version = published.StringAt("sdk_version");
    if (revision && sources && sdk_version &&
        veyl_cache::CompatibleVersion(*sdk_version) &&
        veyl_cache::Matches(published, "bindings",
                            veyl_cache::TreeHash(*sources / "src"))) {
      veyl_cache::Attach(graph, *sdk_version, *sources / "src");
      return *revision / "symbols.json";
    }
  }
  throw Error("PKG0002", "run agni check to prepare the Veyl interface");
}

}  // namespace crux::project
