#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "base/hash.h"
#include "cache/products.h"
#include "link/dev_deps.h"
#include "link/response_file.h"
#include "link/std_bundle.h"
#include "platform/files.h"

namespace {
namespace fs = std::filesystem;

void Require(bool ok, const char* context) {
  if (!ok) {
    std::fprintf(stderr, "link contract failed at %s\n", context);
    std::exit(EXIT_FAILURE);
  }
}

void CheckMetadata(const fs::path& root) {
  const crux::Digest secret = crux::HashBytes("link contract fixture");
  std::vector<crux::StdBundleMember> members;
  for (const std::string data : {"even", "odd"}) {
    const auto file = root / (data + ".o");
    const auto wrote = crux::TryWriteWholeFile(file, data);
    Require(wrote.has_value(), "write member");
    members.push_back(
        {crux::HashBytes(data), crux::ProductDigest(secret, data), file});
  }
  const auto bundle_key =
      crux::StdBundleKey(secret, "x86_64-unknown-linux-gnu", "x86_64", members);
  const auto bundle =
      crux::WriteStdBundleArchive(secret, members, root / "bundle.a", false);
  Require(bundle.has_value(), "archive emission");
  const std::string meta = crux::FormatStdBundleMeta(secret, *bundle);
  crux::DevDepsKeyInput deps;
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
  const auto key = crux::DevDepsKey(secret, deps);
  const crux::DevDepsMeta pair{*bundle, {members.front().product_digest, 4}};
  const auto sidecar = crux::FormatDevDepsMeta(secret, pair);
  // Captured before extracting the native linker. The data is synthetic,
  // path-independent and identical on both supported hosts.
  Require(
      crux::ToHex(bundle_key) ==
          "f912bfc76d64c5f22e7ebb957b21e85f521aadb628eb306e8f271958185ca2d8",
      "bundle key");
  Require(
      crux::ToHex(bundle->digest) ==
          "c01b2659f21dfe7e141257c74c72e98bb9518bd5fb82f55bbabac0314f4f822b",
      "archive bytes");
  Require(
      crux::HashHex(meta) ==
          "72fcafc52660f1eab6bcf95279b2dfc8fc7388e3f2d939a84589c5a796c69a06",
      "bundle metadata");
  Require(
      crux::ToHex(key) ==
          "16b25218b4cec31807233cbd4f6451d1b95d066b748a30151c52a4715ab59aeb",
      "dev deps key");
  Require(
      crux::HashHex(sidecar) ==
          "0af08702d281acb21076d51c3dff334354a58d228984388bbaebd7153deaf2ad",
      "dev deps metadata");
  Require(crux::MatchesCachedProduct(secret, nullptr, root / "bundle.a",
                                     bundle->size, *bundle),
          "verified archive");
  Require(!crux::MatchesCachedProduct(secret, nullptr, root / "bundle.a",
                                      bundle->size - 1, *bundle),
          "archive read bound");
  auto stale = *bundle;
  ++stale.size;
  Require(!crux::MatchesCachedProduct(secret, nullptr, root / "bundle.a",
                                      stale.size, stale),
          "recorded size mismatch");
  const auto wrong = crux::HashBytes("different key");
  Require(!crux::ParseStdBundleMeta(wrong, meta), "bundle under wrong key");
  Require(!crux::ParseDevDepsMeta(wrong, sidecar), "pair under wrong key");
  deps.system_links = {"a", "b"};
  std::swap(deps.std_members.front(), deps.std_members.back());
  std::swap(deps.vendor_members.front(), deps.vendor_members.back());
  Require(crux::DevDepsKey(secret, deps) == key, "normalized dependency order");
  const auto wrote = crux::TryWriteWholeFile(members.back().path, "bad");
  Require(wrote.has_value(), "overwrite member");
  Require(
      !crux::WriteStdBundleArchive(secret, members, root / "stale.a", false),
      "same-size stale member");
}

void CheckQuoting() {
  Require(crux::ResponseFileArgument("") == "\"\"", "empty argument");
  Require(crux::ResponseFileArgument("a b") == "\"a b\"", "spaces");
  Require(crux::ResponseFileArgument("a\\") == "\"a\\\\\"",
          "trailing backslash");
  Require(crux::ResponseFileArgument("a\\\"b") == "\"a\\\\\\\"b\"",
          "escaped quote");
#ifdef _WIN32
  Require(crux::ResponseFileArgument("a\\b") == "\"a\\b\"", "Windows path");
#else
  Require(crux::ResponseFileArgument("a\\b") == "\"a\\\\b\"", "GNU path");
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
