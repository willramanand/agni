#include "package/resolve.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <string>
#include <utility>

#include "git_source.hpp"
#include "package/diagnostic.h"
#include "package/document.h"
#include "package/lock_format.h"
#include "package/lock_writer.h"
#include "package/pins.h"
#include "package/resolve_fresh.h"
#include "package/resolve_locked.h"
#include "package/workspace.h"
#include "platform/files.h"
#include "platform/input_limits.h"
#include "package/discovery.h"
#include "package/package_graph.h"
#include "support/tool_name.h"
#include "toml_include.hpp"

namespace crux::project {
namespace fs = std::filesystem;

Graph Resolve(const fs::path& root, bool locked, bool prepare, bool offline,
              const fs::path& logical_root) {
  const auto git_fetch = !prepare  ? GitFetch::unprepared
                         : offline ? GitFetch::offline
                                   : GitFetch::allowed;
  const auto scope = internal::FindLockScope(root, logical_root);
  const auto lock = LockPath(scope.root);
  if (fs::is_regular_file(lock)) {
    auto data = internal::ReadDocument(lock);
    internal::CheckLockFormat(data, lock);
    if (auto graph = internal::ReadLockedGraph(
            git_fetch, scope.root, data, scope.members, scope.logical_root,
            locked, offline)) {
      if (prepare && !locked) {
        const auto raw = ReadBounded(lock, MetadataSizeLimit());
        if (raw.status == BoundedRead::kOk &&
            raw.text.find('\r') != std::string::npos) {
          internal::WriteMetadata(lock, internal::NormalizeLf(raw.text));
        }
      }
      internal::MemberView(*graph, root, scope);
      return *graph;
    }
    if (locked || !prepare) {
      internal::FailPackage(
          "PKG0007",
          "lockfile is stale; run " + std::string(tool_name) +
              " fetch without --locked to resolve the declaration change");
    }
    std::map<std::pair<std::string, std::string>, internal::RegistryKeepPin>
        kept_reg_pins;
    const auto kept_pins =
        internal::ExtractLockPins(data, scope.root, scope.logical_root, root,
                                  {}, nullptr, &kept_reg_pins);
    auto graph = internal::ResolveFreshGraph(
        git_fetch, scope.root, nullptr, scope.members, {}, scope.logical_root,
        scope.logical_members, &kept_pins, &kept_reg_pins);
    internal::WriteMetadata(lock,
                            internal::FormatDocument(internal::WithCImportRows(
                                internal::EncodeLock(graph), data)));
    internal::MemberView(graph, root, scope);
    return graph;
  }
  if (locked) {
    internal::FailPackage("PKG0007", "missing " + lock.filename().string() +
                                         "; run " + std::string(tool_name) +
                                         " fetch before using --locked");
  }
  auto graph = internal::ResolveFreshGraph(
      git_fetch, scope.root, nullptr, scope.members, {}, scope.logical_root,
      scope.logical_members);
  if (!prepare && graph.packages.size() > 1) {
    internal::FailPackage("PKG0007", "dependencies are not prepared; run " +
                                         std::string(tool_name) +
                                         " fetch explicitly before checking");
  }
  if (prepare) {
    internal::WriteMetadata(
        lock, internal::FormatDocument(internal::EncodeLock(graph)));
  }
  internal::MemberView(graph, root, scope);
  return graph;
}

void CreateProject(const fs::path& destination, bool library) {
  if (fs::exists(destination)) {
    internal::FailPackage(
        "PKG0003",
        "new project destination already exists: " + destination.string());
  }
  const auto name = destination.filename().string();
  if (name.empty() || !std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_' || c == '-';
      })) {
    internal::FailPackage("PKG0001", "new project requires a directory name");
  }
  const auto entry = library ? "src/lib.agni" : "src/main.agni";
  const auto manifest = internal::FormatDocument(toml::table{
      {"package",
       toml::table{{"name", name}, {"version", "0.1.0"}, {"entry", entry}}}});
  WriteWholeFile(destination / "agni.toml", manifest);
  WriteWholeFile(destination / entry,
                 library ? "module lib;\n\npub fn value(): i32 { return 42; }\n"
                         : "module main;\n\nfn main(): i32 { return 0; }\n");
  WriteWholeFile(destination / ".gitignore", "/.agni/\n");
  Resolve(fs::canonical(destination), false, true);
}

}  // namespace crux::project
