#include "modules/Load.hpp"

#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "cache/snapshot/package_store.h"
#include "cache/snapshot/snapshot_store.h"
#include "daemon.hpp"
#include "daemon/module_cache.h"
#include "diagnostics/Diagnostic.hpp"
#include "driver/module_session.h"
#include "driver/module_snapshots.h"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "modules/Discovery.hpp"
#include "modules/LoadObserver.hpp"
#include "modules/SourceProvider.hpp"
#include "source/BodySkips.hpp"
#include "source/ModuleLookup.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceOrigin.hpp"
#include "source/Span.hpp"
#include "support/StageTimer.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Token.hpp"
#include "target.hpp"

namespace Agni {
namespace {
namespace fs = std::filesystem;
void Require(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

struct Files final : SourceProvider {
  fs::path root;
  std::unordered_map<std::string, std::string> open;
  Files() {
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    root = fs::canonical(fs::temp_directory_path()) /
           ("agni-module-load-" + std::to_string(stamp));
    Require(fs::create_directory(root), "create private scratch directory");
  }
  ~Files() override {
    std::error_code error;
    fs::remove_all(root, error);
  }
  const std::string* Text(const fs::path& path) const override {
    const auto it = open.find(path.filename().string());
    return it == open.end() ? nullptr : &it->second;
  }
  void Write(const char* file, const std::string& value) const {
    std::ofstream stream(root / file, std::ios::binary);
    stream << value;
    stream.close();
    Require(stream.good(), "write source fixture");
  }
  Source Entry(const std::string& value) const {
    Write("main.agni", value);
    return Source{(root / "main.agni").string(), value, {}};
  }
};

Module Read(Source& entry) {
  Require(entry.TryValidate(), "validate entry");
  std::vector<Token> tokens;
  Require(TryLex(entry, tokens), "lex entry");
  Module module;
  Require(TryParse(entry, tokens, module), "parse entry");
  return module;
}

struct Reports final : LoadObserver {
  std::vector<std::string> events;
  mutable StageMap times;

  void Begin(size_t loaded) override {
    events.push_back("begin:" + std::to_string(loaded));
  }
  void Advance(const std::string& path) override {
    events.push_back(fs::path(path).filename().string());
  }
  void End() noexcept override { ended = true; }
  StageMap* Timings() const noexcept override { return &times; }
  bool ended = false;
};

const ModuleReuse kUnusedReuse{
    [](const fs::path&, size_t, ModuleAstLookup&) -> bool {
      throw std::runtime_error("unexpected lookup");
    },
    [](const BodySkips*, const fs::path&, const ModuleAstLookup&,
       const Source&,
       Module&) -> bool { throw std::runtime_error("unexpected reuse"); },
    [](const fs::path&, const FileStatMeta&, const Source&,
       const std::vector<Span>&, const Module&) {
      throw std::runtime_error("unexpected publication");
    }};

void Observers() {
  Files files;
  files.open["helper.agni"] = "module helper;";
  // Overlay resolution never consults the daemon. Use a fresh observer per
  // walk, and ensure teardown occurs even when the final diagnostic stops the
  // load.
  for (const bool fail : {false, true}) {
    Reports reports;
    SessionSnapshots snapshots(nullptr, nullptr, nullptr);
    auto entry = files.Entry(fail ? "module app; import helper; import missing;"
                                  : "module app; import helper;");
    Program program;
    const LoadOutcome outcome =
        TryDiscoverModules(entry, Read(entry), files.root, nullptr,
                           BuildConfig{&host_target()}, kUnusedReuse, reports,
                           snapshots, {.sources = &files}, program);
    Require(outcome != LoadOutcome::kCancelled, "unexpected cancellation");
    const bool stopped = outcome == LoadOutcome::kStopped;
    Require(stopped == fail && reports.ended,
            "end progress after success and Stop");
    Require(
        reports.events == std::vector<std::string>{"begin:1", "helper.agni"},
        "count only the entry and the opened module");
    Require(reports.times.size() == 3 &&
                reports.times.contains("load_modules.read") &&
                reports.times.contains("load_modules.lex") &&
                reports.times.contains("load_modules.parse"),
            "all serial phases reported to this walk");
  }
}
void Discovery() {
  Files files;
  files.Write("leaf.agni", "module leaf;");
  files.Write("left.agni", "module wrong;");
  files.open["left.agni"] = "module left; import leaf;";
  files.open["right.agni"] = "module right; import leaf;";
  Source entry = files.Entry("module app; import left; import right;");
  const Program program = LoadProgram(entry, Read(entry), files.root, nullptr,
                                      host_target(), files);
  Require(entry.m_Diagnostics.empty() && program.units.size() == 4,
          "diamond import loaded once");
  const auto& units = program.units;
  Require(units[1]->module.name == "left" && units[2]->module.name == "leaf" &&
              units[3]->module.name == "right",
          "import walk order");
  Require(
      units[1]->imports.at("leaf") == 2 && units[3]->imports.at("leaf") == 2,
      "shared target identity");
  Require(!units[1]->origin.m_DiskStamp && !units[3]->origin.m_DiskStamp &&
              units[2]->origin.m_DiskStamp,
          "overlay shadows disk and missing path, only disk gets a stamp");
}

void Partial() {
  Files files;
  files.Write("bad.agni", "module other;");
  files.Write("valid.agni", "module valid;");
  Source entry =
      files.Entry("module app; import missing; import bad; import valid;");
  const Program program = LoadProgramPartial(entry, Read(entry), files.root,
                                             nullptr, host_target(), files);
  Require(entry.m_Diagnostics.size() == 2 &&
              entry.m_Diagnostics[0].m_Code == "E0110" &&
              entry.m_Diagnostics[1].m_Code == "E0112",
          "partial diagnostics in source order");
  Require(program.units.size() == 2 && program.units[0]->imports.size() == 1 &&
              program.units[0]->imports.at("valid") == 1 &&
              program.units[1]->module.name == "valid",
          "drop failed import and retain later module");
}

void Reject(const std::string& declaration, std::string_view code) {
  Files files;
  Source entry = files.Entry(declaration);
  auto parsed = Read(entry);
  // Hydrated modules may carry a legacy visibility restriction. A written
  // pub(std) would instead trigger a parser diagnostic before admission.
  Require(entry.m_Diagnostics.empty(), "clean admission input");
  parsed.std_only.emplace_back("hidden", Span{0, 6});
  Reports reports;
  SessionSnapshots snapshots(nullptr, nullptr, nullptr);
  Program program;
  const LoadOutcome outcome =
      TryDiscoverModules(entry, std::move(parsed), files.root, nullptr,
                         BuildConfig{&host_target()}, kUnusedReuse, reports,
                         snapshots, {}, program);
  Require(outcome == LoadOutcome::kStopped, "admitted reserved declaration");
  Require(entry.m_Diagnostics.size() == 1 && entry.m_Diagnostics[0].m_Code == code,
          "admission order and identity");
}

struct Lazy final : BodySkips {
  std::vector<Span> SkippedBodies(const Source& source) const override {
    return {{source.m_Text.find('{'), source.m_Text.find('}') + 1}};
  }
  void ForgetSource(const Source&) const override {}
};
void Reuse() {
  Files files;
  files.Write("helper.agni", "module helper; pub fn pick(): i32 { return 1; }");
  daemon_set_server_process(true);
  auto run = [&](const BodySkips* skips, bool overlay = false) {
    Source entry = files.Entry("module app; import helper;");
    const BuildConfig build{&host_target()};
    const Program program =
        overlay
            ? LoadProgram(entry, Read(entry), files.root, nullptr, build, files)
            : LoadProgram(entry, Read(entry), files.root, nullptr, build,
                          skips);
    Require(program.units.size() == 2 && entry.m_Diagnostics.empty(),
            "successful repeated load");
    return program.units[1]->source->m_Text;
  };
  const auto original = run(nullptr);
  DaemonResetAstReuseCount();
  Require(run(nullptr) == original && DaemonAstReuseCount() == 1,
          "reused matching AST");
  const Lazy skips;
  DaemonResetAstReuseCount();
  Require(run(&skips) == original && DaemonAstReuseCount() == 0 &&
              DaemonAstMissCount() != 0,
          "changed body skip misses the AST");
  files.open["helper.agni"] = "module helper; pub fn hot() {}";
  DaemonResetAstReuseCount();
  Require(run(nullptr, true) == files.open.at("helper.agni") &&
              DaemonAstReuseCount() == 0,
          "overlay wins over cached AST");
  files.Write("helper.agni", "module helper; pub fn changed() {}");
  Require(run(nullptr) == "module helper; pub fn changed() {}" &&
              DaemonAstReuseCount() == 0,
          "changed source invalidates old AST");
  daemon_set_server_process(false);
}

void PackageReuse() {
  Files files;
  files.Write("child.agni", "module child;");
  Source entry = files.Entry("module app; import child;");
  SourcePlan plan;
  plan.m_EntryPackage = "root";
  auto& package = plan.m_Packages["root"];
  package.m_Root = package.m_SourceRoot = files.root;
  package.m_Entry = entry.m_Path;
  auto original =
      LoadProgram(entry, Read(entry), files.root, &plan, host_target());
  // Empty test modules have no semantic work. Use the real writer and reader
  // so a successful load has resolved source metadata and deferred links.
  original.phases_complete = true;
  original.borrows_checked = true;
  const auto secret = HashBytes("module loader test");
  const auto context = HashBytes("module context");
  auto encoded = SerializePackageSnapshot(secret, context, "root", files.root,
                                          {}, {}, original);
  Require(encoded.has_value(), "write module fixture");
  auto snapshot =
      ParsePackageSnapshot(secret, "root", context, std::move(*encoded));
  Require(snapshot.has_value(), "read module fixture");
  const std::unordered_map<std::string, const PackageSnapshot*> snapshots{
      {"root", &*snapshot}};
  const std::unordered_map<std::string, fs::path> roots{{"root", files.root}};
  auto load = [&](Source& source, bool with_roots = true) {
    return LoadProgramWithPkgSnapshots(
        source, Read(source), files.root, &plan, BuildConfig{&host_target()},
        nullptr, nullptr, &snapshots, with_roots ? &roots : nullptr);
  };
  Source live = files.Entry(entry.m_Text);
  const Program reused = load(live);
  Require(reused.snapshot_hydration &&
              !reused.snapshot_hydration->any_stale_on_disk &&
              reused.units.size() == 2 && reused.units[1]->snapshot_hydrated,
          "hydrate current package source");
  Require(!reused.snapshot_hydration->unit_fixups.at(0) &&
              reused.snapshot_hydration->unit_fixups.at(1) &&
              reused.units[1]->module.name == "root.child",
          "attach only the imported unit at its walk index");
  Source unbound = files.Entry(entry.m_Text);
  const Program local = load(unbound, false);
  Require(local.units.size() == 2 && !local.units[1]->snapshot_hydrated &&
              local.snapshot_hydration &&
              !local.snapshot_hydration->any_stale_on_disk,
          "missing package root falls back without claiming stale data");
  files.Write("child.agni", "module child; // edited");
  Source edited = files.Entry(entry.m_Text);
  const Program program = load(edited);
  Require(program.snapshot_hydration &&
              program.snapshot_hydration->any_stale_on_disk,
          "record stale package snapshot");
  Require(program.units.size() == 2 && !program.units[1]->snapshot_hydrated &&
              program.units[1]->module.name == "root.child" &&
              program.units[1]->source->m_Text == "module child; // edited" &&
              !program.snapshot_hydration->unit_fixups.at(1),
          "stale package reads source without snapshot fixups");
}
}  // namespace
}  // namespace Agni

int main() {
  try {
    Agni::Observers();
    Agni::Discovery();
    Agni::Partial();
    Agni::Reject("module std::bad; pub fn hidden() {}", "E0116");
    Agni::Reject("module local; pub fn hidden() {}", "E0111");
    Agni::Reuse();
    Agni::PackageReuse();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
