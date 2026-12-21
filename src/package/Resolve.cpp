#include "package/Resolve.hpp"

#include <algorithm>
#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <system_error>
#include <utility>

#include "git_source.hpp"
#include "package/Diagnostic.hpp"
#include "package/Discovery.hpp"
#include "package/Document.hpp"
#include "package/LockFormat.hpp"
#include "package/LockWriter.hpp"
#include "package/PackageGraph.hpp"
#include "package/Pins.hpp"
#include "package/ResolveFresh.hpp"
#include "package/ResolveLocked.hpp"
#include "package/Workspace.hpp"
#include "platform/Files.hpp"
#include "platform/InputLimits.hpp"
#include "support/ToolName.hpp"
#include "toml_include.hpp"

namespace Agni::project {
namespace fs = std::filesystem;

std::expected<Graph, Error> TryResolve(const fs::path& root, bool locked,
                                       bool prepare, bool offline,
                                       const fs::path& logical_root) {
  const auto git_fetch = !prepare  ? GitFetch::unprepared
                         : offline ? GitFetch::offline
                                   : GitFetch::allowed;
  const auto scope = internal::FindLockScope(root, logical_root);
  if (!scope) return std::unexpected(scope.error());
  const auto lock = LockPath(scope->root);
  std::error_code ec;
  if (fs::is_regular_file(lock, ec) && !ec) {
    auto data = internal::ReadDocument(lock);
    if (!data) return std::unexpected(data.error());
    if (auto ok = internal::CheckLockFormat(*data, lock); !ok) {
      return std::unexpected(ok.error());
    }
    auto maybe_graph = internal::ReadLockedGraph(
        git_fetch, scope->root, *data, scope->members, scope->logical_root,
        locked, offline);
    if (!maybe_graph) return std::unexpected(maybe_graph.error());
    if (*maybe_graph) {
      if (prepare && !locked) {
        const auto raw = ReadBounded(lock, MetadataSizeLimit());
        if (raw.m_Status == BoundedRead::Status::Ok &&
            raw.m_Text.find('\r') != std::string::npos) {
          if (auto ok =
                  internal::WriteMetadata(lock, internal::NormalizeLf(raw.m_Text));
              !ok) {
            return std::unexpected(ok.error());
          }
        }
      }
      internal::MemberView(**maybe_graph, root, *scope);
      return std::move(**maybe_graph);
    }
    if (locked || !prepare) {
      return internal::PackageError(
          "PKG0007",
          "lockfile is stale; run " + std::string(k_ToolName) +
              " fetch without --locked to resolve the declaration change");
    }
    std::map<std::pair<std::string, std::string>, internal::RegistryKeepPin>
        kept_reg_pins;
    const auto kept_pins =
        internal::ExtractLockPins(*data, scope->root, scope->logical_root, root,
                                  {}, nullptr, &kept_reg_pins);
    auto graph = internal::ResolveFreshGraph(
        git_fetch, scope->root, nullptr, scope->members, {},
        scope->logical_root, scope->logical_members, &kept_pins,
        &kept_reg_pins);
    if (!graph) return std::unexpected(graph.error());
    auto encoded = internal::EncodeLock(*graph);
    if (!encoded) return std::unexpected(encoded.error());
    if (auto ok = internal::WriteMetadata(
            lock, internal::FormatDocument(internal::WithCImportRows(
                      std::move(*encoded), *data)));
        !ok) {
      return std::unexpected(ok.error());
    }
    internal::MemberView(*graph, root, *scope);
    return std::move(*graph);
  }
  if (locked) {
    return internal::PackageError(
        "PKG0007", "missing " + lock.filename().string() + "; run " +
                       std::string(k_ToolName) +
                       " fetch before using --locked");
  }
  auto graph = internal::ResolveFreshGraph(
      git_fetch, scope->root, nullptr, scope->members, {}, scope->logical_root,
      scope->logical_members);
  if (!graph) return std::unexpected(graph.error());
  if (!prepare && graph->packages.size() > 1) {
    return internal::PackageError(
        "PKG0007", "dependencies are not prepared; run " +
                       std::string(k_ToolName) +
                       " fetch explicitly before checking");
  }
  if (prepare) {
    auto encoded = internal::EncodeLock(*graph);
    if (!encoded) return std::unexpected(encoded.error());
    if (auto ok = internal::WriteMetadata(
            lock, internal::FormatDocument(*encoded));
        !ok) {
      return std::unexpected(ok.error());
    }
  }
  internal::MemberView(*graph, root, *scope);
  return std::move(*graph);
}

std::expected<void, Error> TryCreateProject(const fs::path& destination,
                                            bool library) {
  std::error_code ec;
  if (fs::exists(destination, ec) && !ec) {
    return internal::PackageError(
        "PKG0003",
        "new project destination already exists: " + destination.string());
  }
  const auto name = destination.filename().string();
  if (name.empty() || !std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_' || c == '-';
      })) {
    return internal::PackageError("PKG0001",
                                  "new project requires a directory name");
  }
  const auto entry = library ? "src/lib.agni" : "src/main.agni";
  const auto manifest = internal::FormatDocument(toml::table{
      {"package",
       toml::table{{"name", name}, {"version", "0.1.0"}, {"entry", entry}}}});
  if (auto ok = TryWriteWholeFile(destination / "agni.toml", manifest); !ok) {
    return internal::PackageError("", ok.error());
  }
  if (auto ok = TryWriteWholeFile(
          destination / entry,
          library ? "module lib;\n\npub fn value(): i32 { return 42; }\n"
                  : "module main;\n\nfn main(): i32 { return 0; }\n");
      !ok) {
    return internal::PackageError("", ok.error());
  }
  if (auto ok = TryWriteWholeFile(destination / ".gitignore", "/.agni/\n");
      !ok) {
    return internal::PackageError("", ok.error());
  }
  auto canonical = fs::canonical(destination, ec);
  if (ec) {
    return internal::PackageError(
        "PKG0003", "cannot resolve directory: " + destination.string());
  }
  auto resolved = TryResolve(canonical, false, true);
  if (!resolved) return std::unexpected(resolved.error());
  return {};
}

}  // namespace Agni::project
