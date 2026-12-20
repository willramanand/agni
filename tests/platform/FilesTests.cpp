#include "platform/Files.hpp"

#include <exception>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "platform/Environment.hpp"
#include "platform/FileLock.hpp"
#include "platform/FileStat.hpp"
#include "platform/Subprocess.hpp"

namespace {
namespace fs = std::filesystem;

void Require(bool condition, const char* reason) {
  if (!condition) {
    throw std::runtime_error(reason);
  }
}

void TestFiles(const fs::path& root) {
  using Agni::BoundedRead;
  const fs::path lock = root / "work.lock";
  const fs::path file = root / "input.bin";
  const std::string bytes("a\0b", 3);
  {
    const auto held = Agni::FileLock::TryAcquire(lock);
    Require(held.has_value(), held ? "" : held.error().c_str());
    Require(
        !Agni::QueryFileStat(root) && !Agni::QueryFileStat(root / "missing"),
        "directories and missing files have no regular file metadata");
    const auto wrote = Agni::TryWriteWholeFile(file, bytes);
    Require(wrote.has_value(), wrote ? "" : wrote.error().c_str());
    const auto metadata = Agni::QueryFileStat(file);
    Require(metadata && metadata->size == bytes.size() &&
                Agni::QueryFileStat(root / "." / "input.bin") == metadata,
            "stable metadata and byte count for a regular file");
    Require(Agni::ReadBounded(file, 2).status == BoundedRead::kTooLarge,
            "bounded read");
    const auto read = Agni::ReadBoundedConfined(file, bytes.size(), root);
    Require(read.status == BoundedRead::kOk && read.text == bytes,
            "confined exact limit");
    const auto identity = Agni::GetFileIdentity(file);
    Require(identity.has_value() &&
                Agni::GetFileIdentity(root / "." / "input.bin") == identity,
            "file identity");
    Require(Agni::SamePath(file, root / "." / "input.bin"), "equivalent path");
  }
  {
    Require(fs::exists(lock), "persistent lock file");
    const auto held = Agni::FileLock::TryAcquire(lock);
    Require(held.has_value(), held ? "" : held.error().c_str());
    const auto replaced = Agni::TryReplaceFileContents(file, "replacement");
    Require(replaced.has_value(), replaced ? "" : replaced.error().c_str());
    const auto content = Agni::TryReadWholeFile(file);
    Require(content && *content == "replacement", "published content");
    Require(!fs::exists(root / "input.bin.staged"), "staging cleanup");
  }
  fs::remove(file);
  fs::remove(lock);
}

void TestEnvironment() {
  const auto env = Agni::TryAgniEnv("PLATFORM_TEST");
  Require(env && *env == "example", "canonical environment");
  const auto empty_env = Agni::TryAgniEnv("");
  Require(empty_env && !*empty_env, "empty setting name");
  const bool original = Agni::StderrIsTerminal();
  Agni::SetStderrIsTerminalOverride(!original);
  Require(Agni::StderrIsTerminal() != original, "terminal override");
  Agni::SetStderrIsTerminalOverride(std::nullopt);
  Require(Agni::StderrIsTerminal() == original, "terminal restored");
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
    const auto self = Agni::TryExecutablePath();
    Require(self.has_value(), self ? "" : self.error().c_str());
    const auto exit_code =
        Agni::TryRunProcess({self->string(), "--child", "two words"}, 30000);
    Require(exit_code && *exit_code == 7, "child exit or argv");
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
  return 0;
}
