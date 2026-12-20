#include "source/FilesystemProbe.hpp"

#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "base/Hash.hpp"
#include "source/InputProbe.hpp"

namespace {
namespace fs = std::filesystem;

void Require(bool condition, const char* reason) {
  if (!condition) {
    throw std::runtime_error(reason);
  }
}

void CheckProbes(const fs::path& root) {
  using Agni::EvaluateProbe;
  using Agni::InputProbe;
  using Agni::ProbePathBytes;
  const auto file = root / "z";
  const auto directory = root / "alpha";
  const auto path = ProbePathBytes(file);
  const auto where = ProbePathBytes(directory);
  const auto listing =
      InputProbe{InputProbe::DirListing, ProbePathBytes(root), {}, {}};
  Require(EvaluateProbe(listing) == "!empty", "empty directory");
  Require(EvaluateProbe({InputProbe::Exists, path, {}, {}}) == "0",
          "missing file");
  Require(EvaluateProbe({InputProbe::Canonical, path, {}, {}}) == "!",
          "missing canonical path");
  Require(EvaluateProbe({InputProbe::WeaklyCanonical, path, {}, {}}) == path,
          "weak path");
  std::ofstream(file) << "contents";
  fs::create_directory(directory);
  Require(EvaluateProbe({InputProbe::Exists, path, {}, {}}) == "1",
          "existing file");
  Require(EvaluateProbe(
              {InputProbe::Exists, ProbePathBytes(root / "Z"), {}, {}}) == "0",
          "exact spelling");
  Require(EvaluateProbe({InputProbe::Regular, path, {}, {}}) == "1",
          "regular file");
  Require(EvaluateProbe({InputProbe::Directory, where, {}, {}}) == "1",
          "directory");
  const auto alias = ProbePathBytes(directory / ".." / "z");
  Require(EvaluateProbe({InputProbe::Equivalent, path, alias, {}}) == "1",
          "equivalent");
  Require(EvaluateProbe({InputProbe::Canonical, alias, {}, {}}) == path,
          "canonical");
  // Independent oracle for the stored directory probe. Sort the two names,
  // append NUL and the entry kind, then prefix each field with its byte count.
  const auto expected = Agni::HashHex(std::string("7:alpha\0d3:z\0f", 14));
  Require(EvaluateProbe(listing) == expected, "listing bytes");
  Require(Agni::DirectoryListingProbe(file) == "!", "file as directory");
  fs::remove(file);
  fs::remove(directory);
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    return 2;
  }
  try {
    const auto root = std::filesystem::absolute(argv[1]);
    std::filesystem::create_directories(root);
    CheckProbes(std::filesystem::canonical(root));
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
