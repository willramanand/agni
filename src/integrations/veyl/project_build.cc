#include "integrations/veyl/project_build.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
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
#include "package/diagnostic.h"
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

std::expected<std::string, Error> ReadFileText(
    const fs::path& path, size_t limit = size_t{256} * 1024 * 1024) {
  auto read = ReadBounded(path, limit);
  if (read.status != BoundedRead::kOk) {
    return internal::PackageError("", "cannot read file: " + path.string());
  }
  return std::move(read.text);
}

std::expected<void, Error> WriteAtomic(const fs::path& path,
                                       const std::string& text) {
  if (auto ok = TryReplaceFileContents(path, text); !ok) {
    return internal::PackageError("", ok.error());
  }
  return {};
}

struct Sdk {
  fs::path cli, runtime, veneer, version;
  std::string package_version;
};

std::expected<Sdk, Error> SdkFor(const std::string& target) {
  if (target != host_target().name) {
    return internal::PackageError(
        "PKG0001", "[veyl] requires a native SDK for target " + target);
  }
  const auto custom = TryAgniEnv("VEYL_SDK");
  if (!custom) {
    return internal::PackageError("", custom.error());
  }
  fs::path root;
  if (*custom) {
    root = fs::path(**custom);
  } else {
    const auto exe = TryExecutablePath();
    if (!exe) {
      return internal::PackageError("", exe.error());
    }
    root = exe->parent_path().parent_path() / "veyl-sdk";
  }
#ifdef _WIN32
  const auto cli = root / "bin/veyl.exe";
  const auto runtime = root / "bin/veyl.dll";
  const auto system = "Windows";
#elif defined(__linux__)
  const auto cli = root / "bin/veyl";
  const auto runtime = root / "lib/libveyl.so";
  const auto system = "Linux";
#else
  return internal::PackageError("PKG0002",
                                "[veyl] SDK unavailable for this platform");
#endif
  const auto veneer = root / "bindings/agni/veyl.agni";
  const auto version = root / "VERSION";
  std::error_code ec;
  if (!root.is_absolute() || !fs::is_regular_file(cli, ec) || ec ||
      !fs::is_regular_file(runtime, ec) || ec ||
      !fs::is_regular_file(veneer, ec) || ec ||
      !fs::is_regular_file(version, ec) || ec) {
    return internal::PackageError(
        "PKG0002",
        "install the Veyl SDK and set AGNI_VEYL_SDK to its absolute "
        "directory: " +
            root.string());
  }
  auto info_res = ReadFileText(version, 4096);
  if (!info_res) return std::unexpected(info_res.error());
  auto info = std::move(*info_res);
  std::erase(info, '\r');
  const auto end = info.find('\n');
  if (!info.starts_with("Veyl ") || end == std::string::npos ||
      info.substr(end) != std::string("\nUIX SDK 2\n") + system +
                              "\nagni " CRUX_COMPILER_VERSION "\n" ||
      !veyl_cache::CompatibleVersion(info.substr(5, end - 5))) {
    return internal::PackageError(
        "PKG0002",
        "incompatible Veyl SDK platform or version in " + version.string());
  }
  return Sdk{cli, runtime, veneer, version, info.substr(5, end - 5)};
}

std::expected<void, Error> Run(const std::vector<std::string>& command,
                               const char* phase) {
  auto result = TryCaptureProcess(command, size_t{1024} * 1024);
  if (!result) {
    return internal::PackageError("PKG0002", result.error());
  }
  if (result->exit_code != 0) {
    return internal::PackageError("PKG0002", std::string("Veyl ") + phase +
                                                 " failed\n" + result->err +
                                                 result->out);
  }
  return {};
}

std::expected<void, Error> Watch(Hasher& key, const fs::path& path) {
  veyl_cache::Part(key, path.generic_string());
  std::error_code ec;
  if (fs::is_regular_file(path, ec) && !ec) {
    auto text = ReadFileText(path);
    if (!text) return std::unexpected(text.error());
    veyl_cache::Part(key, "file");
    veyl_cache::Part(key, *text);
  } else if (fs::is_directory(path, ec) && !ec) {
    // UIX globs report each visited directory. Include new matches as well as
    // deletions.
    veyl_cache::Part(key, "directory");
    std::set<std::string> names;
    fs::directory_iterator it(path, ec), end;
    if (ec) {
      return internal::PackageError("", ec.message());
    }
    for (; it != end; it.increment(ec)) {
      std::error_code entry_ec;
      names.insert(it->path().filename().generic_string() +
                   (it->is_directory(entry_ec) && !entry_ec ? "/" : ""));
    }
    if (ec) {
      return internal::PackageError("", ec.message());
    }
    for (const auto& name : names) {
      veyl_cache::Part(key, name);
    }
  } else {
    veyl_cache::Part(key, "absent");
  }
  return {};
}

std::expected<std::string, Error> GeneratorKey(const ProjectInputs& options,
                                               const Sdk& sdk,
                                               const std::string& target,
                                               bool embed) {
  Hasher key;
  veyl_cache::Part(key, target);
  veyl_cache::Part(key, options.module);
  veyl_cache::Part(key, embed ? "embedded" : "external");
  const auto exe = TryExecutablePath();
  if (!exe) {
    return internal::PackageError("", exe.error());
  }
  for (const auto& path :
       {sdk.version, sdk.cli, sdk.veneer,
        sdk.veneer.parent_path() / "veyl_views.agni", *exe}) {
    if (auto ok = Watch(key, path); !ok) return std::unexpected(ok.error());
  }
  veyl_cache::Part(key, options.models.generic_string());
  return key.GetHexDigest();
}

std::expected<std::string, Error> Inputs(const Package& package,
                                         const ProjectInputs& options,
                                         const fs::path& revision,
                                         const std::string& generator) {
  Hasher key;
  veyl_cache::Part(key, generator);
  if (auto ok = Watch(key, options.project); !ok) {
    return std::unexpected(ok.error());
  }
  std::error_code ec;
  if (!options.models.empty()) {
    if (auto ok = Watch(key, options.models); !ok) {
      return std::unexpected(ok.error());
    }
    std::set<fs::path> files;
    fs::recursive_directory_iterator it(package.source_root, ec), end;
    if (ec) return internal::PackageError("", ec.message());
    for (; it != end; it.increment(ec)) {
      std::error_code entry_ec;
      const auto& path = it->path();
      if ((it->is_symlink(entry_ec) && !entry_ec) ||
          path.filename() == ".agni" || path.filename() == ".git") {
        it.disable_recursion_pending();
      } else if (it->is_regular_file(entry_ec) && !entry_ec &&
                 path.extension() == ".agni") {
        files.insert(path);
      }
    }
    if (ec) return internal::PackageError("", ec.message());
    if (!package.entry.empty() && fs::is_regular_file(package.entry, ec) &&
        !ec) {
      files.insert(package.entry);
    }
    for (const auto& file : files) {
      if (auto ok = Watch(key, file); !ok) return std::unexpected(ok.error());
    }
  }
  auto deps_text = ReadFileText(revision / "inputs.json");
  if (!deps_text) return std::unexpected(deps_text.error());
  auto deps_outcome = TryParseJson(*deps_text);
  if (!deps_outcome.m_Value) {
    return internal::PackageError("", deps_outcome.m_Error);
  }
  auto& deps = *deps_outcome.m_Value;
  auto paths = deps.Get("inputs");
  if (deps.IntegerAt("format") != 1 || !paths || !paths->IsArray() ||
      paths->Items().empty()) {
    return internal::PackageError("PKG0002", "invalid Veyl input report");
  }
  for (const auto& path : paths->Items()) {
    if (!path.IsString() || !fs::path(path.Text()).is_absolute()) {
      return internal::PackageError("PKG0002",
                                    "expected absolute Veyl input path");
    }
    // The model export is a derived artifact covered by tree_hash. Its numbered
    // directory must not change the identity of otherwise equal input sets.
    const auto relative = fs::path(path.Text()).lexically_relative(revision);
    if (options.models.empty() || relative.empty() ||
        *relative.begin() != "models") {
      if (auto ok = Watch(key, path.Text()); !ok) {
        return std::unexpected(ok.error());
      }
    }
  }
  return key.GetHexDigest();
}

std::expected<std::string, Error> Facade(const fs::path& revision, bool embed) {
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
  std::error_code ec;
  fs::directory_iterator meta_it(revision / "meta", ec), meta_end;
  if (ec) return internal::PackageError("", ec.message());
  for (; meta_it != meta_end; meta_it.increment(ec)) {
    std::error_code entry_ec;
    auto name = meta_it->path().filename().string();
    if (!name.ends_with(".meta.json")) {
      continue;
    }
    name.resize(name.size() - std::string_view(".meta.json").size());
    auto meta_text = ReadFileText(meta_it->path());
    if (!meta_text) return std::unexpected(meta_text.error());
    auto meta_outcome = TryParseJson(*meta_text);
    if (!meta_outcome.m_Value) {
      return internal::PackageError("", meta_outcome.m_Error);
    }
    auto& meta = *meta_outcome.m_Value;
    auto component = meta.StringAt("component");
    if (!component ||
        !fs::is_regular_file(revision / "src" / (name + ".agni"), entry_ec) ||
        entry_ec) {
      return internal::PackageError(
          "PKG0002", "missing generated Agni component for " + name);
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
  if (ec) return internal::PackageError("", ec.message());
  if (components.empty()) {
    return internal::PackageError("PKG0002", "no Veyl components generated");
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

std::expected<void, Error> Generate(const Package& package,
                                    const ProjectInputs& options,
                                    const Sdk& sdk, const fs::path& revision,
                                    bool embed, bool bindings) {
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
  std::error_code ec;
  if (!options.models.empty()) {
    auto sel_text = ReadFileText(options.models, size_t{1024} * 1024);
    if (!sel_text) return std::unexpected(sel_text.error());
    auto sel_res = TryParseToml(*sel_text, options.models.string());
    if (!sel_res) {
      return internal::PackageError("PKG0001", sel_res.error().description);
    }
    const auto& selection = *sel_res;
    auto source = fs::weakly_canonical(
        options.models.parent_path() /
            selection["source"].value_or(std::string{}),
        ec);
    if (ec) return internal::PackageError("", ec.message());
    auto rel = source.lexically_relative(package.source_root);
    if (rel.empty() || *rel.begin() == ".." || source.extension() != ".agni" ||
        selection["generated"].value_or(std::string("ui")) != options.module) {
      return internal::PackageError(
          "PKG0001",
          "[veyl].models requires a source in the project source tree and "
          "matching generated module");
    }
    const auto exe = TryExecutablePath();
    if (!exe) {
      return internal::PackageError("", exe.error());
    }
    const auto models = revision / "models";
    if (auto ok = Run({exe->string(), "check", source.string(),
                       "--module-root", package.source_root.string(),
                       "--veyl-export", options.models.string(), "--veyl-out",
                       models.string()},
                      "model export");
        !ok) {
      return ok;
    }
    command.insert(command.end(), {"--types", (models / "types.uix").string()});
    if (bindings) {
      command.insert(command.end(),
                     {"--origins", (models / "types.origin.json").string()});
    }
  }
  if (auto ok = Run(command, "compilation"); !ok) return ok;
  if (!bindings) {
    return {};
  }
  fs::copy_file(sdk.veneer, src / "veyl.agni", ec);
  if (ec) return internal::PackageError("", ec.message());
  const auto views = sdk.veneer.parent_path() / "veyl_views.agni";
  if (fs::is_regular_file(views, ec) && !ec) {
    fs::copy_file(views, src / "veyl_views.agni", ec);
    if (ec) return internal::PackageError("", ec.message());
    if (auto ok = WriteAtomic(
            src / "views.agni",
            "module views;\npub import veyl_views::{Fields, Flag, Order, Page, "
            "Query, "
            "Selection, accept_page, select_local, MAX_LOCAL_ROWS, "
            "MAX_PAGE_ROWS, "
            "MAX_VIEW_BYTES};\n");
        !ok) {
      return ok;
    }
  }
  if (embed) {
    fs::copy_file(bundle, src / "bundle.uib", ec);
    if (ec) return internal::PackageError("", ec.message());
  }
  auto facade = Facade(revision, embed);
  if (!facade) return std::unexpected(facade.error());
  return WriteAtomic(src / "lib.agni", *facade);
}

std::expected<void, Error> AttachAndVerify(Graph& graph,
                                           const std::string& sdk_version,
                                           const fs::path& src,
                                           const fs::path& verify = {}) {
  const auto id = veyl_cache::Attach(graph, sdk_version, src);
  if (!id) return std::unexpected(id.error());
  if (!verify.empty()) {
    // A project may import only a subset of its views. Check the full interface
    // once.
    Graph check = graph;
    check.entry = *id;
    const auto plan = verify / "check.toml";
    auto rendered = TryRenderSourcePlan(check, {}, {});
    if (!rendered) return std::unexpected(rendered.error());
    if (auto ok = WriteAtomic(plan, *rendered); !ok) return ok;
    const auto exe = TryExecutablePath();
    if (!exe) {
      return internal::PackageError("", exe.error());
    }
    auto run = Run({exe->string(), "check",
                    (src / "lib.agni").string(), "--source-plan",
                    plan.string()},
                   "binding check");
    if (!run) {
      auto notes = TryBindingNotes(verify, src, run.error().what());
      // Preserve the original compiler diagnostic if a source changed
      // mid-check.
      return internal::PackageError(
          run.error().code,
          std::string(run.error().what()) + (notes ? *notes : std::string{}));
    }
  }
  return {};
}

}  // namespace
std::expected<ProjectArtifacts, Error> TryPrepareProjectInputs(
    Graph& graph, bool release, const std::string& target) {
  const auto& owner = graph.packages.at(graph.entry);
  const auto& options = *graph.project_inputs.at(graph.entry);
  const auto sdk = SdkFor(target);
  if (!sdk) return std::unexpected(sdk.error());
  const bool embed =
      options.assets == ProjectInputs::Assets::kEmbed ||
      (options.assets == ProjectInputs::Assets::kProfile && release);
  const auto relative = fs::path(".agni/veyl") / (release ? "release" : "dev");
  if (auto ok =
          TryRequireNoLinks(owner.root, relative, "Veyl build directory");
      !ok) {
    return internal::PackageError("", ok.error());
  }
  const auto cache = owner.root / relative;
  std::error_code ec;
  fs::create_directories(cache, ec);
  if (ec) return internal::PackageError("", ec.message());
  auto lock = FileLock::TryAcquire(cache / "generation.lock");
  if (!lock) {
    return internal::PackageError("", lock.error());
  }
  const auto pointer = cache / "current.json";
  Json current;
  std::optional<fs::path> previous;
  const auto generator = GeneratorKey(options, *sdk, target, embed);
  if (!generator) return std::unexpected(generator.error());
  bool intact = false;
  std::string before;
  const auto artifacts = [&](const fs::path& revision, bool cached) {
    return ProjectArtifacts{sdk->runtime,
                            embed ? fs::path{} : revision / "bundle.uib",
                            cache.parent_path(), cached};
  };
  std::optional<fs::path> revision;
  if (fs::is_regular_file(pointer, ec) && !ec) {
    // A missing or damaged local cache is a miss, never permission to use
    // stale output.
    bool cache_ok = false;
    if (auto pointer_text = ReadFileText(pointer, 16384)) {
      if (auto current_outcome = TryParseJson(*pointer_text);
          current_outcome.m_Value) {
        current = std::move(*current_outcome.m_Value);
        auto rev_res = veyl_cache::Generation(cache, current, "revision");
        auto prev_res = veyl_cache::Generation(cache, current, "sources");
        if (rev_res && prev_res) {
          revision = std::move(*rev_res);
          previous = std::move(*prev_res);
          cache_ok = true;
          if (revision) {
            if (auto inputs = Inputs(owner, options, *revision, *generator)) {
              before = std::move(*inputs);
            } else {
              cache_ok = false;
            }
          }
          if (cache_ok && revision && previous) {
            auto rev_hash = veyl_cache::TreeHash(*revision);
            auto bind_hash = veyl_cache::TreeHash(*previous / "src");
            if (rev_hash && bind_hash) {
              intact = veyl_cache::Matches(current, "outputs", *rev_hash) &&
                       veyl_cache::Matches(current, "bindings", *bind_hash);
            } else {
              cache_ok = false;
            }
          }
        }
      }
    }
    if (!cache_ok) {
      previous.reset();
    }
  }
  if (intact && veyl_cache::Matches(current, "inputs", before)) {
    if (auto ok =
            AttachAndVerify(graph, sdk->package_version, *previous / "src");
        !ok) {
      return std::unexpected(ok.error());
    }
    if (auto ok =
            TryIndexSymbols(owner, options.module, *revision, *previous / "src");
        !ok) {
      return internal::PackageError("", ok.error());
    }
    return artifacts(*revision, true);
  }
  auto next = current.IntegerAt("revision").value_or(0);
  if (next < 0 || next == std::numeric_limits<int64_t>::max()) {
    next = 0;
  }
  while (!fs::create_directory(cache / std::to_string(++next), ec)) {
    if (ec) {
      return internal::PackageError("", ec.message());
    }
    if (next == std::numeric_limits<int64_t>::max()) {
      return internal::PackageError("PKG0003",
                                    "no Veyl generation directory available");
    }
  }
  const auto fresh = cache / std::to_string(next);
  struct Unpublished {
    fs::path path;
    ~Unpublished() noexcept {
      if (!path.empty()) {
        RemoveTreeOrWarn(path);
      }
    }
  } cleanup{fresh};

  // The discovery pass never emits wrappers. External style-only edits can use
  // its bundle directly when the complete generator inputs still match.
  const bool reusable =
      intact && !embed && veyl_cache::Matches(current, "generator", *generator);
  const bool discover = reusable || before.empty();
  if (auto ok = Generate(owner, options, *sdk, fresh, embed, !discover); !ok) {
    return std::unexpected(ok.error());
  }
  const auto discovered = Inputs(owner, options, fresh, *generator);
  if (!discovered) return std::unexpected(discovered.error());
  bool reuse = false;
  if (reusable && before == *discovered) {
    auto fresh_meta = veyl_cache::TreeHash(fresh / "meta");
    auto prev_meta = veyl_cache::TreeHash(*revision / "meta");
    if (!fresh_meta) return std::unexpected(fresh_meta.error());
    if (!prev_meta) return std::unexpected(prev_meta.error());
    reuse = (*fresh_meta == *prev_meta);
    if (reuse && !options.models.empty()) {
      auto fresh_models = veyl_cache::TreeHash(fresh / "models");
      auto prev_models = veyl_cache::TreeHash(*revision / "models");
      if (!fresh_models) return std::unexpected(fresh_models.error());
      if (!prev_models) return std::unexpected(prev_models.error());
      reuse = (*fresh_models == *prev_models);
    }
  }
  if (!reuse && (discover || before != *discovered)) {
    // First build, a contract edit or a newly discovered dependency.
    fs::remove_all(fresh, ec);
    if (ec) return internal::PackageError("", ec.message());
    fs::create_directory(fresh, ec);
    if (ec) return internal::PackageError("", ec.message());
    if (auto ok = Generate(owner, options, *sdk, fresh, embed, true); !ok) {
      return std::unexpected(ok.error());
    }
  }
  std::string signature;
  if (reuse) {
    signature = *current.StringAt("bindings");
  } else {
    auto hash = veyl_cache::TreeHash(fresh / "src");
    if (!hash) return std::unexpected(hash.error());
    signature = std::move(*hash);
  }
  bool same = reuse;
  if (!same && previous && fs::is_directory(*previous / "src", ec) && !ec) {
    auto prev_hash = veyl_cache::TreeHash(*previous / "src");
    if (!prev_hash) return std::unexpected(prev_hash.error());
    same = (*prev_hash == signature);
  }
  const auto src = fs::canonical((same ? *previous : fresh) / "src", ec);
  if (ec) return internal::PackageError("", ec.message());
  if (auto ok = TryIndexSymbols(owner, options.module, fresh, src); !ok) {
    return internal::PackageError("", ok.error());
  }
  if (auto ok = AttachAndVerify(
          graph, sdk->package_version, src,
          !same || !options.models.empty() ? fresh : fs::path{});
      !ok) {
    return std::unexpected(ok.error());
  }
  auto update = Json::Object();
  update.Set("revision", Json::Number(next));
  update.Set("sdk_version", Json::String(sdk->package_version));
  update.Set("sources",
             Json::Number(same ? *current.IntegerAt("sources") : next));
  update.Set("generator", Json::String(*generator));
  const auto recheck_gen = GeneratorKey(options, *sdk, target, embed);
  if (!recheck_gen) return std::unexpected(recheck_gen.error());
  const auto recheck_inputs = Inputs(owner, options, fresh, *generator);
  if (!recheck_inputs) return std::unexpected(recheck_inputs.error());
  if (*recheck_gen != *generator || *recheck_inputs != *discovered) {
    return internal::PackageError(
        "PKG0002",
        "Veyl inputs changed during generation. Run the build again.");
  }
  update.Set("inputs", Json::String(*discovered));
  auto fresh_hash = veyl_cache::TreeHash(fresh);
  if (!fresh_hash) return std::unexpected(fresh_hash.error());
  update.Set("outputs", Json::String(*fresh_hash));
  update.Set("bindings", Json::String(signature));
  if (auto ok = WriteAtomic(pointer, update.Dump()); !ok) {
    return std::unexpected(ok.error());
  }
  cleanup.path.clear();
  return artifacts(fresh, false);
}

// Wave R6: remove once cli/lsp switch to Try*
ProjectArtifacts PrepareProjectInputs(Graph& graph, bool release,
                                      const std::string& target) {
  auto result = TryPrepareProjectInputs(graph, release, target);
  if (!result) {
    if (result.error().code.empty()) {
      throw std::runtime_error(result.error().what());
    }
    throw result.error();
  }
  return std::move(*result);
}

}  // namespace crux::project
