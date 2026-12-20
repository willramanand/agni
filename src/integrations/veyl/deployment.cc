#include <filesystem>
#include <string>
#include <vector>

#include "base/hash.h"
#include "integrations/veyl/project_build.h"
#include "package/error.h"
#include "platform/file_lock.h"
#include "platform/files.h"

namespace crux::project {
namespace fs = std::filesystem;
namespace {
struct Payload {
  fs::path source;
  std::string bytes, digest;

  explicit Payload(const fs::path& path) : source(path) {}

  const std::string& Hash() {
    if (digest.empty() && !source.empty()) {
      bytes = ReadWholeFile(source);
      digest = HashHex(bytes);
    }
    return digest;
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

  void Publish() const {
    if (payload->source.empty()) {
      if (!before.empty()) {
        fs::remove(destination);
      }
      fs::remove(stamp);
      return;
    }
    if (before != payload->digest) {
      ReplaceFileContents(stamp, before + "\n" + payload->digest);
      ReplaceFileContents(destination, payload->bytes);
    }
    ReplaceFileContents(stamp, payload->digest);
  }
};

// No deploy lock is held across a compiler invocation. Repeat the checks as a
// group immediately before publishing, even on a no-op build or if the driver
// selected a different cached executable. Only load a source once per pass
// across both locations.
void Deployment(const ProjectArtifacts& build, const fs::path& binary,
                const fs::path& copy_to, std::vector<std::string>* copied) {
  FileLock lock(build.cache / "deploy.lock");
  Payload runtime(build.runtime), bundle(build.bundle);
  std::vector<Change> changes;
  auto inspect = [&](Payload& payload, const fs::path& output, bool copy) {
    const auto stamp =
        build.cache /
        ("deploy-" + HashHex(fs::absolute(output).generic_string()));
    RequireNoLinks(build.cache, stamp.filename(), "Veyl deployment stamp");
    const bool stamped = fs::exists(stamp);
    if (payload.source.empty() && !stamped) {
      return;  // Embedded mode has no claim on a user's adjacent file.
    }
    RequireNoLinks(output.parent_path(), output.filename(), "Veyl output");
    const auto record = stamped ? ReadWholeFile(stamp, 129) : std::string{};
    const auto before =
        fs::exists(output) ? HashHex(ReadWholeFile(output)) : std::string{};
    const bool owned = Owns(record, before);
    if (payload.source.empty()) {
      // Retire stale ownership even if the user has removed or edited the old
      // bundle.
      changes.push_back(
          {output, stamp, owned ? before : std::string{}, &payload});
      return;
    }
    if (!copied && (owned || before.empty())) {
      return;
    }
    if (!before.empty() && !owned && before != payload.Hash()) {
      throw Error("PKG0003", "refusing to replace unrelated Veyl output " +
                                 output.string());
    }
    if (copied && copy) {
      copied->push_back(output.string());
    }
    if (before != payload.Hash() || (owned && record != before)) {
      changes.push_back({output, stamp, before, &payload});
    }
  };
  const auto beside = [&](const fs::path& app, bool copy) {
    const auto library = app.parent_path() / build.runtime.filename();
    if (SamePath(app, library)) {
      throw Error("PKG0003",
                  "output conflicts with Veyl runtime " + library.string());
    }
    inspect(runtime, library, copy);
    inspect(bundle, app.string() + ".uib", copy);
  };
  beside(binary, false);
  if (!copy_to.empty() && !SamePath(copy_to, binary.parent_path())) {
    beside(copy_to / binary.filename(), true);
  }
  if (copied) {
    for (const auto& change : changes) {
      change.Publish();
    }
  }
}
}  // namespace

void ProjectArtifacts::Preflight(const fs::path& binary,
                                 const fs::path& copy_to) const {
  Deployment(*this, binary, copy_to, nullptr);
}

void ProjectArtifacts::Deploy(const fs::path& binary, const fs::path& copy_to,
                              std::vector<std::string>& copied) const {
  Deployment(*this, binary, copy_to, &copied);
}
}  // namespace crux::project
