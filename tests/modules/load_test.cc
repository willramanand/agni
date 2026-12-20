#include "modules/load.h"

#include <chrono>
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

#include "cache/snapshot/package_store.h"
#include "cache/snapshot/snapshot_store.h"
#include "daemon.hpp"
#include "daemon/module_cache.h"
#include "diagnostics/diagnostic.h"
#include "diagnostics/stop.h"
#include "model/module.h"
#include "model/program.h"
#include "model/unit.h"
#include "modules/source_provider.h"
#include "source/body_skips.h"
#include "source/package_plan.h"
#include "source/source_file.h"
#include "source/source_origin.h"
#include "source/span.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "target.hpp"

namespace crux {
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
  const std::string* text(const fs::path& path) const override {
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
  entry.validate();
  return Parse(entry, Lex(entry));
}

void Discovery() {
  Files files;
  files.Write("leaf.agni", "module leaf;");
  files.Write("left.agni", "module wrong;");
  files.open["left.agni"] = "module left; import leaf;";
  files.open["right.agni"] = "module right; import leaf;";
  Source entry = files.Entry("module app; import left; import right;");
  const Program program = load_program(entry, Read(entry), files.root, nullptr,
                                       host_target(), files);
  Require(entry.diagnostics.empty() && program.units.size() == 4,
          "diamond import loaded once");
  const auto& units = program.units;
  Require(units[1]->module.name == "left" && units[2]->module.name == "leaf" &&
              units[3]->module.name == "right",
          "import walk order");
  Require(
      units[1]->imports.at("leaf") == 2 && units[3]->imports.at("leaf") == 2,
      "shared target identity");
  Require(!units[1]->origin.disk_stamp && !units[3]->origin.disk_stamp &&
              units[2]->origin.disk_stamp,
          "overlay shadows disk and missing path, only disk gets a stamp");
}

void Partial() {
  Files files;
  files.Write("bad.agni", "module other;");
  files.Write("valid.agni", "module valid;");
  Source entry =
      files.Entry("module app; import missing; import bad; import valid;");
  const Program program = load_program_partial(entry, Read(entry), files.root,
                                               nullptr, host_target(), files);
  Require(entry.diagnostics.size() == 2 &&
              entry.diagnostics[0].code == "E0110" &&
              entry.diagnostics[1].code == "E0112",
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
  Require(entry.diagnostics.empty(), "clean admission input");
  parsed.std_only.emplace_back("hidden", Span{0, 6});
  try {
    (void)load_program(entry, std::move(parsed), files.root);
  } catch (const Stop&) {
    Require(entry.diagnostics.size() == 1 && entry.diagnostics[0].code == code,
            "admission order and identity");
    return;
  }
  throw std::runtime_error("admitted reserved declaration");
}

struct Lazy final : BodySkips {
  std::vector<Span> SkippedBodies(const Source& source) const override {
    return {{source.text.find('{'), source.text.find('}') + 1}};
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
    const Program program = overlay
                                ? load_program(entry, Read(entry), files.root,
                                               nullptr, build, files)
                                : load_program(entry, Read(entry), files.root,
                                               nullptr, build, skips);
    Require(program.units.size() == 2 && entry.diagnostics.empty(),
            "successful repeated load");
    return program.units[1]->source->text;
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

void StalePackage() {
  Files files;
  files.Write("child.agni", "module child;");
  Source entry = files.Entry("module app; import child;");
  SourcePlan plan;
  plan.entry_package = "root";
  auto& package = plan.packages["root"];
  package.root = package.source_root = files.root;
  package.entry = entry.path;
  PackageSnapshot snapshot;
  auto& index = snapshot.bundle.units.emplace_back();
  index.rel_path = "child.agni";
  index.module_name = "root.child";
  snapshot.bundle.by_rel_path.emplace(index.rel_path, 0);
  snapshot.bundle.by_module_name.emplace(index.module_name, 0);
  const std::unordered_map<std::string, const PackageSnapshot*> snapshots{
      {"root", &snapshot}};
  const std::unordered_map<std::string, fs::path> roots{{"root", files.root}};
  const Program program = load_program_with_pkg_snapshots(
      entry, Read(entry), files.root, &plan, BuildConfig{&host_target()},
      nullptr, nullptr, &snapshots, &roots);
  Require(program.snapshot_hydration &&
              program.snapshot_hydration->any_stale_on_disk,
          "record stale package snapshot");
  Require(program.units.size() == 2 && !program.units[1]->snapshot_hydrated &&
              program.units[1]->module.name == "root.child" &&
              !program.snapshot_hydration->unit_fixups.at(1),
          "stale package reads source without snapshot fixups");
}
}  // namespace
}  // namespace crux

int main() {
  try {
    crux::Discovery();
    crux::Partial();
    crux::Reject("module std::bad; pub fn hidden() {}", "E0116");
    crux::Reject("module local; pub fn hidden() {}", "E0111");
    crux::Reuse();
    crux::StalePackage();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
