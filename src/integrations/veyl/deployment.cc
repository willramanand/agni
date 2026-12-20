#include <expected>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "base/hash.h"
#include "integrations/veyl/project_build.h"
#include "package/diagnostic.h"
#include "package/error.h"
#include "platform/file_lock.h"
#include "platform/files.h"

namespace crux::project {
namespace fs = std::filesystem;
namespace {
std::expected<std::string, Error> ReadFileText(
    const fs::path& path, size_t limit = size_t{256} * 1024 * 1024) {
  auto read = ReadBounded(path, limit);
  if (read.status != BoundedRead::kOk) {
    return internal::PackageError("", "cannot read file: " + path.string());
  }
  return std::move(read.text);
}

std::expected<void, Error> WriteAtomic(const fs::path& path,
                                       const std::string& text) {
  // Wave R6: replace when platform callers use Try*
  try {
    ReplaceFileContents(path, text);
    return {};
  } catch (const std::exception& err) {
    return internal::PackageError("", err.what());
  }
}

struct Payload {
  fs::path source;
  std::string bytes, digest;

  explicit Payload(const fs::path& path) : source(path) {}

  std::expected<const std::string*, Error> Hash() {
    if (digest.empty() && !source.empty()) {
      auto read = ReadFileText(source);
      if (!read) return std::unexpected(read.error());
      bytes = std::move(*read);
      digest = HashHex(bytes);
    }
    return &digest;
  }
};

// Existing stamps contain one digest. While a replacement is in flight either
// the old or the new file can be on disk. Recover from either point, never from
// unrelated bytes.
bool Owns(const std::string& stamp, const std::string& digest) {
  return !digest.empty() &&
         (stamp == digest ||
          (stamp.size() == 129 && stamp[64] == '\n' &&
           (stamp.starts_with(digest) || stamp.ends_with(digest))) ||
          stamp == "\n" + digest);
}

struct Change {
  fs::path destination, stamp;
  std::string before;
  const Payload* payload;

  std::expected<void, Error> Publish() const {
    if (payload->source.empty()) {
      std::error_code ec;
      if (!before.empty()) {
        fs::remove(destination, ec);
        if (ec) {
          return internal::PackageError("", ec.message());
        }
      }
      fs::remove(stamp, ec);
      if (ec) {
        return internal::PackageError("", ec.message());
      }
      return {};
    }
    if (before != payload->digest) {
      if (auto ok = WriteAtomic(stamp, before + "\n" + payload->digest); !ok) {
        return ok;
      }
      if (auto ok = WriteAtomic(destination, payload->bytes); !ok) {
        return ok;
      }
    }
    return WriteAtomic(stamp, payload->digest);
  }
};

// No deploy lock is held across a compiler invocation. Repeat the checks as a
// group immediately before publishing, even on a no-op build or if the driver
// selected a different cached executable. Only load a source once per pass
// across both locations.
std::expected<void, Error> Deployment(const ProjectArtifacts& build,
                                      const fs::path& binary,
                                      const fs::path& copy_to,
                                      std::vector<std::string>* copied) {
  std::optional<FileLock> lock;
  // Wave R6: replace when platform callers use Try*
  try {
    lock.emplace(build.cache / "deploy.lock");
  } catch (const std::exception& err) {
    return internal::PackageError("", err.what());
  }
  Payload runtime(build.runtime), bundle(build.bundle);
  std::vector<Change> changes;
  auto inspect = [&](Payload& payload, const fs::path& output,
                     bool copy) -> std::expected<void, Error> {
    std::error_code ec;
    const auto abs_out = fs::absolute(output, ec);
    if (ec) {
      return internal::PackageError("", ec.message());
    }
    const auto stamp = build.cache / ("deploy-" + HashHex(abs_out.generic_string()));
    if (auto ok =
            TryRequireNoLinks(build.cache, stamp.filename(),
                              "Veyl deployment stamp");
        !ok) {
      return internal::PackageError("", ok.error());
    }
    const bool stamped = fs::exists(stamp, ec);
    if (ec) {
      return internal::PackageError("", ec.message());
    }
    if (payload.source.empty() && !stamped) {
      return {};  // Embedded mode has no claim on a user's adjacent file.
    }
    if (auto ok = TryRequireNoLinks(output.parent_path(), output.filename(),
                                    "Veyl output");
        !ok) {
      return internal::PackageError("", ok.error());
    }
    std::string record;
    if (stamped) {
      auto rec = ReadFileText(stamp, 129);
      if (!rec) return std::unexpected(rec.error());
      record = std::move(*rec);
    }
    std::string before;
    const bool out_exists = fs::exists(output, ec);
    if (ec) {
      return internal::PackageError("", ec.message());
    }
    if (out_exists) {
      auto existing = ReadFileText(output);
      if (!existing) return std::unexpected(existing.error());
      before = HashHex(*existing);
    }
    const bool owned = Owns(record, before);
    if (payload.source.empty()) {
      // Retire stale ownership even if the user has removed or edited the old
      // bundle.
      changes.push_back(
          {output, stamp, owned ? before : std::string{}, &payload});
      return {};
    }
    if (!copied && (owned || before.empty())) {
      return {};
    }
    const auto expected_hash = payload.Hash();
    if (!expected_hash) return std::unexpected(expected_hash.error());
    if (!before.empty() && !owned && before != **expected_hash) {
      return internal::PackageError(
          "PKG0003",
          "refusing to replace unrelated Veyl output " + output.string());
    }
    if (copied && copy) {
      copied->push_back(output.string());
    }
    if (before != **expected_hash || (owned && record != before)) {
      changes.push_back({output, stamp, before, &payload});
    }
    return {};
  };
  const auto beside = [&](const fs::path& app,
                          bool copy) -> std::expected<void, Error> {
    const auto library = app.parent_path() / build.runtime.filename();
    if (SamePath(app, library)) {
      return internal::PackageError(
          "PKG0003", "output conflicts with Veyl runtime " + library.string());
    }
    if (auto ok = inspect(runtime, library, copy); !ok) return ok;
    return inspect(bundle, app.string() + ".uib", copy);
  };
  if (auto ok = beside(binary, false); !ok) return ok;
  if (!copy_to.empty() && !SamePath(copy_to, binary.parent_path())) {
    if (auto ok = beside(copy_to / binary.filename(), true); !ok) return ok;
  }
  if (copied) {
    for (const auto& change : changes) {
      if (auto ok = change.Publish(); !ok) return ok;
    }
  }
  return {};
}
}  // namespace

std::expected<void, Error> ProjectArtifacts::TryPreflight(
    const fs::path& binary, const fs::path& copy_to) const {
  return Deployment(*this, binary, copy_to, nullptr);
}

// Wave R6: remove once cli/lsp switch to Try*
void ProjectArtifacts::Preflight(const fs::path& binary,
                                 const fs::path& copy_to) const {
  auto res = TryPreflight(binary, copy_to);
  if (!res) {
    if (res.error().code.empty()) {
      throw std::runtime_error(res.error().what());
    }
    throw res.error();
  }
}

std::expected<void, Error> ProjectArtifacts::TryDeploy(
    const fs::path& binary, const fs::path& copy_to,
    std::vector<std::string>& copied) const {
  return Deployment(*this, binary, copy_to, &copied);
}

// Wave R6: remove once cli/lsp switch to Try*
void ProjectArtifacts::Deploy(const fs::path& binary, const fs::path& copy_to,
                              std::vector<std::string>& copied) const {
  auto res = TryDeploy(binary, copy_to, copied);
  if (!res) {
    if (res.error().code.empty()) {
      throw std::runtime_error(res.error().what());
    }
    throw res.error();
  }
}
}  // namespace crux::project
