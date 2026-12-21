#include <cstddef>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>

#include "base/Hash.hpp"
#include "cache/InputManifest.hpp"
#include "cache/InstanceVerdict.hpp"
#include "cache/Manifest.hpp"
#include "cache/PartitionMemo.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/StatIndex.hpp"
#include "cache/StdlibFormat.hpp"
#include "cache/SummaryFormat.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "model/BodySummary.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "partition/InstanceVerdict.hpp"
#include "partition/Memo.hpp"

namespace {
template <class Read>
void CheckRecord(const char* name, const std::string& bytes,
                 const char* expected, Read read) {
  if (Agni::HashHex(bytes) != expected) throw std::runtime_error(name);
  if (!read(bytes)) throw std::runtime_error(name);
  if (read(bytes + "!")) throw std::runtime_error(name);
  for (size_t n = 0; n < bytes.size(); ++n) {
    if (read(std::string_view(bytes).substr(0, n)))
      throw std::runtime_error(name);
  }
}
// Captured at 04d41e742. Both keys include the strict capability policy.
// Relative roots keep the expected bytes independent of the checkout.
void CheckSnapshotKeys() {
  const auto standard = Agni::StdSnapshotContextDigest("fixture", "stdlib");
  const auto package =
      Agni::PackageSnapshotContextDigest("fixture", "pkg", "root");
  if (Agni::ToHex(standard) !=
          "596ba4c2bfe3ffee81472c3007e5b580d034823117f106baf47934786e9cfcd6" ||
      Agni::ToHex(package) !=
          "e193a01b712b7fa35718504e70ced5daca087fe367b87969375ef289ae6ea3a2")
    throw std::runtime_error("snapshot context bytes");
  if (standard == Agni::StdSnapshotContextDigest("other", "stdlib") ||
      standard == Agni::StdSnapshotContextDigest("fixture", "other") ||
      package == Agni::PackageSnapshotContextDigest("other", "pkg", "root") ||
      package ==
          Agni::PackageSnapshotContextDigest("fixture", "other", "root") ||
      package == Agni::PackageSnapshotContextDigest("fixture", "pkg", "other"))
    throw std::runtime_error("snapshot context invalidation");
}

// Stable records captured at b1b9f931f, before splitting the cache owners.
// Bytes cover the domain/version, field order, lengths and stored digest.
void CheckFormats() {
  const auto key = Agni::HashBytes("fixture");
  const auto input = Agni::HashBytes("input");
  const auto executable = Agni::HashBytes("output");
  const Agni::Manifest manifest{{{input, executable, 19}}, executable};
  CheckRecord(
      "manifest", Agni::FormatManifest(key, manifest).value(),
      "ae836584443ea071e3aa2f53e8890a7404ce21f08445b25b95f059a3df84ddf5",
      [&](std::string_view data) { return Agni::ParseManifest(key, data); });
  CheckRecord(
      "copies", Agni::FormatCopies(key, {{input, {"a", "z"}}}),
      "4be51185e7313b20fca01ce960d9d05c428544c9400c3b728257e94acd98369d",
      [&](std::string_view data) {
        return Agni::ParseCopies(key, data, data.size());
      });
  Agni::InputManifest inputs;
  inputs.context = input;
  inputs.output = "app";
  inputs.cgu_manifest = input;
  inputs.cgu_count = 1;
  inputs.executable = executable;
  inputs.files.push_back({"src/main.agni", 19, input});
  CheckRecord(
      "inputs", Agni::FormatInputManifest(key, inputs, 4096).value(),
      "02e60d61afe5e7fe4dbbed48979425aa7c1375bd7e1112a0467038a4c6c2f1bf",
      [&](std::string_view data) {
        return Agni::ParseInputManifest(key, data, data.size());
      });
  const Agni::StatIndexEntry entry{"app", {}, input, executable};
  CheckRecord(
      "stats", Agni::FormatStatIndex(key, {entry}).value(),
      "7db1a240781e02f5575c47c811f495e147a1266d2bc88dba23c00bf93cd6f644",
      [&](std::string_view data) { return Agni::ParseStatIndex(key, data); });
  Agni::PartitionMemo memo;
  memo.m_SlotKey = input;
  memo.m_ProgramDigest = executable;
  memo.m_UnitInputs.push_back(input);
  memo.m_UnitPlacements.push_back(executable);
  CheckRecord(
      "partition", Agni::FormatPartitionMemo(key, memo).value(),
      "1a2321d330c170b4ebea9b69a5299e2f32efc682508e07f6378d5e494c958fe1",
      [&](std::string_view data) {
        return Agni::ParsePartitionMemo(key, data);
      });
  Agni::InstanceVerdictCache verdict;
  verdict.m_SlotKey = input;
  CheckRecord(
      "verdict", Agni::FormatInstanceVerdictCache(key, verdict).value(),
      "e0aa311983723d3ae73c1b7ee93f0f9f13e2aab52149092e1174ec62474c5c12",
      [&](std::string_view data) {
        return Agni::ParseInstanceVerdictCache(key, data);
      });
  Agni::SurfaceDepManifest surfaces;
  surfaces.slot_key = input;
  CheckRecord(
      "surface", Agni::FormatSurfaceDeps(key, surfaces).value(),
      "92aeb2e40e4dd92ecd7b7091b63293f38b64fda14f01c57622100485c8a5366b",
      [&](std::string_view data) {
        return Agni::ParseSurfaceDeps(key, data, data.size());
      });
  Agni::SummaryFile summaries;
  summaries.m_Units.emplace_back();
  CheckRecord(
      "summaries", Agni::FormatSummaries(key, summaries),
      "65cb970c6d07c6a956ce6c82767a51402019408be30dbb6e53387372fa3995da",
      [&](std::string_view data) {
        return Agni::ParseSummaries(key, data, data.size());
      });

  // Captured before moving the shared stdlib cache at 8a0f610d1.
  CheckRecord(
      "stdlib object metadata",
      Agni::FormatStdObjectMeta(key, {19, executable}),
      "643c917a15330d3710adc7fb85cca69e52cfac906013cebb284b993db983d25c",
      [&](std::string_view data) {
        return Agni::ParseStdObjectMeta(key, data);
      });
  CheckRecord(
      "stdlib callees", Agni::FormatStdCallees(key, {"a", "z"}),
      "00f0e673f2529560dfc3666fc6dae2fe3a84c901b1918ed62c4e314b1b182820",
      [&](std::string_view data) {
        return Agni::ParseStdCallees(key, data, data.size());
      });
}
}  // namespace
int main() try {
  CheckFormats();
  CheckSnapshotKeys();
  Agni::Program program;
  const auto decoded = Agni::DecodeMemoType(program, "N3:i32");
  if (!decoded || *decoded != Agni::Type{"i32"} ||
      Agni::EncodeMemoType(program, *decoded) != "N3:i32") {
    throw std::runtime_error("type identity");
  }
  for (const char* invalid :
       {"", "N3:i3", "N3:i32!", "N0:", "N999999999999999999999999:i32"}) {
    if (Agni::DecodeMemoType(program, invalid)) {
      throw std::runtime_error("invalid type identity accepted");
    }
  }
  return 0;
} catch (const std::exception& error) {
  std::fprintf(stderr, "%s\n", error.what());
  return 1;
}
