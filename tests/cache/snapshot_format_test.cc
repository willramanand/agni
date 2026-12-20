#include <cstddef>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cache/snapshot/format.h"
#include "cache/snapshot/package_store.h"
#include "cache/snapshot/references.h"
#include "cache/snapshot/snapshot_store.h"
#include "hash.hpp"
#include "model/function.h"
#include "model/module.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "platform/file_stat.h"
#include "source/source_file.h"
#include "source/span.h"

namespace {
static_assert(crux::std_snapshot_version == 23);
static_assert(crux::pkg_snapshot_version == 11);

void Require(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

void CheckSnapshot(bool package) {
  const std::filesystem::path root = "fixture";
  const auto file = root / "std" / "sample.agni";
  crux::Program program;
  program.phases_complete = true;
  program.borrows_checked = true;
  program.units.push_back(std::make_unique<crux::Unit>());
  auto unit = std::make_unique<crux::Unit>();
  unit->storage = std::make_unique<crux::Source>();
  unit->source = unit->storage.get();
  unit->source->text = "module std::sample;\npub fn answer(): i32;\n";
  unit->source->path = file.string();
  unit->origin.read_stat = crux::FileStatMeta{};
  unit->origin.read_stat->size = unit->source->text.size();
  unit->module.name = "std.sample";
  unit->shipped_std = !package;
  if (package) unit->package_id = "demo";
  auto& fn = unit->module.functions.emplace_back();
  fn.name = "answer";
  fn.link_name = "sample.answer";
  fn.public_symbol = true;
  fn.result = crux::Type{"i32"};
  fn.span = {20, 41};
  unit->inactive_spans.push_back({1, 4});
  program.units.push_back(std::move(unit));

  const auto secret = crux::hash_bytes("snapshot fixture");
  const auto context = crux::hash_bytes("snapshot context");
  const auto bytes =
      package ? crux::serialize_package_snapshot(secret, context, "demo", root,
                                                 {}, {}, program)
              : crux::serialize_std_snapshot(secret, context, program, root);
  Require(bytes.has_value(), "serializing fixture");
  auto parse = [&](std::string data) {
    if (!package)
      return crux::parse_std_snapshot(secret, context, std::move(data));
    auto outer =
        crux::parse_package_snapshot(secret, "demo", context, std::move(data));
    return outer ? std::optional<crux::StdSnapshot>(std::move(outer->bundle))
                 : std::nullopt;
  };
  const std::string_view magic(package ? "CXPK01\0\0" : "CXMD01\0\0", 8);
  const char version = package ? 11 : 23;
  Require(bytes->size() >= 48 && bytes->starts_with(magic) &&
              (*bytes)[8] == version &&
              bytes->substr(9, 7) == std::string(7, '\0'),
          "wire magic, little-endian version and flags");
  for (int delta : {-1, 1}) {
    auto changed = *bytes;
    changed[8] = static_cast<char>(version + delta);
    Require(!parse(std::move(changed)), "unsupported snapshot version");
  }
  auto flagged = *bytes;
  flagged[12] = 1;
  Require(!parse(std::move(flagged)), "unknown snapshot flags");
  for (size_t end = 0; end < bytes->size(); ++end) {
    Require(!parse(bytes->substr(0, end)), "truncated container");
  }
  auto snapshot = parse(*bytes);
  Require(snapshot && snapshot->units.size() == 1, "reading fixture");
  auto& index = snapshot->units.front();
  const auto blob =
      snapshot->raw_view().substr(index.blob_offset, index.blob_size);
  const auto tables =
      snapshot->raw_view().substr(snapshot->prog_offset, snapshot->prog_size);
  // Recorded before splitting std_snapshot.cpp at 127d6316c. The enclosing
  // manifest includes a wall-clock timestamp. These payloads are deterministic.
  Require(blob.size() == 126 && crux::hash_hex(blob) ==
                                    "6bb59470ddbddff3b0bddadf3e8ed81b3b3967105a"
                                    "4aabf0a562d1a459b08b93",
          "unit wire bytes");
  Require(tables.size() == 19 && crux::hash_hex(tables) ==
                                     "8889cccff881662bea300cf9973c7790ccb90002d"
                                     "4fb29ff0860680e6db2582e",
          "program tables wire bytes");
  crux::Source source;
  crux::Module module;
  std::vector<crux::Span> inactive;
  crux::StdSnapshotUnitFixups fixups;
  auto decode = [&] {
    return snapshot->decode_unit(0, file, source, module, inactive, fixups);
  };
  for (index.blob_size = 0; index.blob_size < blob.size(); ++index.blob_size) {
    Require(!decode(), "truncated unit payload");
  }
  Require(decode(), "decoding unit");
  Require(module.name == "std.sample" && module.functions.size() == 1 &&
              module.functions.front().name == "answer" &&
              module.functions.front().span.start == 20 &&
              module.functions.front().result.name == "i32" &&
              inactive.size() == 1 && inactive.front().start == 1 &&
              inactive.front().end == 4,
          "decoded unit fields");
}
}  // namespace
int main() try {
  CheckSnapshot(false);
  CheckSnapshot(true);
  return 0;
} catch (const std::exception& error) {
  std::fprintf(stderr, "%s\n", error.what());
  return 1;
}
