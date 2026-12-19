#include "integrations/veyl/project_build.h"

#include "config.hpp"
#include "git_source.hpp"
#include "hash.hpp"
#include "lsp_json.hpp"
#include "platform/environment.h"
#include "platform/file_lock.h"
#include "platform/files.h"
#include "platform/subprocess.h"
#include "toml_include.hpp"
#include "integrations/veyl/symbol_index.h"

#include <algorithm>
#include <fstream>
#include <limits>
#include <set>

namespace crux::project {
namespace {
using lsp::Json;
using lsp::parse_json;

struct Sdk {
    fs::path cli, runtime, veneer, version;
    std::string package_version;
};

bool compatible_veyl_version(const std::string& version) {
    const auto parsed = parse_semver(version);
    return parsed && parsed->pre.empty() && version.find('+') == std::string::npos &&
           (parsed->major > 0 || parsed->minor >= 3);
}

Sdk sdk_for(const std::string& target) {
    if (target != host_target().name) {
        throw Error("PKG0001", "[veyl] requires a native SDK for target " + target);
    }
    const auto custom = AgniEnv("VEYL_SDK");
    const auto root =
        custom ? fs::path(*custom) : ExecutablePath().parent_path().parent_path() / "veyl-sdk";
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
    if (!root.is_absolute() || !fs::is_regular_file(cli) || !fs::is_regular_file(runtime) ||
        !fs::is_regular_file(veneer) || !fs::is_regular_file(version)) {
        throw Error("PKG0002",
                    "install the Veyl SDK and set AGNI_VEYL_SDK to its absolute directory: " +
                        root.string());
    }
    auto info = ReadWholeFile(version, 4096);
    std::erase(info, '\r');
    const auto end = info.find('\n');
    if (!info.starts_with("Veyl ") || end == std::string::npos ||
        info.substr(end) !=
            std::string("\nUIX SDK 2\n") + system + "\nagni " CRUX_COMPILER_VERSION "\n" ||
        !compatible_veyl_version(info.substr(5, end - 5))) {
        throw Error("PKG0002", "incompatible Veyl SDK platform or version in " + version.string());
    }
    return {cli, runtime, veneer, version, info.substr(5, end - 5)};
}

void run(const std::vector<std::string>& command, const char* phase) {
    auto result = CaptureProcess(command, size_t{1024} * 1024);
    if (result.exit_code != 0) {
        throw Error("PKG0002",
                    std::string("Veyl ") + phase + " failed\n" + result.err + result.out);
    }
}

void part(Hasher& key, std::string_view field) {
    key.update(std::to_string(field.size())).update(":").update(field);
}

void watch(Hasher& key, const fs::path& path) {
    part(key, path.generic_string());
    if (fs::is_regular_file(path)) {
        part(key, "file");
        part(key, ReadWholeFile(path));
    } else if (fs::is_directory(path)) {
        // UIX globs report each visited directory. Include new matches as well as deletions.
        part(key, "directory");
        std::set<std::string> names;
        for (const auto& entry : fs::directory_iterator(path)) {
            names.insert(entry.path().filename().generic_string() +
                         (entry.is_directory() ? "/" : ""));
        }
        for (const auto& name : names) {
            part(key, name);
        }
    } else {
        part(key, "absent");
    }
}

std::string generator_key(const Package& package, const Sdk& sdk, const std::string& target,
                          bool embed) {
    const auto& options = *package.veyl;
    Hasher key;
    part(key, target);
    part(key, options.module);
    part(key, embed ? "embedded" : "external");
    for (const auto& path : {sdk.version, sdk.cli, sdk.veneer,
                             sdk.veneer.parent_path() / "veyl_views.agni", ExecutablePath()}) {
        watch(key, path);
    }
    part(key, options.models.generic_string());
    return key.hex_digest();
}

std::string inputs(const Package& package, const fs::path& revision, const std::string& generator) {
    const auto& options = *package.veyl;
    Hasher key;
    part(key, generator);
    watch(key, options.project);
    if (!options.models.empty()) {
        watch(key, options.models);
        std::set<fs::path> files;
        for (fs::recursive_directory_iterator it(package.source_root), end; it != end; ++it) {
            const auto& path = it->path();
            if (it->is_symlink() || path.filename() == ".agni" || path.filename() == ".git") {
                it.disable_recursion_pending();
            } else if (it->is_regular_file() && path.extension() == ".agni") {
                files.insert(path);
            }
        }
        if (!package.entry.empty() && fs::is_regular_file(package.entry)) {
            files.insert(package.entry);
        }
        for (const auto& file : files) {
            watch(key, file);
        }
    }
    auto deps = parse_json(ReadWholeFile(revision / "inputs.json"));
    auto paths = deps.get("inputs");
    if (deps.integer_at("format") != 1 || !paths || !paths->is_array() || paths->items().empty()) {
        throw Error("PKG0002", "invalid Veyl input report");
    }
    for (const auto& path : paths->items()) {
        if (!path.is_string() || !fs::path(path.text()).is_absolute()) {
            throw Error("PKG0002", "expected absolute Veyl input path");
        }
        // The model export is a derived artifact covered by tree_hash. Its numbered
        // directory must not change the identity of otherwise equal input sets.
        const auto relative = fs::path(path.text()).lexically_relative(revision);
        if (options.models.empty() || relative.empty() || *relative.begin() != "models") {
            watch(key, path.text());
        }
    }
    return key.hex_digest();
}

std::string tree_hash(const fs::path& root) {
    Hasher key;
    std::set<fs::path> files;
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_symlink()) {
            throw Error("PKG0003", "unexpected link in Veyl artifacts: " + entry.path().string());
        }
        if (entry.is_regular_file() && entry.path() != root / "symbols.json") {
            files.insert(entry.path());
        }
    }
    for (const auto& path : files) {
        part(key, path.lexically_relative(root).generic_string());
        part(key, ReadWholeFile(path));
    }
    return key.hex_digest();
}

std::string facade(const fs::path& revision, bool embed) {
    std::string code = "module lib;\npub import veyl::{App, Window, Bundle, Component, Instance, "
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
        auto meta = parse_json(ReadWholeFile(file.path()));
        auto component = meta.string_at("component");
        if (!component || !fs::is_regular_file(revision / "src" / (name + ".agni"))) {
            throw Error("PKG0002", "missing generated Agni component for " + name);
        }
        const auto type = component->substr(component->rfind('.') + 1);
        components[type].push_back(name);
        if (auto slots = meta.get("slots"); slots && slots->is_array()) {
            for (const auto& slot : slots->items()) {
                auto kind = slot.string_at("kind");
                const auto writable = slot.get("writable");
                if (kind && *kind == "prop" && writable && writable->as_boolean()) {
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
                code.append("pub import ").append(module).append("::").append(type).append(suffix);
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

void generate(const Package& package, const Sdk& sdk, const fs::path& revision, bool embed,
              bool bindings) {
    const auto& options = *package.veyl;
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
        command.insert(command.end(), {"--bindings-dir", src.string(), "--lang", "agni"});
    }
    if (!options.models.empty()) {
        auto selection = toml::parse(ReadWholeFile(options.models, size_t{1024} * 1024));
        auto source = fs::weakly_canonical(options.models.parent_path() /
                                           selection["source"].value_or(std::string{}));
        auto rel = source.lexically_relative(package.source_root);
        if (rel.empty() || *rel.begin() == ".." || source.extension() != ".agni" ||
            selection["generated"].value_or(std::string("ui")) != options.module) {
            throw Error("PKG0001", "[veyl].models requires a source in the project source tree and "
                                   "matching generated module");
        }
        const auto models = revision / "models";
        run({ExecutablePath().string(), "check", source.string(), "--module-root",
             package.source_root.string(), "--veyl-export", options.models.string(), "--veyl-out",
             models.string()},
            "model export");
        command.insert(command.end(), {"--types", (models / "types.uix").string()});
        if (bindings) {
            command.insert(command.end(), {"--origins", (models / "types.origin.json").string()});
        }
    }
    run(command, "compilation");
    if (!bindings) {
        return;
    }
    fs::copy_file(sdk.veneer, src / "veyl.agni");
    const auto views = sdk.veneer.parent_path() / "veyl_views.agni";
    if (fs::is_regular_file(views)) {
        fs::copy_file(views, src / "veyl_views.agni");
        ReplaceFileContents(
            src / "views.agni",
            "module views;\npub import veyl_views::{Fields, Flag, Order, Page, Query, "
            "Selection, accept_page, select_local, MAX_LOCAL_ROWS, MAX_PAGE_ROWS, "
            "MAX_VIEW_BYTES};\n");
    }
    if (embed) {
        fs::copy_file(bundle, src / "bundle.uib");
    }
    ReplaceFileContents(src / "lib.agni", facade(revision, embed));
}

void attach(Graph& graph, const std::string& sdk_version, const fs::path& src,
            const fs::path& verify = {}) {
    auto& owner = graph.packages.at(graph.entry);
    Package generated;
    generated.name = owner.veyl->module;
    generated.id = "veyl_generated_" + generated.name;
    generated.version = sdk_version;
    generated.root = generated.logical_root = generated.source_root = fs::canonical(src);
    generated.entry = generated.root / "lib.agni";
    if (!owner.veyl->models.empty()) {
        generated.dependencies.emplace("veyl_host", graph.entry);
    }
    const auto id = generated.id;
    if (!owner.dependencies.emplace(generated.name, id).second ||
        !graph.packages.emplace(id, std::move(generated)).second) {
        throw Error("PKG0001", "[veyl].module conflicts with a project dependency");
    }
    if (!verify.empty()) {
        // A project may import only a subset of its views. Check the full interface once.
        Graph check = graph;
        check.entry = id;
        const auto plan = verify / "check.toml";
        ReplaceFileContents(plan, source_plan(check, {}, {}));
        try {
            run({ExecutablePath().string(), "check", (src / "lib.agni").string(), "--source-plan",
                 plan.string()},
                "binding check");
        } catch (const Error& error) {
            std::string notes;
            try {
                notes = veyl_binding_notes(verify, src, error.what());
            } catch (const std::exception&) {
                // Preserve the original compiler diagnostic if a source changed mid-check.
                notes.clear();
            }
            throw Error(error.code, std::string(error.what()) + notes);
        }
    }
}

std::optional<fs::path> generation(const fs::path& cache, const Json& current, const char* key) {
    const auto n = current.integer_at(key);
    if (!n || *n < 1) {
        return std::nullopt;
    }
    auto path = cache / std::to_string(*n);
    RequireNoLinks(cache, path.filename(), "Veyl generation");
    if (!fs::is_directory(path)) {
        return std::nullopt;
    }
    return path;
}

bool matches(const Json& current, const char* field, const std::string& value) {
    auto previous = current.string_at(field);
    return previous && *previous == value;
}

struct Payload {
    fs::path source;
    std::string bytes, digest;

    explicit Payload(const fs::path& path) : source(path) {}

    const std::string& hash() {
        if (digest.empty() && !source.empty()) {
            bytes = ReadWholeFile(source);
            digest = hash_hex(bytes);
        }
        return digest;
    }
};

// Existing stamps contain one digest. While a replacement is in flight either the old
// or the new file can be on disk. Recover from either point, never from unrelated bytes.
bool owns(const std::string& stamp, const std::string& digest) {
    return !digest.empty() && (stamp == digest ||
                               (stamp.size() == 129 && stamp[64] == '\n' &&
                                (stamp.starts_with(digest) || stamp.ends_with(digest))) ||
                               stamp == "\n" + digest);
}

struct Change {
    fs::path destination, stamp;
    std::string before;
    const Payload* payload;

    void publish() const {
        if (payload->source.empty()) {
            if (!before.empty()) {
                fs::remove(destination);
            }
            fs::remove(stamp);
            return;
        }
        if (before != payload->digest) {
            ReplaceFileContents(stamp, before + "\n" + payload->digest);
            ReplaceFileContents(destination, payload->bytes);
        }
        ReplaceFileContents(stamp, payload->digest);
    }
};

// No deploy lock is held across a compiler invocation. Repeat the checks as a group
// immediately before publishing, even on a no-op build or if the driver selected a
// different cached executable. Only load a source once per pass across both locations.
void deployment(const VeylBuild& build, const fs::path& binary, const fs::path& copy_to,
                std::vector<std::string>* copied) {
    FileLock lock(build.cache / "deploy.lock");
    Payload runtime(build.runtime), bundle(build.bundle);
    std::vector<Change> changes;
    auto inspect = [&](Payload& payload, const fs::path& output, bool copy) {
        const auto stamp =
            build.cache / ("deploy-" + hash_hex(fs::absolute(output).generic_string()));
        RequireNoLinks(build.cache, stamp.filename(), "Veyl deployment stamp");
        const bool stamped = fs::exists(stamp);
        if (payload.source.empty() && !stamped) {
            return; // Embedded mode has no claim on a user's adjacent file.
        }
        RequireNoLinks(output.parent_path(), output.filename(), "Veyl output");
        const auto record = stamped ? ReadWholeFile(stamp, 129) : std::string{};
        const auto before = fs::exists(output) ? hash_hex(ReadWholeFile(output)) : std::string{};
        const bool owned = owns(record, before);
        if (payload.source.empty()) {
            // Retire stale ownership even if the user has removed or edited the old bundle.
            changes.push_back({output, stamp, owned ? before : std::string{}, &payload});
            return;
        }
        if (!copied && (owned || before.empty())) {
            return;
        }
        if (!before.empty() && !owned && before != payload.hash()) {
            throw Error("PKG0003", "refusing to replace unrelated Veyl output " + output.string());
        }
        if (copied && copy) {
            copied->push_back(output.string());
        }
        if (before != payload.hash() || (owned && record != before)) {
            changes.push_back({output, stamp, before, &payload});
        }
    };
    const auto beside = [&](const fs::path& app, bool copy) {
        const auto library = app.parent_path() / build.runtime.filename();
        if (SamePath(app, library)) {
            throw Error("PKG0003", "output conflicts with Veyl runtime " + library.string());
        }
        inspect(runtime, library, copy);
        inspect(bundle, app.string() + ".uib", copy);
    };
    beside(binary, false);
    if (!copy_to.empty() && !SamePath(copy_to, binary.parent_path())) {
        beside(copy_to / binary.filename(), true);
    }
    if (copied) {
        for (const auto& change : changes) {
            change.publish();
        }
    }
}
} // namespace

VeylBuild prepare_veyl(Graph& graph, bool release, const std::string& target) {
    const auto& owner = graph.packages.at(graph.entry);
    const auto& options = *owner.veyl;
    const auto sdk = sdk_for(target);
    const bool embed =
        options.assets == VeylAssets::Embed || (options.assets == VeylAssets::Profile && release);
    const auto relative = fs::path(".agni/veyl") / (release ? "release" : "dev");
    RequireNoLinks(owner.root, relative, "Veyl build directory");
    const auto cache = owner.root / relative;
    fs::create_directories(cache);
    FileLock lock(cache / "generation.lock");
    const auto pointer = cache / "current.json";
    Json current;
    std::optional<fs::path> previous;
    const auto generator = generator_key(owner, sdk, target, embed);
    bool intact = false;
    std::string before;
    const auto artifacts = [&](const fs::path& revision, bool cached) {
        return VeylBuild{sdk.runtime, embed ? fs::path{} : revision / "bundle.uib",
                         cache.parent_path(), cached};
    };
    std::optional<fs::path> revision;
    if (fs::is_regular_file(pointer)) {
        try {
            current = parse_json(ReadWholeFile(pointer, 16384));
            revision = generation(cache, current, "revision");
            previous = generation(cache, current, "sources");
            if (revision) {
                before = inputs(owner, *revision, generator);
            }
            intact = revision && previous && matches(current, "outputs", tree_hash(*revision)) &&
                     matches(current, "bindings", tree_hash(*previous / "src"));
        } catch (const std::exception&) {
            // A missing or damaged local cache is a miss, never permission to use stale output.
            previous.reset();
        }
    }
    if (intact && matches(current, "inputs", before)) {
        attach(graph, sdk.package_version, *previous / "src");
        index_veyl(owner, *revision, *previous / "src");
        return artifacts(*revision, true);
    }
    auto next = current.integer_at("revision").value_or(0);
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
    const bool reusable = intact && !embed && matches(current, "generator", generator);
    const bool discover = reusable || before.empty();
    generate(owner, sdk, fresh, embed, !discover);
    const auto discovered = inputs(owner, fresh, generator);
    const bool reuse =
        reusable && before == discovered &&
        tree_hash(fresh / "meta") == tree_hash(*revision / "meta") &&
        (options.models.empty() || tree_hash(fresh / "models") == tree_hash(*revision / "models"));
    if (!reuse && (discover || before != discovered)) {
        // First build, a contract edit or a newly discovered dependency.
        fs::remove_all(fresh);
        fs::create_directory(fresh);
        generate(owner, sdk, fresh, embed, true);
    }
    const auto signature = reuse ? *current.string_at("bindings") : tree_hash(fresh / "src");
    const bool same = reuse || (previous && fs::is_directory(*previous / "src") &&
                                tree_hash(*previous / "src") == signature);
    const auto src = fs::canonical((same ? *previous : fresh) / "src");
    index_veyl(owner, fresh, src);
    attach(graph, sdk.package_version, src, !same || !options.models.empty() ? fresh : fs::path{});
    auto update = Json::object();
    update.set("revision", Json::number(next));
    update.set("sdk_version", Json::string(sdk.package_version));
    update.set("sources", Json::number(same ? *current.integer_at("sources") : next));
    update.set("generator", Json::string(generator));
    if (generator_key(owner, sdk, target, embed) != generator ||
        inputs(owner, fresh, generator) != discovered) {
        throw Error("PKG0002", "Veyl inputs changed during generation. Run the build again.");
    }
    update.set("inputs", Json::string(discovered));
    update.set("outputs", Json::string(tree_hash(fresh)));
    update.set("bindings", Json::string(signature));
    ReplaceFileContents(pointer, update.dump());
    cleanup.path.clear();
    return artifacts(fresh, false);
}

fs::path attach_cached_veyl(Graph& graph) {
    const auto& owner = graph.packages.at(graph.entry);
    if (!owner.veyl) {
        return {};
    }
    for (const auto* profile : {"dev", "release"}) {
        const auto cache = owner.root / ".agni/veyl" / profile;
        const auto pointer = cache / "current.json";
        if (!fs::is_regular_file(pointer)) {
            continue;
        }
        RequireNoLinks(owner.root, pointer.lexically_relative(owner.root), "Veyl build cache");
        const auto published = parse_json(ReadWholeFile(pointer, 16384));
        const auto revision = generation(cache, published, "revision");
        const auto sources = generation(cache, published, "sources");
        const auto sdk_version = published.string_at("sdk_version");
        if (revision && sources && sdk_version && compatible_veyl_version(*sdk_version) &&
            matches(published, "bindings", tree_hash(*sources / "src"))) {
            attach(graph, *sdk_version, *sources / "src");
            return *revision / "symbols.json";
        }
    }
    throw Error("PKG0002", "run agni check to prepare the Veyl interface");
}

void preflight_veyl(const VeylBuild& build, const fs::path& binary, const fs::path& copy_to) {
    deployment(build, binary, copy_to, nullptr);
}

void deploy_veyl(const VeylBuild& build, const fs::path& binary, const fs::path& copy_to,
                 std::vector<std::string>& copied) {
    deployment(build, binary, copy_to, &copied);
}
} // namespace crux::project
