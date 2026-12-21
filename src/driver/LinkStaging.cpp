#include "driver/LinkStaging.hpp"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "platform/Files.hpp"
#include "platform/ProcessTuning.hpp"
#include "support/ToolName.hpp"

namespace Agni {
namespace fs = std::filesystem;

ScratchDirectory::ScratchDirectory(fs::path directory)
    : path(std::move(directory)) {
  std::error_code ec;
  const auto status = fs::symlink_status(path, ec);
  if (!ec && status.type() != fs::file_type::not_found) {
    (void)RemoveTreeOrWarn(path);
  }
  ec.clear();
  fs::create_directories(path, ec);
  if (ec) {
    error = "cannot create staging directory " + path.string() + ": " +
            ec.message();
  }
}

ScratchDirectory::~ScratchDirectory() {
  // RemoveTreeOrWarn uses error_code and never throws.
  (void)RemoveTreeOrWarn(path);
}

RemoveOnExit::RemoveOnExit(fs::path file) : path(std::move(file)) {
  std::error_code ignored;
  fs::remove(path, ignored);
}
RemoveOnExit::~RemoveOnExit() {
  std::error_code ignored;
  fs::remove(path, ignored);
}

std::string UniqueStagingSuffix() {
  static std::atomic<unsigned long long> counter{0};
  const auto next = counter.fetch_add(1, std::memory_order_relaxed) + 1;
  return std::to_string(NativeProcessId()) + "-" + std::to_string(next);
}

// D507: where `output` is linked before publication. The PDB of a Windows debug
// link records the staged executable and PDB paths, and /Brepro derives the
// exe's PDB GUID and timestamps from the PDB, so a per-process name made every
// debug rebuild differ. The caller holds the output lock (keyed by the output's
// file name, which this name embeds), so a fixed name has no other compiler
// writer: a regular file there is our own leftover and is removed. Anything
// else there (a directory, a link, a file that cannot be removed) falls back to
// a name unique to this process. The PDB name is appended to the staged prefix,
// never derived with replace_extension: for an output without an extension that
// would name `.<stem>.pdb`, a file this build does not own.
StagedLink StageLinkOutput(const fs::path& output) {
  const auto parent = output.parent_path();
  const auto ext = output.extension().string();
  const auto stem = "." + output.filename().string() + (".agni-staged-");
  StagedLink fixed{parent / (stem + "link" + ext),
                   parent / (stem + "link.pdb")};
  const auto clear = [](const fs::path& path) {
    std::error_code error;
    const auto status = fs::symlink_status(path, error);
    if (status.type() == fs::file_type::not_found) {
      return true;
    }
    return !error && status.type() == fs::file_type::regular &&
           fs::remove(path, error) && !error;
  };
  if (clear(fixed.executable) && clear(fixed.pdb)) {
    return fixed;
  }
  std::fprintf(stderr,
               "%s: note: %s is occupied; linking under a per-process name, so "
               "this build "
               "is not reproducible\n",
               std::string(k_ToolName).c_str(),
               fixed.executable.filename().string().c_str());
  const auto unique = stem + UniqueStagingSuffix();
  return {parent / (unique + ext), parent / (unique + ".pdb")};
}

}  // namespace Agni
