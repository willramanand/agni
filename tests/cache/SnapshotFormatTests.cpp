#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/References.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace {
static_assert(Agni::kStdSnapshotVersion == 23);
static_assert(Agni::kPkgSnapshotVersion == 11);

bool Require(bool ok, const char* message) {
  if (!ok) {
    std::fprintf(stderr, "%s\n", message);
    return false;
  }
  return true;
}

bool CheckSnapshot(bool package) {
  const std::filesystem::path root = "fixture";
  const auto file = root / "std" / "sample.agni";
  Agni::Program program;
  program.m_PhasesComplete = true;
  program.m_BorrowsChecked = true;
  program.m_Units.push_back(std::make_unique<Agni::Unit>());
  auto unit = std::make_unique<Agni::Unit>();
  unit->m_Storage = std::make_unique<Agni::Source>();
  unit->m_Source = unit->m_Storage.get();
  unit->m_Source->m_Text = "module std::sample;\npub fn answer(): i32;\n";
  unit->m_Source->m_Path = file.string();
  unit->m_Origin.m_ReadStat = Agni::FileStatMeta{};
  unit->m_Origin.m_ReadStat->m_Size = unit->m_Source->m_Text.size();
  unit->m_Module.m_Name = "std.sample";
  unit->m_ShippedStd = !package;
  if (package) unit->m_PackageId = "demo";
  auto& fn = unit->m_Module.m_Functions.emplace_back();
  fn.m_Name = "answer";
  fn.m_LinkName = "sample.answer";
  fn.m_PublicSymbol = true;
  fn.m_Result = Agni::Type{"i32"};
  fn.m_Span = {20, 41};
  unit->m_InactiveSpans.push_back({1, 4});
  program.m_Units.push_back(std::move(unit));

  const auto secret = Agni::HashBytes("snapshot fixture");
  const auto context = Agni::HashBytes("snapshot context");
  const auto bytes =
      package ? Agni::SerializePackageSnapshot(secret, context, "demo", root,
                                               {}, {}, program)
              : Agni::SerializeStdSnapshot(secret, context, program, root);
  if (!Require(bytes.has_value(), "serializing fixture")) return false;
  auto parse = [&](std::string data) {
    if (!package)
      return Agni::ParseStdSnapshot(secret, context, std::move(data));
    auto outer =
        Agni::ParsePackageSnapshot(secret, "demo", context, std::move(data));
    return outer ? std::optional<Agni::StdSnapshot>(std::move(outer->bundle))
                 : std::nullopt;
  };
  const std::string_view magic(package ? "CXPK01\0\0" : "CXMD01\0\0", 8);
  const char version = package ? 11 : 23;
  if (!Require(bytes->size() >= 48 && bytes->starts_with(magic) &&
                   (*bytes)[8] == version &&
                   bytes->substr(9, 7) == std::string(7, '\0'),
               "wire magic, little-endian version and flags"))
    return false;
  for (int delta : {-1, 1}) {
    auto changed = *bytes;
    changed[8] = static_cast<char>(version + delta);
    if (!Require(!parse(std::move(changed)), "unsupported snapshot version"))
      return false;
  }
  auto flagged = *bytes;
  flagged[12] = 1;
  if (!Require(!parse(std::move(flagged)), "unknown snapshot flags"))
    return false;
  for (size_t end = 0; end < bytes->size(); ++end) {
    if (!Require(!parse(bytes->substr(0, end)), "truncated container"))
      return false;
  }
  auto snapshot = parse(*bytes);
  if (!Require(snapshot && snapshot->units.size() == 1, "reading fixture"))
    return false;
  auto& index = snapshot->units.front();
  const auto blob =
      snapshot->RawView().substr(index.blob_offset, index.blob_size);
  const auto tables =
      snapshot->RawView().substr(snapshot->prog_offset, snapshot->prog_size);
  // Recorded before splitting std_snapshot.cpp at 127d6316c. The enclosing
  // manifest includes a wall-clock timestamp. These payloads are deterministic.
  if (!Require(blob.size() == 126 && Agni::HashHex(blob) ==
                                         "6bb59470ddbddff3b0bddadf3e8ed81b3b396"
                                         "7105a4aabf0a562d1a459b08b93",
               "unit wire bytes"))
    return false;
  if (!Require(tables.size() == 19 && Agni::HashHex(tables) ==
                                          "8889cccff881662bea300cf9973c7790ccb9"
                                          "0002d4fb29ff0860680e6db2582e",
               "program tables wire bytes"))
    return false;
  Agni::Source source;
  Agni::Module module;
  std::vector<Agni::Span> inactive;
  Agni::StdSnapshotUnitFixups fixups;
  auto decode = [&] {
    return snapshot->DecodeUnit(0, file, source, module, inactive, fixups);
  };
  for (index.blob_size = 0; index.blob_size < blob.size(); ++index.blob_size) {
    if (!Require(!decode(), "truncated unit payload")) return false;
  }
  if (!Require(decode(), "decoding unit")) return false;
  return Require(module.m_Name == "std.sample" && module.m_Functions.size() == 1 &&
                     module.m_Functions.front().m_Name == "answer" &&
                     module.m_Functions.front().m_Span.m_Start == 20 &&
                     module.m_Functions.front().m_Result.m_Name == "i32" &&
                     inactive.size() == 1 && inactive.front().m_Start == 1 &&
                     inactive.front().m_End == 4,
                 "decoded unit fields");
}
}  // namespace
int main() { return (CheckSnapshot(false) && CheckSnapshot(true)) ? 0 : 1; }
