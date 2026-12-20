#include "package/c_source_lock.h"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "git_source.hpp"
#include "package/c_import_table.h"
#include "package/c_inputs.h"
#include "package/diagnostic.h"
#include "package/discovery.h"
#include "package/document.h"
#include "package/lock_format.h"
#include "package/workspace.h"
#include "support/tool_name.h"
#include "toml_include.hpp"

namespace crux::project {
namespace fs = std::filesystem;

std::expected<std::vector<CSourceLock>, Error> TryReadCSourceLock(
    const fs::path& root) {
  const auto scope = internal::FindLockScope(root);
  if (!scope) return std::unexpected(scope.error());
  const auto lock = LockPath(scope->root);
  std::vector<CSourceLock> rows;
  std::error_code ec;
  if (!fs::is_regular_file(lock, ec) || ec) {
    return rows;
  }
  const auto data = internal::ReadDocument(lock);
  if (!data) return std::unexpected(data.error());
  const auto* node = data->get("c_source");
  if (!node) {
    return rows;
  }
  const auto* list = node->as_array();
  if (!list || list->size() > kMaxCSourceLockEntries) {
    return internal::PackageError(
        "PKG0007", "lockfile c_source must be a bounded array of tables");
  }
  for (size_t i = 0; i < list->size(); ++i) {
    const auto* row = list->get(i)->as_table();
    if (!row) {
      return internal::PackageError("PKG0007",
                                    "lockfile c_source entry must be a table");
    }
    const auto str_field = [&](const char* k, bool required_nonempty)
        -> std::expected<std::string, Error> {
      const auto* v = row->get(k);
      if (!v) {
        if (required_nonempty) {
          return internal::PackageError(
              "PKG0007", "lockfile c_source missing required field");
        }
        return std::string{};
      }
      const auto* s = v->as_string();
      if (!s || s->get().size() > 2048 ||
          (required_nonempty && s->get().empty())) {
        return internal::PackageError(
            "PKG0007", "lockfile c_source field must be a bounded string");
      }
      return s->get();
    };
    CSourceLock entry;
    auto f_name = str_field("name", true);
    if (!f_name) return std::unexpected(f_name.error());
    auto f_source = str_field("source", true);
    if (!f_source) return std::unexpected(f_source.error());
    auto f_git = str_field("git", false);
    if (!f_git) return std::unexpected(f_git.error());
    auto f_rev = str_field("rev", false);
    if (!f_rev) return std::unexpected(f_rev.error());
    auto f_checksum = str_field("checksum", false);
    if (!f_checksum) return std::unexpected(f_checksum.error());
    auto f_license = str_field("license", false);
    if (!f_license) return std::unexpected(f_license.error());
    auto f_notice = str_field("notice", false);
    if (!f_notice) return std::unexpected(f_notice.error());
    entry.name = std::move(*f_name);
    entry.source = std::move(*f_source);
    entry.git = std::move(*f_git);
    entry.rev = std::move(*f_rev);
    entry.checksum = std::move(*f_checksum);
    entry.license = std::move(*f_license);
    entry.notice = std::move(*f_notice);
    if (!internal::CImportIdentifier(entry.name) ||
        (entry.source != "git" && entry.source != "path")) {
      return internal::PackageError(
          "PKG0007", "lockfile c_source entry has invalid name or source");
    }
    if (entry.source == "git" &&
        (!internal::LowerHex64(entry.checksum) || !valid_git_url(entry.git) ||
         !valid_git_rev(entry.rev))) {
      return internal::PackageError(
          "PKG0007",
          "lockfile c_source git entry has invalid checksum, url, or rev");
    }
    rows.push_back(std::move(entry));
  }
  return rows;
}

// Wave R6: remove once cli/lsp switch to Try*
std::vector<CSourceLock> ReadCSourceLock(const fs::path& root) {
  auto result = TryReadCSourceLock(root);
  if (!result) throw result.error();
  return std::move(*result);
}

std::expected<void, Error> TryRecordCSourceLock(
    const fs::path& root, const std::vector<CSourceLock>& current,
    bool locked) {
  const auto scope = internal::FindLockScope(root);
  if (!scope) return std::unexpected(scope.error());
  const auto lock = LockPath(scope->root);
  std::error_code ec;
  if (!fs::is_regular_file(lock, ec) || ec) {
    if (locked && !current.empty()) {
      return internal::PackageError(
          "PKG0007", "missing " + lock.filename().string() + "; run " +
                         std::string(tool_name) +
                         " fetch before using --locked");
    }
    return {};
  }
  const auto old = TryReadCSourceLock(root);
  if (!old) return std::unexpected(old.error());
  if (locked) {
    for (const auto& row : current) {
      const auto found = std::find_if(
          old->begin(), old->end(),
          [&](const CSourceLock& o) { return o.name == row.name; });
      if (found == old->end() || found->source != row.source ||
          found->git != row.git || found->rev != row.rev ||
          found->checksum != row.checksum) {
        return internal::PackageError(
            "PKG0007", "[c-source." + row.name + "] drifted from " +
                           lock.filename().string() +
                           "; run without --locked to update");
      }
    }
    return {};
  }
  auto data = internal::ReadDocument(lock);
  if (!data) return std::unexpected(data.error());
  data->erase("c_source");
  if (!current.empty()) {
    toml::array list;
    for (const auto& row : current) {
      toml::table t{{"name", row.name}, {"source", row.source}};
      if (!row.git.empty()) {
        t.insert("git", row.git);
        t.insert("rev", row.rev);
        t.insert("checksum", row.checksum);
      }
      if (!row.license.empty()) {
        t.insert("license", row.license);
      }
      if (!row.notice.empty()) {
        t.insert("notice", row.notice);
      }
      list.push_back(std::move(t));
    }
    data->insert("c_source", std::move(list));
  }
  return internal::WriteMetadata(lock, internal::FormatDocument(*data));
}

// Wave R6: remove once cli/lsp switch to Try*
void RecordCSourceLock(const fs::path& root,
                       const std::vector<CSourceLock>& current, bool locked) {
  auto result = TryRecordCSourceLock(root, current, locked);
  if (!result) {
    if (result.error().code.empty()) {
      throw std::runtime_error(result.error().what());
    }
    throw result.error();
  }
}

}  // namespace crux::project
