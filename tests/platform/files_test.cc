#include "platform/files.h"

#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "platform/environment.h"
#include "platform/file_lock.h"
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
    crux::write_file(file, bytes);
    Require(crux::read_bounded(file, 2).status == BoundedRead::TooLarge,
            "bounded read");
    const auto read = crux::read_bounded_confined(file, bytes.size(), root);
    Require(read.status == BoundedRead::Ok && read.text == bytes,
            "confined exact limit");
    const auto identity = crux::file_identity(file);
    Require(identity.has_value() &&
                crux::file_identity(root / "." / "input.bin") == identity,
            "file identity");
    Require(crux::same_path(file, root / "." / "input.bin"), "equivalent path");
  }
  {
    Require(fs::exists(lock), "persistent lock file");
    crux::FileLock held(lock);
    crux::replace_file(file, "replacement");
    Require(crux::read_file(file) == "replacement", "published content");
    Require(!fs::exists(root / "input.bin.staged"), "staging cleanup");
  }
  fs::remove(file);
  fs::remove(lock);
}

void TestEnvironment() {
  Require(crux::agni_env("PLATFORM_TEST") == "example",
          "canonical environment");
  Require(!crux::agni_env(""), "empty setting name");
  const bool original = crux::stderr_is_terminal();
  crux::set_stderr_is_terminal_override(!original);
  Require(crux::stderr_is_terminal() != original, "terminal override");
  crux::set_stderr_is_terminal_override(std::nullopt);
  Require(crux::stderr_is_terminal() == original, "terminal restored");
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
    Require(crux::process(
                {crux::executable_path().string(), "--child", "two words"},
                30000) == 7,
            "child exit or argv");
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
  return 0;
}
