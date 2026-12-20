#include "integrations/veyl/project_build.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "base/hash.h"
#include "config.hpp"
#include "integrations/veyl/cache.h"
#include "integrations/veyl/manifest.h"
#include "integrations/veyl/symbol_index.h"
#include "package/error.h"
#include "package/features.h"
#include "package/package_graph.h"
#include "platform/environment.h"
#include "platform/file_lock.h"
#include "platform/files.h"
#include "platform/subprocess.h"
#include "protocol/Json.hpp"
#include "target.hpp"
#include "toml_include.hpp"

namespace crux::project {
namespace fs = std::filesystem;
namespace {
using Agni::Protocol::Json;
using Agni::Protocol::TryParseJson;

struct Sdk {
  fs::path cli, runtime, veneer, version;
  std::string package_version;
};

Sdk SdkFor(const std::string& target) {
  if (target != host_target().name) {
    throw Error("PKG0001", "[veyl] requires a native SDK for target " + target);
  }
  const auto custom = AgniEnv("VEYL_SDK");
  const auto root =
      custom ? fs::path(*custom)
             : ExecutablePath().parent_path().parent_path() / "veyl-sdk";
#ifdef _WIN32
  const auto cli = root / "bin/veyl.exe";
  const auto runtime = root / "bin/veyl.dll";
  const auto system = "Windows";
#elif defined(__linux__)
  const auto cli = root / "bin/veyl";
  const auto runtime = root / "lib/libveyl.so";
  const auto system = "Linux";
#else
  throw Error("PKG0002", "[veyl] SDK unavailable for this platform");
  const fs::path cli, runtime;
  const auto system = "";
#endif
  const auto veneer = root / "bindings/agni/veyl.agni";
  const auto version = root / "VERSION";
  if (!root.is_absolute() || !fs::is_regular_file(cli) ||
      !fs::is_regular_file(runtime) || !fs::is_regular_file(veneer) ||
      !fs::is_regular_file(version)) {
    throw Error("PKG0002",
                "install the Veyl SDK and set AGNI_VEYL_SDK to its absolute "
                "directory: " +
                    root.string());
  }
  auto info = ReadWholeFile(version, 4096);
  std::erase(info, '\r');
  const auto end = info.find('\n');
  if (!info.starts_with("Veyl ") || end == std::string::npos ||
      info.substr(end) != std::string("\nUIX SDK 2\n") + system +
                              "\nagni " CRUX_COMPILER_VERSION "\n" ||
      !veyl_cache::CompatibleVersion(info.substr(5, end - 5))) {
    throw Error("PKG0002", "incompatible Veyl SDK platform or version in " +
                               version.string());
  }
  return {cli, runtime, veneer, version, info.substr(5, end - 5)};
}

void Run(const std::vector<std::string>& command, const char* phase) {
  auto result = CaptureProcess(command, size_t{1024} * 1024);
  if (result.exit_code != 0) {
    throw Error("PKG0002", std::string("Veyl ") + phase + " failed\n" +
                               result.err + result.out);
  }
}

void Watch(Hasher& key, const fs::path& path) {
  veyl_cache::Part(key, path.generic_string());
  if (fs::is_regular_file(path)) {
    veyl_cache::Part(key, "file");
    veyl_cache::Part(key, ReadWholeFile(path));
  } else if (fs::is_directory(path)) {
    // UIX globs report each visited directory. Include new matches as well as
    // deletions.
    veyl_cache::Part(key, "directory");
    std::set<std::string> names;
    for (const auto& entry : fs::directory_iterator(path)) {
      names.insert(entry.path().filename().generic_string() +
                   (entry.is_directory() ? "/" : ""));
    }
    for (const auto& name : names) {
      veyl_cache::Part(key, name);
    }
  } else {
    veyl_cache::Part(key, "absent");
  }
}

std::string GeneratorKey(const ProjectInputs& options, const Sdk& sdk,
                         const std::string& target, bool embed) {
  Hasher key;
  veyl_cache::Part(key, target);
  veyl_cache::Part(key, options.module);
  veyl_cache::Part(key, embed ? "embedded" : "external");
  for (const auto& path :
       {sdk.version, sdk.cli, sdk.veneer,
        sdk.veneer.parent_path() / "veyl_views.agni", ExecutablePath()}) {
    Watch(key, path);
  }
  veyl_cache::Part(key, options.models.generic_string());
  return key.GetHexDigest();
}

std::string Inputs(const Package& package, const ProjectInputs& options,
                   const fs::path& revision, const std::string& generator) {
  Hasher key;
  veyl_cache::Part(key, generator);
  Watch(key, options.project);
  if (!options.models.empty()) {
    Watch(key, options.models);
    std::set<fs::path> files;
    for (fs::recursive_directory_iterator it(package.source_root), end;
         it != end; ++it) {
      const auto& path = it->path();
      if (it->is_symlink() || path.filename() == ".agni" ||
          path.filename() == ".git") {
        it.disable_recursion_pending();
      } else if (it->is_regular_file() && path.extension() == ".agni") {
        files.insert(path);
      }
    }
    if (!package.entry.empty() && fs::is_regular_file(package.entry)) {
      files.insert(package.entry);
    }
    for (const auto& file : files) {
      Watch(key, file);
    }
  }
  auto deps_outcome = TryParseJson(ReadWholeFile(revision / "inputs.json"));
  if (!deps_outcome.m_Value) {
    throw std::runtime_error(deps_outcome.m_Error);
  }
  auto& deps = *deps_outcome.m_Value;
  auto paths = deps.Get("inputs");
  if (deps.IntegerAt("format") != 1 || !paths || !paths->IsArray() ||
      paths->Items().empty()) {
    throw Error("PKG0002", "invalid Veyl input report");
  }
  for (const auto& path : paths->Items()) {
    if (!path.IsString() || !fs::path(path.Text()).is_absolute()) {
      throw Error("PKG0002", "expected absolute Veyl input path");
    }
    // The model export is a derived artifact covered by tree_hash. Its numbered
    // directory must not change the identity of otherwise equal input sets.
    const auto relative = fs::path(path.Text()).lexically_relative(revision);
    if (options.models.empty() || relative.empty() ||
        *relative.begin() != "models") {
      Watch(key, path.Text());
    }
  }
  return key.GetHexDigest();
}

std::string Facade(const fs::path& revision, bool embed) {
  std::string code =
      "module lib;\npub import veyl::{App, Window, Bundle, Component, "
      "Instance, "
      "ModeFlags, VeylError, Subscription, Change, Changes, EventOrigin, "
      "MAX_PENDING_NOTICES, VeylReloadReport};\n";
  std::map<std::string, std::vector<std::string>> components;
  std::set<std::string> props;
  const std::set<std::string> reserved{"App",
                                       "Window",
                                       "Bundle",
                                       "Component",
                                       "Instance",
                                       "ModeFlags",
                                       "VeylError",
                                       "Subscription",
                                       "Change",
                                       "Changes",
                                       "EventOrigin",
                                       "MAX_PENDING_NOTICES",
                                       "VeylReloadReport",
                                       "BUNDLE",
                                       "load",
                                       "reload"};
  for (const auto& file : fs::directory_iterator(revision / "meta")) {
    auto name = file.path().filename().string();
    if (!name.ends_with(".meta.json")) {
      continue;
    }
    name.resize(name.size() - std::string_view(".meta.json").size());
    auto meta_outcome = TryParseJson(ReadWholeFile(file.path()));
    if (!meta_outcome.m_Value) {
      throw std::runtime_error(meta_outcome.m_Error);
    }
    auto& meta = *meta_outcome.m_Value;
    auto component = meta.StringAt("component");
    if (!component ||
        !fs::is_regular_file(revision / "src" / (name + ".agni"))) {
      throw Error("PKG0002", "missing generated Agni component for " + name);
    }
    const auto type = component->substr(component->rfind('.') + 1);
    components[type].push_back(name);
    if (auto slots = meta.Get("slots"); slots && slots->IsArray()) {
      for (const auto& slot : slots->Items()) {
        auto kind = slot.StringAt("kind");
        const auto writable = slot.Get("writable");
        if (kind && *kind == "prop" && writable && writable->AsBoolean()) {
          props.insert(name);
        }
      }
    }
  }
  if (components.empty()) {
    throw Error("PKG0002", "no Veyl components generated");
  }
  for (auto& [type, modules] : components) {
    std::sort(modules.begin(), modules.end());
    for (const auto& module : modules) {
      const bool qualify = modules.size() > 1 || reserved.contains(type);
      std::string alias;
      if (qualify) {
        alias.append(module).append("_");
      }
      alias.append(type);
      const auto emit_import = [&](std::string_view suffix) {
        code.append("pub import ")
            .append(module)
            .append("::")
            .append(type)
            .append(suffix);
        if (qualify) {
          code.append(" as ").append(alias).append(suffix);
        }
        code += ";\n";
      };
      emit_import("");
      if (props.contains(module) && !components.contains(alias + "_Props")) {
        emit_import("_Props");
      }
    }
  }
  if (embed) {
    return code + R"(pub const BUNDLE: Slice<u8> = @build::embed("bundle.uib");
pub fn load(app: &App): Bundle fails VeylError {
    return app.bundle_load(BUNDLE);
}
)";
  }
  return code + R"(import std::env;
import std::fs;
import std::collection::ArrayList;

fn read_bundle(): ArrayList<u8> fails VeylError {
    let exe = match env::current_exe() {
        ok(p) => move p,
        err(_) => { return err(.not_found); },
    };
    var path = exe.to_string_lossy();
    path.push_str(".uib");
    let bytes = match fs::read_file(path.view()) {
        ok(b) => move b,
        err(_) => { return err(.not_found); },
    };
    return ok(move bytes);
}

pub fn load(app: &App): Bundle fails VeylError {
    let bytes = try read_bundle();
    return app.bundle_load(bytes.as_slice());
}

pub fn reload(app: &App, bundle: &Bundle): VeylReloadReport fails VeylError {
    let bytes = try read_bundle();
    return app.bundle_reload(bundle, bytes.as_slice());
}
)";
}

void Generate(const Package& package, const ProjectInputs& options,
              const Sdk& sdk, const fs::path& revision, bool embed,
              bool bindings) {
  const auto src = revision / "src";
  const auto bundle = revision / "bundle.uib";
  std::vector<std::string> command{sdk.cli.string(),
                                   "build",
                                   options.project.string(),
                                   "-o",
                                   bundle.string(),
                                   "--meta-dir",
                                   (revision / "meta").string(),
                                   "--inputs",
                                   (revision / "inputs.json").string()};
  if (bindings) {
    command.insert(command.end(),
                   {"--bindings-dir", src.string(), "--lang", "agni"});
  }
  if (!options.models.empty()) {
    auto selection =
        toml::parse(ReadWholeFile(options.models, size_t{1024} * 1024));
    auto source =
        fs::weakly_canonical(options.models.parent_path() /
                             selection["source"].value_or(std::string{}));
    auto rel = source.lexically_relative(package.source_root);
    if (rel.empty() || *rel.begin() == ".." || source.extension() != ".agni" ||
        selection["generated"].value_or(std::string("ui")) != options.module) {
      throw Error(
          "PKG0001",
          "[veyl].models requires a source in the project source tree and "
          "matching generated module");
    }
    const auto models = revision / "models";
    Run({ExecutablePath().string(), "check", source.string(), "--module-root",
         package.source_root.string(), "--veyl-export", options.models.string(),
         "--veyl-out", models.string()},
        "model export");
    command.insert(command.end(), {"--types", (models / "types.uix").string()});
    if (bindings) {
      command.insert(command.end(),
                     {"--origins", (models / "types.origin.json").string()});
    }
  }
  Run(command, "compilation");
  if (!bindings) {
    return;
  }
  fs::copy_file(sdk.veneer, src / "veyl.agni");
  const auto views = sdk.veneer.parent_path() / "veyl_views.agni";
  if (fs::is_regular_file(views)) {
    fs::copy_file(views, src / "veyl_views.agni");
    ReplaceFileContents(
        src / "views.agni",
        "module views;\npub import veyl_views::{Fields, Flag, Order, Page, "
        "Query, "
        "Selection, accept_page, select_local, MAX_LOCAL_ROWS, MAX_PAGE_ROWS, "
        "MAX_VIEW_BYTES};\n");
  }
  if (embed) {
    fs::copy_file(bundle, src / "bundle.uib");
  }
  ReplaceFileContents(src / "lib.agni", Facade(revision, embed));
}

void AttachAndVerify(Graph& graph, const std::string& sdk_version,
                     const fs::path& src, const fs::path& verify = {}) {
  const auto id = veyl_cache::Attach(graph, sdk_version, src);
  if (!verify.empty()) {
    // A project may import only a subset of its views. Check the full interface
    // once.
    Graph check = graph;
    check.entry = id;
    const auto plan = verify / "check.toml";
    ReplaceFileContents(plan, RenderSourcePlan(check, {}, {}));
    try {
      Run({ExecutablePath().string(), "check", (src / "lib.agni").string(),
           "--source-plan", plan.string()},
          "binding check");
    } catch (const Error& error) {
      std::string notes;
      try {
        notes = BindingNotes(verify, src, error.what());
      } catch (const std::exception&) {
        // Preserve the original compiler diagnostic if a source changed
        // mid-check.
        notes.clear();
      }
      throw Error(error.code, std::string(error.what()) + notes);
    }
  }
}

}  // namespace
ProjectArtifacts PrepareProjectInputs(Graph& graph, bool release,
                                      const std::string& target) {
  const auto& owner = graph.packages.at(graph.entry);
  const auto& options = *graph.project_inputs.at(graph.entry);
  const auto sdk = SdkFor(target);
  const bool embed =
      options.assets == ProjectInputs::Assets::kEmbed ||
      (options.assets == ProjectInputs::Assets::kProfile && release);
  const auto relative = fs::path(".agni/veyl") / (release ? "release" : "dev");
  RequireNoLinks(owner.root, relative, "Veyl build directory");
  const auto cache = owner.root / relative;
  fs::create_directories(cache);
  FileLock lock(cache / "generation.lock");
  const auto pointer = cache / "current.json";
  Json current;
  std::optional<fs::path> previous;
  const auto generator = GeneratorKey(options, sdk, target, embed);
  bool intact = false;
  std::string before;
  const auto artifacts = [&](const fs::path& revision, bool cached) {
    return ProjectArtifacts{sdk.runtime,
                            embed ? fs::path{} : revision / "bundle.uib",
                            cache.parent_path(), cached};
  };
  std::optional<fs::path> revision;
  if (fs::is_regular_file(pointer)) {
    try {
      auto current_outcome = TryParseJson(ReadWholeFile(pointer, 16384));
      if (!current_outcome.m_Value) {
        throw std::runtime_error(current_outcome.m_Error);
      }
      current = std::move(*current_outcome.m_Value);
      revision = veyl_cache::Generation(cache, current, "revision");
      previous = veyl_cache::Generation(cache, current, "sources");
      if (revision) {
        before = Inputs(owner, options, *revision, generator);
      }
      intact = revision && previous &&
               veyl_cache::Matches(current, "outputs",
                                   veyl_cache::TreeHash(*revision)) &&
               veyl_cache::Matches(current, "bindings",
                                   veyl_cache::TreeHash(*previous / "src"));
    } catch (const std::exception&) {
      // A missing or damaged local cache is a miss, never permission to use
      // stale output.
      previous.reset();
    }
  }
  if (intact && veyl_cache::Matches(current, "inputs", before)) {
    AttachAndVerify(graph, sdk.package_version, *previous / "src");
    IndexSymbols(owner, options.module, *revision, *previous / "src");
    return artifacts(*revision, true);
  }
  auto next = current.IntegerAt("revision").value_or(0);
  if (next < 0 || next == std::numeric_limits<int64_t>::max()) {
    next = 0;
  }
  while (!fs::create_directory(cache / std::to_string(++next))) {
    if (next == std::numeric_limits<int64_t>::max()) {
      throw Error("PKG0003", "no Veyl generation directory available");
    }
  }
  const auto fresh = cache / std::to_string(next);
  struct Unpublished {
    fs::path path;
    ~Unpublished() {
      if (!path.empty()) {
        std::error_code ignored;
        try {
          fs::remove_all(path, ignored);
        } catch (...) {
          // Even the error_code overload may throw on allocation failure.
          return;
        }
      }
    }
  } cleanup{fresh};

  // The discovery pass never emits wrappers. External style-only edits can use
  // its bundle directly when the complete generator inputs still match.
  const bool reusable =
      intact && !embed && veyl_cache::Matches(current, "generator", generator);
  const bool discover = reusable || before.empty();
  Generate(owner, options, sdk, fresh, embed, !discover);
  const auto discovered = Inputs(owner, options, fresh, generator);
  const bool reuse = reusable && before == discovered &&
                     veyl_cache::TreeHash(fresh / "meta") ==
                         veyl_cache::TreeHash(*revision / "meta") &&
                     (options.models.empty() ||
                      veyl_cache::TreeHash(fresh / "models") ==
                          veyl_cache::TreeHash(*revision / "models"));
  if (!reuse && (discover || before != discovered)) {
    // First build, a contract edit or a newly discovered dependency.
    fs::remove_all(fresh);
    fs::create_directory(fresh);
    Generate(owner, options, sdk, fresh, embed, true);
  }
  const auto signature = reuse ? *current.StringAt("bindings")
                               : veyl_cache::TreeHash(fresh / "src");
  const bool same =
      reuse || (previous && fs::is_directory(*previous / "src") &&
                veyl_cache::TreeHash(*previous / "src") == signature);
  const auto src = fs::canonical((same ? *previous : fresh) / "src");
  IndexSymbols(owner, options.module, fresh, src);
  AttachAndVerify(graph, sdk.package_version, src,
                  !same || !options.models.empty() ? fresh : fs::path{});
  auto update = Json::Object();
  update.Set("revision", Json::Number(next));
  update.Set("sdk_version", Json::String(sdk.package_version));
  update.Set("sources",
             Json::Number(same ? *current.IntegerAt("sources") : next));
  update.Set("generator", Json::String(generator));
  if (GeneratorKey(options, sdk, target, embed) != generator ||
      Inputs(owner, options, fresh, generator) != discovered) {
    throw Error("PKG0002",
                "Veyl inputs changed during generation. Run the build again.");
  }
  update.Set("inputs", Json::String(discovered));
  update.Set("outputs", Json::String(veyl_cache::TreeHash(fresh)));
  update.Set("bindings", Json::String(signature));
  ReplaceFileContents(pointer, update.Dump());
  cleanup.path.clear();
  return artifacts(fresh, false);
}

}  // namespace crux::project
