#include "lsp/internal/project_context.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "lsp/positions.h"
#include "lsp/project_navigation.h"
#include "modules/SourcePlan.hpp"
#include "package/c_imports.h"
#include "package/error.h"
#include "package/features.h"
#include "package/package_graph.h"
#include "package/resolve.h"
#include "source/package_plan.h"
#include "support/fingerprint.h"

namespace crux::lsp {
namespace cp = crux::project;
namespace fs = std::filesystem;
namespace {
bool IsInside(const fs::path& child, const fs::path& parent) {
  auto at = child.begin();
  for (const auto& part : parent) {
    if (at == child.end() || *at++ != part) {
      return false;
    }
  }
  return true;
}
// What a cached resolution read, as last seen on disk (D239): existence, size
// and write time.
struct Stamp {
  fs::path path;
  bool exists = false;
  uintmax_t size = 0;
  fs::file_time_type time{};
  bool existence_only = false;
  bool operator==(const Stamp&) const = default;
};
// `existence_only`: resolution checks whether the file is there, never what it
// holds (the package entry, the default entry candidates), so editing it keeps
// the cache.
Stamp ReadStamp(const fs::path& path, bool existence_only = false) {
  Stamp result;
  result.path = path;
  result.existence_only = existence_only;
  std::error_code error;
  if (existence_only) {
    // Any entry counts, as in cp::Resolve (a dangling link included); an
    // unreadable status reads as present so the answer stays stable.
    result.exists =
        fs::symlink_status(path, error).type() != fs::file_type::not_found;
    return result;
  }
  result.exists = fs::is_regular_file(path, error);
  if (result.exists) {
    result.size = fs::file_size(path, error);
    result.time = fs::last_write_time(path, error);
  }
  return result;
}
// The manifest root's manifest and lock, then every package manifest the graph
// read.
std::vector<Stamp> RootStamps(const fs::path& root) {
  return {ReadStamp(root / "agni.toml"), ReadStamp(root / "agni.lock")};
}
struct CachedGraph {
  std::optional<ProjectNavigation> navigation;
  cp::Graph graph;
  std::vector<Stamp> stamps;
};
struct ContextCache {
  std::mutex lock;
  std::map<fs::path, std::shared_ptr<const CachedGraph>>
      graphs;  // by canonical manifest root
  std::atomic<int64_t> resolutions{0};
};
ContextCache& GetContextCache() {
  static ContextCache cache;
  return cache;
}
bool IsFresh(const CachedGraph& cached) {
  return std::all_of(cached.stamps.begin(), cached.stamps.end(),
                     [](const Stamp& seen) {
                       return ReadStamp(seen.path, seen.existence_only) == seen;
                     });
}
// The package graph of `root`, resolved once and reused while fresh. Failures
// are not cached: the next analysis resolves again, as before the cache.
std::shared_ptr<const CachedGraph> ResolvedGraph(const fs::path& root) {
  auto& cache = GetContextCache();
  {
    std::lock_guard guard(cache.lock);
    if (auto found = cache.graphs.find(root); found != cache.graphs.end()) {
      if (IsFresh(*found->second)) {
        return found->second;
      }
      cache.graphs.erase(found);
    }
  }
  auto before = RootStamps(root);
  cache.resolutions.fetch_add(1, std::memory_order_relaxed);
  auto entry = std::make_shared<CachedGraph>();
  entry->graph = cp::Resolve(root, false, false);
  entry->stamps = RootStamps(root);
  if (entry->stamps != before) {
    return entry;  // the manifest or lock changed while resolving: use it once,
                   // never cache
  }
  // What the manifest reader reads besides the manifest: the entry
  // (PKG0002) and, without an explicit entry, which of src/main.agni and
  // src/lib.agni exists (the lock's declaration fingerprint includes the
  // entry). No watcher is needed for these.
  for (const auto& [id, package] : entry->graph.packages) {
    (void)id;
    entry->stamps.push_back(ReadStamp(package.root / "agni.toml"));
    for (const auto* candidate : {"src/main.agni", "src/lib.agni"}) {
      entry->stamps.push_back(ReadStamp(package.root / candidate, true));
    }
    entry->stamps.push_back(ReadStamp(package.entry, true));
    // R6a.9e: a `agni build` that generates a c-import module refreshes the
    // graph.
    for (const auto& [name, import] : package.c_imports) {
      (void)name;
      entry->stamps.push_back(
          ReadStamp(cp::CImportOutput(package.root, import), true));
    }
  }
  // R6a.9e: c-import modules come from the build cache only (never libclang); a
  // cold cache is one PKG0002 "run agni build" project diagnostic.
  cp::AttachCImports(entry->graph);
  entry->navigation =
      LoadProjectNavigation(entry->graph, [&](const fs::path& pointer) {
        entry->stamps.push_back(ReadStamp(pointer));
      });
  std::lock_guard guard(cache.lock);
  cache.graphs[root] = entry;
  return entry;
}
std::unique_ptr<SourcePlan> PlanFor(const cp::Graph& graph,
                                    const cp::Package& owner,
                                    const fs::path& entry) {
  auto plan = std::make_unique<SourcePlan>();
  plan->entry_package = owner.id;
  plan->identity = fingerprint(cp::RenderSourcePlan(graph));
  for (const auto& [id, package] : graph.packages) {
    CompilerPackage compiler;
    compiler.root = NormalizeProjectPath(package.root);
    compiler.source_root = NormalizeProjectPath(package.source_root);
    compiler.entry =
        &package == &owner ? entry : NormalizeProjectPath(package.entry);
    compiler.dependencies = package.dependencies;
    compiler.name = package.name;
    compiler.version = package.version;
    plan->packages.emplace(id, compiler);
  }
  assign_package_labels(
      *plan);  // hover / diagnostics spell packages by name (D237)
  return plan;
}
}  // namespace
void ForgetProjectContexts() {
  auto& cache = GetContextCache();
  std::lock_guard guard(cache.lock);
  cache.graphs.clear();
}
int64_t ProjectResolutions() {
  return GetContextCache().resolutions.load(std::memory_order_relaxed);
}
fs::path NormalizeProjectPath(const fs::path& path) {
  std::error_code error;
  auto result = fs::weakly_canonical(path, error);
  return error ? path.lexically_normal() : result;
}
// Mirrors `agni check`: offline local resolution without writing a lock. A
// project that needs preparation degrades to single-file analysis with an
// explicit note.
ProjectContext ResolveProjectContext(const fs::path& file) {
  ProjectContext context;
  context.root = file.parent_path();
  std::optional<fs::path> manifest_root;
  for (auto directory = file.parent_path();;
       directory = directory.parent_path()) {
    std::error_code error;
    if (fs::is_regular_file(directory / "agni.toml", error)) {
      manifest_root = directory;
      break;
    }
    if (directory == directory.parent_path() || directory.empty()) {
      break;
    }
  }
  if (!manifest_root) {
    return context;
  }
  std::error_code canonical_error;
  const auto canonical_root = fs::canonical(*manifest_root, canonical_error);
  if (canonical_error) {
    context.note = "project context unavailable (" + canonical_error.message() +
                   "); analyzing this file as a standalone file";
    return context;
  }
  try {
    const auto cached = ResolvedGraph(canonical_root);
    const auto& graph = cached->graph;
    const cp::Package* owner = nullptr;
    for (const auto& [id, package] : graph.packages) {
      (void)id;
      if (IsInside(file, NormalizeProjectPath(package.source_root)) &&
          (!owner ||
           DisplayPath(NormalizeProjectPath(package.source_root)).size() >
               DisplayPath(NormalizeProjectPath(owner->source_root)).size())) {
        owner = &package;
      }
    }
    if (!owner) {
      // Only a resolved graph proves the file is outside every source root; a
      // broken manifest (resolution throws below) says nothing about the index.
      context.outside_roots = true;
      context.note = "file is outside the package source roots of " +
                     DisplayPath(*manifest_root) +
                     "; analyzing it as a standalone file";
      return context;
    }
    // The open document is analyzed as the root of its own package.
    context.navigation = cached->navigation;
    context.plan = PlanFor(graph, *owner, file);
    context.root = NormalizeProjectPath(owner->source_root);
  } catch (const cp::Error& error) {
    context.note = "project context unavailable (" + error.code + ": " +
                   error.what() + "); analyzing this file as a standalone file";
  } catch (const std::exception& error) {
    context.note = std::string("project context unavailable (") + error.what() +
                   "); analyzing this file as a standalone file";
  }
  return context;
}
std::vector<WorkspacePackage> WorkspacePackages(const fs::path& manifest_root,
                                                const std::string& entry_name,
                                                std::string& note) {
  std::vector<WorkspacePackage> result;
  std::error_code canonical_error;
  const auto canonical_root = fs::canonical(manifest_root, canonical_error);
  if (canonical_error) {
    note = DisplayPath(manifest_root) + ": project context unavailable (" +
           canonical_error.message() + ")";
    return result;
  }
  try {
    const auto cached = ResolvedGraph(canonical_root);
    const auto& graph = cached->graph;
    for (const auto& [id, package] : graph.packages) {
      WorkspacePackage found;
      found.id = id;
      found.source_root = NormalizeProjectPath(package.source_root);
      found.plan = PlanFor(graph, package, found.source_root / entry_name);
      found.entry = package.entry.empty() ? fs::path{}
                                          : NormalizeProjectPath(package.entry);
      result.push_back(std::move(found));
    }
  } catch (const cp::Error& error) {
    note = DisplayPath(manifest_root) + ": project context unavailable (" +
           error.code + ": " + error.what() + ")";
  } catch (const std::exception& error) {
    note = DisplayPath(manifest_root) + ": project context unavailable (" +
           error.what() + ")";
  }
  return result;
}
}  // namespace crux::lsp
