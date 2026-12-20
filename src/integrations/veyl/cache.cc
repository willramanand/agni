#include "integrations/veyl/cache.h"

#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/hash.h"
#include "git_source.hpp"
#include "integrations/veyl/manifest.h"
#include "package/diagnostic.h"
#include "package/error.h"
#include "package/package_graph.h"
#include "platform/files.h"
#include "protocol/Json.hpp"

namespace crux::project {
namespace fs = std::filesystem;
using Agni::Protocol::Json;
using Agni::Protocol::TryParseJson;
namespace {
std::expected<std::string, Error> ReadFileText(
    const fs::path& path, size_t limit = size_t{256} * 1024 * 1024) {
  auto read = ReadBounded(path, limit);
  if (read.status != BoundedRead::kOk) {
    return internal::PackageError("PKG0002",
                                  "cannot read file: " + path.string());
  }
  return std::move(read.text);
}
}  // namespace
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

std::expected<std::string, Error> TreeHash(const fs::path& root) {
  Hasher key;
  std::set<fs::path> files;
  std::error_code ec;
  fs::recursive_directory_iterator it(root, ec), end;
  if (ec) {
    return internal::PackageError(
        "PKG0002", "cannot scan Veyl artifacts: " + root.string());
  }
  for (; it != end; it.increment(ec)) {
    std::error_code entry_ec;
    if (it->is_symlink(entry_ec) || entry_ec) {
      return internal::PackageError(
          "PKG0003", "unexpected link in Veyl artifacts: " +
                         it->path().string());
    }
    if (it->is_regular_file(entry_ec) && !entry_ec &&
        it->path() != root / "symbols.json") {
      files.insert(it->path());
    }
  }
  if (ec) {
    return internal::PackageError(
        "PKG0002", "cannot scan Veyl artifacts: " + root.string());
  }
  for (const auto& path : files) {
    auto bytes = ReadFileText(path);
    if (!bytes) return std::unexpected(bytes.error());
    Part(key, path.lexically_relative(root).generic_string());
    Part(key, *bytes);
  }
  return key.GetHexDigest();
}

std::expected<std::string, Error> Attach(Graph& graph,
                                         const std::string& sdk_version,
                                         const fs::path& src) {
  const auto& options = *graph.project_inputs.at(graph.entry);
  auto& owner = graph.packages.at(graph.entry);
  Package generated;
  generated.name = options.module;
  generated.id = "veyl_generated_" + generated.name;
  generated.version = sdk_version;
  std::error_code ec;
  const auto canon_src = fs::canonical(src, ec);
  if (ec) {
    return internal::PackageError("PKG0002",
                                  "cannot resolve directory: " + src.string());
  }
  generated.root = generated.logical_root = generated.source_root = canon_src;
  generated.entry = generated.root / "lib.agni";
  if (!options.models.empty()) {
    generated.dependencies.emplace("veyl_host", graph.entry);
  }
  const auto id = generated.id;
  if (!owner.dependencies.emplace(generated.name, id).second ||
      !graph.packages.emplace(id, std::move(generated)).second) {
    return internal::PackageError(
        "PKG0001", "[veyl].module conflicts with a project dependency");
  }
  return id;
}
std::expected<std::optional<fs::path>, Error> Generation(const fs::path& cache,
                                                         const Json& current,
                                                         const char* key) {
  const auto n = current.IntegerAt(key);
  if (!n || *n < 1) {
    return std::optional<fs::path>{std::nullopt};
  }
  auto path = cache / std::to_string(*n);
  if (auto ok = TryRequireNoLinks(cache, path.filename(), "Veyl generation");
      !ok) {
    return internal::PackageError("", ok.error());
  }
  std::error_code ec;
  if (!fs::is_directory(path, ec) || ec) {
    return std::optional<fs::path>{std::nullopt};
  }
  return std::optional<fs::path>{std::move(path)};
}

bool Matches(const Json& current, const char* field, const std::string& value) {
  auto previous = current.StringAt(field);
  return previous && *previous == value;
}

}  // namespace veyl_cache

std::expected<std::filesystem::path, Error> TryAttachProjectCache(
    Graph& graph,
    const std::function<void(const std::filesystem::path&)>& watch) {
  if (!graph.project_inputs.contains(graph.entry)) return fs::path{};
  const auto& owner = graph.packages.at(graph.entry);
  std::vector<fs::path> watched;
  for (const auto* profile : {"dev", "release"}) {
    watched.push_back(owner.root / ".agni/veyl" / profile / "current.json");
    watch(watched.back());
  }
  for (const auto& pointer : watched) {
    const auto cache = pointer.parent_path();
    std::error_code ec;
    if (!fs::is_regular_file(pointer, ec) || ec) {
      continue;
    }
    if (auto ok =
            TryRequireNoLinks(owner.root, pointer.lexically_relative(owner.root),
                              "Veyl build cache");
        !ok) {
      return internal::PackageError("", ok.error());
    }
    auto pointer_text = ReadFileText(pointer, 16384);
    if (!pointer_text) return std::unexpected(pointer_text.error());
    const auto published_outcome = TryParseJson(*pointer_text);
    if (!published_outcome.m_Value) {
      return internal::PackageError("", published_outcome.m_Error);
    }
    const auto& published = *published_outcome.m_Value;
    const auto revision = veyl_cache::Generation(cache, published, "revision");
    if (!revision) return std::unexpected(revision.error());
    const auto sources = veyl_cache::Generation(cache, published, "sources");
    if (!sources) return std::unexpected(sources.error());
    const auto sdk_version = published.StringAt("sdk_version");
    if (*revision && *sources && sdk_version &&
        veyl_cache::CompatibleVersion(*sdk_version)) {
      const auto hash = veyl_cache::TreeHash(**sources / "src");
      if (!hash) return std::unexpected(hash.error());
      if (veyl_cache::Matches(published, "bindings", *hash)) {
        if (auto attached =
                veyl_cache::Attach(graph, *sdk_version, **sources / "src");
            !attached) {
          return std::unexpected(attached.error());
        }
        return **revision / "symbols.json";
      }
    }
  }
  return internal::PackageError(
      "PKG0002", "run agni check to prepare the Veyl interface");
}

// Wave R6: remove once cli/lsp switch to Try*
std::filesystem::path AttachProjectCache(
    Graph& graph,
    const std::function<void(const std::filesystem::path&)>& watch) {
  auto result = TryAttachProjectCache(graph, watch);
  if (!result) {
    if (result.error().code.empty()) {
      throw std::runtime_error(result.error().what());
    }
    throw result.error();
  }
  return std::move(*result);
}

}  // namespace crux::project
