#include "driver/LinkStaging.hpp"

#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
namespace fs = std::filesystem;

void Check(bool ok, const char* failure) {
  if (!ok) {
    throw std::runtime_error(failure);
  }
}

void TestStaging(const fs::path& root) {
  const auto output = root / "image";
  const auto sibling = root / ".image.pdb";
  std::ofstream(sibling) << "untouched";
  const auto stable = Agni::StageLinkOutput(output);
  Check(stable.executable == root / ".image.agni-staged-link", "name");
  Check(stable.pdb == root / ".image.agni-staged-link.pdb", "symbols");
  std::ofstream(stable.executable) << "stale executable";
  std::ofstream(stable.pdb) << "stale symbols";
  const auto next = Agni::StageLinkOutput(output);
  Check(next.executable == stable.executable && next.pdb == stable.pdb,
        "unstable staging path");
  Check(!fs::exists(next.executable) && !fs::exists(next.pdb), "leftovers");

  fs::create_directory(stable.executable);
  const auto other = Agni::StageLinkOutput(output);
  Check(other.executable != stable.executable && other.pdb != stable.pdb,
        "fallback");
  Check(fs::is_directory(stable.executable), "occupied staging path");
  {
    const Agni::RemoveOnExit file(other.executable);
    const Agni::RemoveOnExit symbols(other.pdb);
    std::ofstream(file.path) << "publish";
    std::ofstream(symbols.path) << "discard";
    fs::rename(file.path, output);
  }
  Check(fs::file_size(output) == 7 && !fs::exists(other.pdb), "cleanup");
  Check(fs::file_size(sibling) == 9, "unrelated debug file changed");

  std::array<std::string, 16> names;
  {
    std::array<std::jthread, 4> workers;
    for (std::size_t i = 0; i < workers.size(); ++i) {
      workers[i] = std::jthread([&, i] {
        for (std::size_t j = i; j < names.size(); j += workers.size()) {
          names[j] = Agni::UniqueStagingSuffix();
        }
      });
    }
  }
  Check(
      std::set<std::string>(names.begin(), names.end()).size() == names.size(),
      "duplicate suffix");
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    return 2;
  }
  try {
    const auto root = fs::absolute(argv[1]) / "scratch";
    fs::create_directories(root);
    std::ofstream(root / "old") << "previous run";
    {
      const Agni::ScratchDirectory scratch(root);
      Check(fs::is_empty(scratch.path), "scratch not cleared");
      TestStaging(scratch.path);
    }
    Check(!fs::exists(root), "scratch not removed");
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
