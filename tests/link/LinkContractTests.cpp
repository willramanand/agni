#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/products.h"
#include "link/DevDeps.hpp"
#include "link/ResponseFile.hpp"
#include "link/StdBundle.hpp"
#include "platform/Files.hpp"

namespace {
namespace fs = std::filesystem;

void Require(bool ok, const char* context) {
  if (!ok) {
    std::fprintf(stderr, "link contract failed at %s\n", context);
    std::exit(EXIT_FAILURE);
  }
}

void CheckMetadata(const fs::path& root) {
  const Agni::Digest secret = Agni::HashBytes("link contract fixture");
  std::vector<Agni::StdBundleMember> members;
  for (const std::string data : {"even", "odd"}) {
    const auto file = root / (data + ".o");
    const auto wrote = Agni::TryWriteWholeFile(file, data);
    Require(wrote.has_value(), "write member");
    members.push_back(
        {Agni::HashBytes(data), Agni::ProductDigest(secret, data), file});
  }
  const auto bundle_key =
      Agni::StdBundleKey(secret, "x86_64-unknown-linux-gnu", "x86_64", members);
  const auto bundle =
      Agni::WriteStdBundleArchive(secret, members, root / "bundle.a", false);
  Require(bundle.has_value(), "archive emission");
  const std::string meta = Agni::FormatStdBundleMeta(secret, *bundle);
  Agni::DevDepsKeyInput deps;
  deps.triple = "x86_64-pc-windows-msvc";
  deps.arch = "x86_64";
  deps.debug_name = "lines";
  deps.linker_identity = "test linker";
  deps.runtime_fp = "runtime";
  deps.int128_fp = "builtins";
  deps.system_links = {"b", "a", "b"};
  deps.std_members = members;
  deps.vendor_members = {{"z.lib", "z", {}}, {"a.lib", "a", {}}};
  deps.include_runtime = true;
  const auto key = Agni::DevDepsKey(secret, deps);
  const Agni::DevDepsMeta pair{*bundle, {members.front().product_digest, 4}};
  const auto sidecar = Agni::FormatDevDepsMeta(secret, pair);
  // Captured before extracting the native linker. The data is synthetic,
  // path-independent and identical on both supported hosts.
  Require(
      Agni::ToHex(bundle_key) ==
          "f912bfc76d64c5f22e7ebb957b21e85f521aadb628eb306e8f271958185ca2d8",
      "bundle key");
  Require(
      Agni::ToHex(bundle->digest) ==
          "c01b2659f21dfe7e141257c74c72e98bb9518bd5fb82f55bbabac0314f4f822b",
      "archive bytes");
  Require(
      Agni::HashHex(meta) ==
          "72fcafc52660f1eab6bcf95279b2dfc8fc7388e3f2d939a84589c5a796c69a06",
      "bundle metadata");
  Require(
      Agni::ToHex(key) ==
          "16b25218b4cec31807233cbd4f6451d1b95d066b748a30151c52a4715ab59aeb",
      "dev deps key");
  Require(
      Agni::HashHex(sidecar) ==
          "0af08702d281acb21076d51c3dff334354a58d228984388bbaebd7153deaf2ad",
      "dev deps metadata");
  Require(Agni::MatchesCachedProduct(secret, nullptr, root / "bundle.a",
                                     bundle->size, *bundle),
          "verified archive");
  Require(!Agni::MatchesCachedProduct(secret, nullptr, root / "bundle.a",
                                      bundle->size - 1, *bundle),
          "archive read bound");
  auto stale = *bundle;
  ++stale.size;
  Require(!Agni::MatchesCachedProduct(secret, nullptr, root / "bundle.a",
                                      stale.size, stale),
          "recorded size mismatch");
  const auto wrong = Agni::HashBytes("different key");
  Require(!Agni::ParseStdBundleMeta(wrong, meta), "bundle under wrong key");
  Require(!Agni::ParseDevDepsMeta(wrong, sidecar), "pair under wrong key");
  deps.system_links = {"a", "b"};
  std::swap(deps.std_members.front(), deps.std_members.back());
  std::swap(deps.vendor_members.front(), deps.vendor_members.back());
  Require(Agni::DevDepsKey(secret, deps) == key, "normalized dependency order");
  const auto wrote = Agni::TryWriteWholeFile(members.back().path, "bad");
  Require(wrote.has_value(), "overwrite member");
  Require(
      !Agni::WriteStdBundleArchive(secret, members, root / "stale.a", false),
      "same-size stale member");
}

void CheckQuoting() {
  Require(Agni::ResponseFileArgument("") == "\"\"", "empty argument");
  Require(Agni::ResponseFileArgument("a b") == "\"a b\"", "spaces");
  Require(Agni::ResponseFileArgument("a\\") == "\"a\\\\\"",
          "trailing backslash");
  Require(Agni::ResponseFileArgument("a\\\"b") == "\"a\\\\\\\"b\"",
          "escaped quote");
#ifdef _WIN32
  Require(Agni::ResponseFileArgument("a\\b") == "\"a\\b\"", "Windows path");
#else
  Require(Agni::ResponseFileArgument("a\\b") == "\"a\\\\b\"", "GNU path");
#endif
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    return 2;
  }
  try {
    const fs::path root(argv[1]);
    fs::create_directories(root);
    CheckMetadata(root);
    CheckQuoting();
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
