#include <cstddef>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>

#include "cache/input_manifest.h"
#include "cache/instance_verdict.h"
#include "cache/manifest.h"
#include "cache/partition_memo.h"
#include "cache/snapshot/package_store.h"
#include "cache/snapshot/snapshot_store.h"
#include "cache/stat_index.h"
#include "cache/stdlib_format.h"
#include "cache/summary_format.h"
#include "cache/summary_records.h"
#include "cache/surface_dependencies.h"
#include "hash.hpp"
#include "model/program.h"
#include "model/type.h"
#include "model/type_encoding.h"
#include "partition/instance_verdict.h"
#include "partition/memo.h"

namespace {
template <class Read>
void CheckRecord(const char* name, const std::string& bytes,
                 const char* expected, Read read) {
  if (crux::hash_hex(bytes) != expected) throw std::runtime_error(name);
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
  const auto standard = crux::StdSnapshotContextDigest("fixture", "stdlib");
  const auto package =
      crux::PackageSnapshotContextDigest("fixture", "pkg", "root");
  if (crux::to_hex(standard) !=
          "596ba4c2bfe3ffee81472c3007e5b580d034823117f106baf47934786e9cfcd6" ||
      crux::to_hex(package) !=
          "e193a01b712b7fa35718504e70ced5daca087fe367b87969375ef289ae6ea3a2")
    throw std::runtime_error("snapshot context bytes");
  if (standard == crux::StdSnapshotContextDigest("other", "stdlib") ||
      standard == crux::StdSnapshotContextDigest("fixture", "other") ||
      package == crux::PackageSnapshotContextDigest("other", "pkg", "root") ||
      package ==
          crux::PackageSnapshotContextDigest("fixture", "other", "root") ||
      package == crux::PackageSnapshotContextDigest("fixture", "pkg", "other"))
    throw std::runtime_error("snapshot context invalidation");
}

// Stable records captured at b1b9f931f, before splitting the cache owners.
// Bytes cover the domain/version, field order, lengths and stored digest.
void CheckFormats() {
  const auto key = crux::hash_bytes("fixture");
  const auto input = crux::hash_bytes("input");
  const auto executable = crux::hash_bytes("output");
  const crux::Manifest manifest{{{input, executable, 19}}, executable};
  CheckRecord(
      "manifest", crux::format_manifest(key, manifest).value(),
      "ae836584443ea071e3aa2f53e8890a7404ce21f08445b25b95f059a3df84ddf5",
      [&](std::string_view data) { return crux::parse_manifest(key, data); });
  CheckRecord(
      "copies", crux::format_copies(key, {{input, {"a", "z"}}}),
      "4be51185e7313b20fca01ce960d9d05c428544c9400c3b728257e94acd98369d",
      [&](std::string_view data) {
        return crux::parse_copies(key, data, data.size());
      });
  crux::InputManifest inputs;
  inputs.context = input;
  inputs.output = "app";
  inputs.cgu_manifest = input;
  inputs.cgu_count = 1;
  inputs.executable = executable;
  inputs.files.push_back({"src/main.agni", 19, input});
  CheckRecord(
      "inputs", crux::format_input_manifest(key, inputs, 4096).value(),
      "02e60d61afe5e7fe4dbbed48979425aa7c1375bd7e1112a0467038a4c6c2f1bf",
      [&](std::string_view data) {
        return crux::parse_input_manifest(key, data, data.size());
      });
  const crux::StatIndexEntry entry{"app", {}, input, executable};
  CheckRecord(
      "stats", crux::format_stat_index(key, {entry}).value(),
      "7db1a240781e02f5575c47c811f495e147a1266d2bc88dba23c00bf93cd6f644",
      [&](std::string_view data) { return crux::parse_stat_index(key, data); });
  crux::PartitionMemo memo;
  memo.slot_key = input;
  memo.program_digest = executable;
  memo.unit_inputs.push_back(input);
  memo.unit_placements.push_back(executable);
  CheckRecord(
      "partition", crux::format_partition_memo(key, memo).value(),
      "1a2321d330c170b4ebea9b69a5299e2f32efc682508e07f6378d5e494c958fe1",
      [&](std::string_view data) {
        return crux::parse_partition_memo(key, data);
      });
  crux::InstanceVerdictCache verdict;
  verdict.slot_key = input;
  CheckRecord(
      "verdict", crux::format_instance_verdict_cache(key, verdict).value(),
      "e0aa311983723d3ae73c1b7ee93f0f9f13e2aab52149092e1174ec62474c5c12",
      [&](std::string_view data) {
        return crux::parse_instance_verdict_cache(key, data);
      });
  crux::SurfaceDepManifest surfaces;
  surfaces.slot_key = input;
  CheckRecord(
      "surface", crux::format_surface_deps(key, surfaces).value(),
      "92aeb2e40e4dd92ecd7b7091b63293f38b64fda14f01c57622100485c8a5366b",
      [&](std::string_view data) {
        return crux::parse_surface_deps(key, data, data.size());
      });
  crux::SummaryFile summaries;
  summaries.units.emplace_back();
  CheckRecord(
      "summaries", crux::format_summaries(key, summaries),
      "65cb970c6d07c6a956ce6c82767a51402019408be30dbb6e53387372fa3995da",
      [&](std::string_view data) {
        return crux::parse_summaries(key, data, data.size());
      });

  // Captured before moving the shared stdlib cache at 8a0f610d1.
  CheckRecord(
      "stdlib object metadata",
      crux::format_std_object_meta(key, {19, executable}),
      "643c917a15330d3710adc7fb85cca69e52cfac906013cebb284b993db983d25c",
      [&](std::string_view data) {
        return crux::parse_std_object_meta(key, data);
      });
  CheckRecord(
      "stdlib callees", crux::format_std_callees(key, {"a", "z"}),
      "00f0e673f2529560dfc3666fc6dae2fe3a84c901b1918ed62c4e314b1b182820",
      [&](std::string_view data) {
        return crux::parse_std_callees(key, data, data.size());
      });
}
}  // namespace
int main() try {
  CheckFormats();
  CheckSnapshotKeys();
  crux::Program program;
  const auto decoded = crux::DecodeMemoType(program, "N3:i32");
  if (!decoded || *decoded != crux::Type{"i32"} ||
      crux::encode_memo_type(program, *decoded) != "N3:i32") {
    throw std::runtime_error("type identity");
  }
  for (const char* invalid :
       {"", "N3:i3", "N3:i32!", "N0:", "N999999999999999999999999:i32"}) {
    if (crux::DecodeMemoType(program, invalid)) {
      throw std::runtime_error("invalid type identity accepted");
    }
  }
  return 0;
} catch (const std::exception& error) {
  std::fprintf(stderr, "%s\n", error.what());
  return 1;
}
