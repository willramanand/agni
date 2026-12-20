#include "platform/files.h"

#include <exception>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "platform/environment.h"
#include "platform/file_lock.h"
#include "platform/file_stat.h"
#include "platform/subprocess.h"

namespace {
namespace fs = std::filesystem;

void Require(bool condition, const char* reason) {
  if (!condition) {
    throw std::runtime_error(reason);
  }
}

void TestFiles(const fs::path& root) {
  using crux::BoundedRead;
  const fs::path lock = root / "work.lock";
  const fs::path file = root / "input.bin";
  const std::string bytes("a\0b", 3);
  {
    crux::FileLock held(lock);
    Require(
        !crux::QueryFileStat(root) && !crux::QueryFileStat(root / "missing"),
        "directories and missing files have no regular file metadata");
    crux::WriteWholeFile(file, bytes);
    const auto metadata = crux::QueryFileStat(file);
    Require(metadata && metadata->size == bytes.size() &&
                crux::QueryFileStat(root / "." / "input.bin") == metadata,
            "stable metadata and byte count for a regular file");
    Require(crux::ReadBounded(file, 2).status == BoundedRead::kTooLarge,
            "bounded read");
    const auto read = crux::ReadBoundedConfined(file, bytes.size(), root);
    Require(read.status == BoundedRead::kOk && read.text == bytes,
            "confined exact limit");
    const auto identity = crux::GetFileIdentity(file);
    Require(identity.has_value() &&
                crux::GetFileIdentity(root / "." / "input.bin") == identity,
            "file identity");
    Require(crux::SamePath(file, root / "." / "input.bin"), "equivalent path");
  }
  {
    Require(fs::exists(lock), "persistent lock file");
    crux::FileLock held(lock);
    crux::ReplaceFileContents(file, "replacement");
    Require(crux::ReadWholeFile(file) == "replacement", "published content");
    Require(!fs::exists(root / "input.bin.staged"), "staging cleanup");
  }
  fs::remove(file);
  fs::remove(lock);
}

void TestEnvironment() {
  Require(crux::AgniEnv("PLATFORM_TEST") == "example", "canonical environment");
  Require(!crux::AgniEnv(""), "empty setting name");
  const bool original = crux::StderrIsTerminal();
  crux::SetStderrIsTerminalOverride(!original);
  Require(crux::StderrIsTerminal() != original, "terminal override");
  crux::SetStderrIsTerminalOverride(std::nullopt);
  Require(crux::StderrIsTerminal() == original, "terminal restored");
}
}  // namespace

int main(int argc, char** argv) {
  if (argc == 3 && std::string_view(argv[1]) == "--child") {
    return std::string_view(argv[2]) == "two words" ? 7 : 1;
  }
  if (argc != 2) {
    return 2;
  }
  try {
    const fs::path root = fs::absolute(argv[1]);
    fs::create_directories(root);
    TestFiles(fs::canonical(root));
    TestEnvironment();
    Require(crux::RunProcess(
                {crux::ExecutablePath().string(), "--child", "two words"},
                30000) == 7,
            "child exit or argv");
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
  return 0;
}
