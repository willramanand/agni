#include "integrations/veyl/ProjectBuild.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "config.hpp"
#include "integrations/veyl/Cache.hpp"
#include "integrations/veyl/Manifest.hpp"
#include "integrations/veyl/SymbolIndex.hpp"
#include "package/Diagnostic.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/PackageGraph.hpp"
#include "platform/Environment.hpp"
#include "platform/FileLock.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"
#include "Target.hpp"
#include "TomlInclude.hpp"

namespace Agni::Project
{
namespace Fs = std::filesystem;
namespace
{
using Agni::Protocol::Json;
using Agni::Protocol::TryParseJson;

auto ReadFileText(const Fs::path& path, size_t limit = size_t{256} * 1024 * 1024) -> std::expected<std::string, Error>
{
    auto read = ReadBounded(path, limit);
    if (read.m_Status != BoundedRead::Status::Ok)
    {
        return Internal::PackageError("", "cannot read file: " + path.string());
    }
    return std::move(read.m_Text);
}

auto WriteAtomic(const Fs::path& path, const std::string& text) -> std::expected<void, Error>
{
    if (auto ok = TryReplaceFileContents(path, text); !ok)
    {
        return Internal::PackageError("", ok.error());
    }
    return {};
}

struct Sdk
{
    Fs::path m_Cli, m_Runtime, m_Veneer, m_Version;
    std::string m_PackageVersion;
};

auto SdkFor(const std::string& target) -> std::expected<Sdk, Error>
{
    if (target != HostTarget().m_Name)
    {
        return Internal::PackageError("PKG0001", "[veyl] requires a native SDK for target " + target);
    }
    const auto k_Custom = TryAgniEnv("VEYL_SDK");
    if (!k_Custom)
    {
        return Internal::PackageError("", k_Custom.error());
    }
    Fs::path root;
    if (*k_Custom)
    {
        root = Fs::path(**k_Custom);
    }
    else
    {
        const auto k_Exe = TryExecutablePath();
        if (!k_Exe)
        {
            return Internal::PackageError("", k_Exe.error());
        }
        root = k_Exe->parent_path().parent_path() / "veyl-sdk";
    }
#ifdef _WIN32
    const auto k_Cli = root / "bin/veyl.exe";
    const auto k_Runtime = root / "bin/veyl.dll";
    const auto k_System = "Windows";
#elif defined(__linux__)
    const auto k_Cli = root / "bin/veyl";
    const auto k_Runtime = root / "lib/libveyl.so";
    const auto k_System = "Linux";
#else
    return Internal::PackageError("PKG0002", "[veyl] SDK unavailable for this platform");
#endif
    const auto k_Veneer = root / "bindings/agni/veyl.agni";
    const auto k_Version = root / "VERSION";
    std::error_code ec;
    if (!root.is_absolute() || !Fs::is_regular_file(k_Cli, ec) || ec || !Fs::is_regular_file(k_Runtime, ec) || ec ||
        !Fs::is_regular_file(k_Veneer, ec) || ec || !Fs::is_regular_file(k_Version, ec) || ec)
    {
        return Internal::PackageError("PKG0002", "install the Veyl SDK and set AGNI_VEYL_SDK to its absolute "
                                                 "directory: " +
                                                     root.string());
    }
    auto infoRes = ReadFileText(k_Version, 4096);
    if (!infoRes)
    {
        return std::unexpected(infoRes.error());
    }
    auto info = std::move(*infoRes);
    std::erase(info, '\r');
    const auto k_End = info.find('\n');
    if (!info.starts_with("Veyl ") || k_End == std::string::npos ||
        info.substr(k_End) != std::string("\nUIX SDK 2\n") + k_System + "\nagni " AGNI_COMPILER_VERSION "\n" ||
        !VeylCache::CompatibleVersion(info.substr(5, k_End - 5)))
    {
        return Internal::PackageError("PKG0002", "incompatible Veyl SDK platform or version in " + k_Version.string());
    }
    return Sdk{k_Cli, k_Runtime, k_Veneer, k_Version, info.substr(5, k_End - 5)};
}

auto Run(const std::vector<std::string>& command, const char* phase) -> std::expected<void, Error>
{
    auto result = TryCaptureProcess(command, size_t{1024} * 1024);
    if (!result)
    {
        return Internal::PackageError("PKG0002", result.error());
    }
    if (result->m_ExitCode != 0)
    {
        return Internal::PackageError("PKG0002",
                                      std::string("Veyl ") + phase + " failed\n" + result->m_Err + result->m_Out);
    }
    return {};
}

auto Watch(Hasher& key, const Fs::path& path) -> std::expected<void, Error>
{
    VeylCache::Part(key, path.generic_string());
    std::error_code ec;
    if (Fs::is_regular_file(path, ec) && !ec)
    {
        auto text = ReadFileText(path);
        if (!text)
        {
            return std::unexpected(text.error());
        }
        VeylCache::Part(key, "file");
        VeylCache::Part(key, *text);
    }
    else if (Fs::is_directory(path, ec) && !ec)
    {
        // UIX globs report each visited directory. Include new matches as well as
        // deletions.
        VeylCache::Part(key, "directory");
        std::set<std::string> names;
        Fs::directory_iterator it(path, ec);
        const Fs::directory_iterator k_End;
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        for (; it != k_End; it.increment(ec))
        {
            std::error_code entryEc;
            names.insert(it->path().filename().generic_string() + (it->is_directory(entryEc) && !entryEc ? "/" : ""));
        }
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        for (const auto& name : names)
        {
            VeylCache::Part(key, name);
        }
    }
    else
    {
        VeylCache::Part(key, "absent");
    }
    return {};
}

auto GeneratorKey(const ProjectInputs& options, const Sdk& sdk, const std::string& target, bool embed)
    -> std::expected<std::string, Error>
{
    Hasher key;
    VeylCache::Part(key, target);
    VeylCache::Part(key, options.m_Module);
    VeylCache::Part(key, embed ? "embedded" : "external");
    const auto k_Exe = TryExecutablePath();
    if (!k_Exe)
    {
        return Internal::PackageError("", k_Exe.error());
    }
    for (const auto& path :
         {sdk.m_Version, sdk.m_Cli, sdk.m_Veneer, sdk.m_Veneer.parent_path() / "veyl_views.agni", *k_Exe})
    {
        if (auto ok = Watch(key, path); !ok)
        {
            return std::unexpected(ok.error());
        }
    }
    VeylCache::Part(key, options.m_Models.generic_string());
    return key.GetHexDigest();
}

auto Inputs(const Package& package, const ProjectInputs& options, const Fs::path& revision,
            const std::string& generator) -> std::expected<std::string, Error>
{
    Hasher key;
    VeylCache::Part(key, generator);
    if (auto ok = Watch(key, options.m_Project); !ok)
    {
        return std::unexpected(ok.error());
    }
    std::error_code ec;
    if (!options.m_Models.empty())
    {
        if (auto ok = Watch(key, options.m_Models); !ok)
        {
            return std::unexpected(ok.error());
        }
        std::set<Fs::path> files;
        Fs::recursive_directory_iterator it(package.m_SourceRoot, ec);
        const Fs::recursive_directory_iterator k_End;
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        for (; it != k_End; it.increment(ec))
        {
            std::error_code entryEc;
            const auto& path = it->path();
            if ((it->is_symlink(entryEc) && !entryEc) || path.filename() == ".agni" || path.filename() == ".git")
            {
                it.disable_recursion_pending();
            }
            else if (it->is_regular_file(entryEc) && !entryEc && path.extension() == ".agni")
            {
                files.insert(path);
            }
        }
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        if (!package.m_Entry.empty() && Fs::is_regular_file(package.m_Entry, ec) && !ec)
        {
            files.insert(package.m_Entry);
        }
        for (const auto& file : files)
        {
            if (auto ok = Watch(key, file); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
    }
    auto depsText = ReadFileText(revision / "inputs.json");
    if (!depsText)
    {
        return std::unexpected(depsText.error());
    }
    auto depsOutcome = TryParseJson(*depsText);
    if (!depsOutcome.m_Value)
    {
        return Internal::PackageError("", depsOutcome.m_Error);
    }
    const auto& deps = *depsOutcome.m_Value;
    auto paths = deps.Get("inputs");
    if (deps.IntegerAt("format") != 1 || !paths || !paths->IsArray() || paths->Items().empty())
    {
        return Internal::PackageError("PKG0002", "invalid Veyl input report");
    }
    for (const auto& path : paths->Items())
    {
        if (!path.IsString() || !Fs::path(path.Text()).is_absolute())
        {
            return Internal::PackageError("PKG0002", "expected absolute Veyl input path");
        }
        // The model export is a derived artifact covered by tree_hash. Its numbered
        // directory must not change the identity of otherwise equal input sets.
        const auto k_Relative = Fs::path(path.Text()).lexically_relative(revision);
        if (options.m_Models.empty() || k_Relative.empty() || *k_Relative.begin() != "models")
        {
            if (auto ok = Watch(key, path.Text()); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
    }
    return key.GetHexDigest();
}

auto Facade(const Fs::path& revision, bool embed) -> std::expected<std::string, Error>
{
    std::string code = "module lib;\npub import veyl::{App, Window, Bundle, Component, "
                       "Instance, "
                       "ModeFlags, VeylError, Subscription, Change, Changes, EventOrigin, "
                       "MAX_PENDING_NOTICES, VeylReloadReport};\n";
    std::map<std::string, std::vector<std::string>> components;
    std::set<std::string> props;
    const std::set<std::string> k_Reserved{"App",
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
    Fs::directory_iterator metaIt(revision / "meta", ec);
    const Fs::directory_iterator k_MetaEnd;
    if (ec)
    {
        return Internal::PackageError("", ec.message());
    }
    for (; metaIt != k_MetaEnd; metaIt.increment(ec))
    {
        std::error_code entryEc;
        auto name = metaIt->path().filename().string();
        if (!name.ends_with(".meta.json"))
        {
            continue;
        }
        name.resize(name.size() - std::string_view(".meta.json").size());
        auto metaText = ReadFileText(metaIt->path());
        if (!metaText)
        {
            return std::unexpected(metaText.error());
        }
        auto metaOutcome = TryParseJson(*metaText);
        if (!metaOutcome.m_Value)
        {
            return Internal::PackageError("", metaOutcome.m_Error);
        }
        const auto& meta = *metaOutcome.m_Value;
        auto component = meta.StringAt("component");
        if (!component || !Fs::is_regular_file(revision / "src" / (name + ".agni"), entryEc) || entryEc)
        {
            return Internal::PackageError("PKG0002", "missing generated Agni component for " + name);
        }
        const auto k_Type = component->substr(component->rfind('.') + 1);
        components[k_Type].push_back(name);
        if (auto slots = meta.Get("slots"); slots && slots->IsArray())
        {
            for (const auto& slot : slots->Items())
            {
                auto kind = slot.StringAt("kind");
                const auto k_Writable = slot.Get("writable");
                if (kind && *kind == "prop" && k_Writable && k_Writable->AsBoolean())
                {
                    props.insert(name);
                }
            }
        }
    }
    if (ec)
    {
        return Internal::PackageError("", ec.message());
    }
    if (components.empty())
    {
        return Internal::PackageError("PKG0002", "no Veyl components generated");
    }
    for (auto& [k_Type, modules] : components)
    {
        std::sort(modules.begin(), modules.end());
        for (const auto& module : modules)
        {
            const bool k_Qualify = modules.size() > 1 || k_Reserved.contains(k_Type);
            std::string alias;
            if (k_Qualify)
            {
                alias.append(module).append("_");
            }
            alias.append(k_Type);
            const auto k_EmitImport = [&](std::string_view suffix)
            {
                code.append("pub import ").append(module).append("::").append(k_Type).append(suffix);
                if (k_Qualify)
                {
                    code.append(" as ").append(alias).append(suffix);
                }
                code += ";\n";
            };
            k_EmitImport("");
            if (props.contains(module) && !components.contains(alias + "_Props"))
            {
                k_EmitImport("_Props");
            }
        }
    }
    if (embed)
    {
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

auto Generate(const Package& package, const ProjectInputs& options, const Sdk& sdk, const Fs::path& revision,
              bool embed, bool bindings) -> std::expected<void, Error>
{
    const auto k_Src = revision / "src";
    const auto k_Bundle = revision / "bundle.uib";
    std::vector<std::string> command{sdk.m_Cli.string(),
                                     "build",
                                     options.m_Project.string(),
                                     "-o",
                                     k_Bundle.string(),
                                     "--meta-dir",
                                     (revision / "meta").string(),
                                     "--inputs",
                                     (revision / "inputs.json").string()};
    if (bindings)
    {
        command.insert(command.end(), {"--bindings-dir", k_Src.string(), "--lang", "agni"});
    }
    std::error_code ec;
    if (!options.m_Models.empty())
    {
        auto selText = ReadFileText(options.m_Models, size_t{1024} * 1024);
        if (!selText)
        {
            return std::unexpected(selText.error());
        }
        auto selRes = TryParseToml(*selText, options.m_Models.string());
        if (!selRes)
        {
            return Internal::PackageError("PKG0001", selRes.error().m_Description);
        }
        const auto& selection = *selRes;
        const auto k_Source =
            Fs::weakly_canonical(options.m_Models.parent_path() / selection["source"].value_or(std::string{}), ec);
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        const auto k_Rel = k_Source.lexically_relative(package.m_SourceRoot);
        if (k_Rel.empty() || *k_Rel.begin() == ".." || k_Source.extension() != ".agni" ||
            selection["generated"].value_or(std::string("ui")) != options.m_Module)
        {
            return Internal::PackageError("PKG0001", "[veyl].models requires a source in the project source tree and "
                                                     "matching generated module");
        }
        const auto k_Exe = TryExecutablePath();
        if (!k_Exe)
        {
            return Internal::PackageError("", k_Exe.error());
        }
        const auto k_Models = revision / "models";
        if (auto ok = Run({k_Exe->string(), "check", k_Source.string(), "--module-root", package.m_SourceRoot.string(),
                           "--veyl-export", options.m_Models.string(), "--veyl-out", k_Models.string()},
                          "model export");
            !ok)
        {
            return ok;
        }
        command.insert(command.end(), {"--types", (k_Models / "types.uix").string()});
        if (bindings)
        {
            command.insert(command.end(), {"--origins", (k_Models / "types.origin.json").string()});
        }
    }
    if (auto ok = Run(command, "compilation"); !ok)
    {
        return ok;
    }
    if (!bindings)
    {
        return {};
    }
    Fs::copy_file(sdk.m_Veneer, k_Src / "veyl.agni", ec);
    if (ec)
    {
        return Internal::PackageError("", ec.message());
    }
    const auto k_Views = sdk.m_Veneer.parent_path() / "veyl_views.agni";
    if (Fs::is_regular_file(k_Views, ec) && !ec)
    {
        Fs::copy_file(k_Views, k_Src / "veyl_views.agni", ec);
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        if (auto ok =
                WriteAtomic(k_Src / "views.agni", "module views;\npub import veyl_views::{Fields, Flag, Order, Page, "
                                                  "Query, "
                                                  "Selection, accept_page, select_local, MAX_LOCAL_ROWS, "
                                                  "MAX_PAGE_ROWS, "
                                                  "MAX_VIEW_BYTES};\n");
            !ok)
        {
            return ok;
        }
    }
    if (embed)
    {
        Fs::copy_file(k_Bundle, k_Src / "bundle.uib", ec);
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
    }
    auto facade = Facade(revision, embed);
    if (!facade)
    {
        return std::unexpected(facade.error());
    }
    return WriteAtomic(k_Src / "lib.agni", *facade);
}

auto AttachAndVerify(Graph& graph, const std::string& sdkVersion, const Fs::path& src, const Fs::path& verify = {})
    -> std::expected<void, Error>
{
    const auto k_Id = VeylCache::Attach(graph, sdkVersion, src);
    if (!k_Id)
    {
        return std::unexpected(k_Id.error());
    }
    if (!verify.empty())
    {
        // A project may import only a subset of its views. Check the full interface
        // once.
        Graph check = graph;
        check.m_Entry = *k_Id;
        const auto k_Plan = verify / "check.toml";
        auto rendered = TryRenderSourcePlan(check, {}, {});
        if (!rendered)
        {
            return std::unexpected(rendered.error());
        }
        if (auto ok = WriteAtomic(k_Plan, *rendered); !ok)
        {
            return ok;
        }
        const auto k_Exe = TryExecutablePath();
        if (!k_Exe)
        {
            return Internal::PackageError("", k_Exe.error());
        }
        auto run = Run({k_Exe->string(), "check", (src / "lib.agni").string(), "--source-plan", k_Plan.string()},
                       "binding check");
        if (!run)
        {
            auto notes = TryBindingNotes(verify, src, run.error().what());
            // Preserve the original compiler diagnostic if a source changed
            // mid-check.
            return Internal::PackageError(run.error().m_Code,
                                          std::string(run.error().what()) + (notes ? *notes : std::string{}));
        }
    }
    return {};
}

} // namespace
auto TryPrepareProjectInputs(Graph& graph, bool release, const std::string& target)
    -> std::expected<ProjectArtifacts, Error>
{
    const auto& owner = graph.m_Packages.at(graph.m_Entry);
    const auto& options = *graph.m_ProjectInputs.at(graph.m_Entry);
    const auto k_Sdk = SdkFor(target);
    if (!k_Sdk)
    {
        return std::unexpected(k_Sdk.error());
    }
    const bool k_Embed = options.m_Assets == ProjectInputs::Assets::Embed ||
                         (options.m_Assets == ProjectInputs::Assets::Profile && release);
    const auto k_Relative = Fs::path(".agni/veyl") / (release ? "release" : "dev");
    if (auto ok = TryRequireNoLinks(owner.m_Root, k_Relative, "Veyl build directory"); !ok)
    {
        return Internal::PackageError("", ok.error());
    }
    const auto k_Cache = owner.m_Root / k_Relative;
    std::error_code ec;
    Fs::create_directories(k_Cache, ec);
    if (ec)
    {
        return Internal::PackageError("", ec.message());
    }
    auto lock = FileLock::TryAcquire(k_Cache / "generation.lock");
    if (!lock)
    {
        return Internal::PackageError("", lock.error());
    }
    const auto k_Pointer = k_Cache / "current.json";
    Json current;
    std::optional<Fs::path> previous;
    const auto k_Generator = GeneratorKey(options, *k_Sdk, target, k_Embed);
    if (!k_Generator)
    {
        return std::unexpected(k_Generator.error());
    }
    bool intact = false;
    std::string before;
    const auto k_Artifacts = [&](const Fs::path& revision, bool cached)
    {
        return ProjectArtifacts{k_Sdk->m_Runtime, k_Embed ? Fs::path{} : revision / "bundle.uib", k_Cache.parent_path(),
                                cached};
    };
    std::optional<Fs::path> revision;
    if (Fs::is_regular_file(k_Pointer, ec) && !ec)
    {
        // A missing or damaged local cache is a miss, never permission to use
        // stale output.
        bool cacheOk = false;
        if (auto pointerText = ReadFileText(k_Pointer, 16384))
        {
            if (auto currentOutcome = TryParseJson(*pointerText); currentOutcome.m_Value)
            {
                current = std::move(*currentOutcome.m_Value);
                auto revRes = VeylCache::Generation(k_Cache, current, "revision");
                auto prevRes = VeylCache::Generation(k_Cache, current, "sources");
                if (revRes && prevRes)
                {
                    revision = std::move(*revRes);
                    previous = std::move(*prevRes);
                    cacheOk = true;
                    if (revision)
                    {
                        if (auto inputs = Inputs(owner, options, *revision, *k_Generator))
                        {
                            before = std::move(*inputs);
                        }
                        else
                        {
                            cacheOk = false;
                        }
                    }
                    if (cacheOk && revision && previous)
                    {
                        auto revHash = VeylCache::TreeHash(*revision);
                        auto bindHash = VeylCache::TreeHash(*previous / "src");
                        if (revHash && bindHash)
                        {
                            intact = VeylCache::Matches(current, "outputs", *revHash) &&
                                     VeylCache::Matches(current, "bindings", *bindHash);
                        }
                        else
                        {
                            cacheOk = false;
                        }
                    }
                }
            }
        }
        if (!cacheOk)
        {
            previous.reset();
        }
    }
    if (intact && VeylCache::Matches(current, "inputs", before))
    {
        if (auto ok = AttachAndVerify(graph, k_Sdk->m_PackageVersion, *previous / "src"); !ok)
        {
            return std::unexpected(ok.error());
        }
        if (auto ok = TryIndexSymbols(owner, options.m_Module, *revision, *previous / "src"); !ok)
        {
            return Internal::PackageError("", ok.error());
        }
        return k_Artifacts(*revision, true);
    }
    auto next = current.IntegerAt("revision").value_or(0);
    if (next < 0 || next == std::numeric_limits<int64_t>::max())
    {
        next = 0;
    }
    while (!Fs::create_directory(k_Cache / std::to_string(++next), ec))
    {
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        if (next == std::numeric_limits<int64_t>::max())
        {
            return Internal::PackageError("PKG0003", "no Veyl generation directory available");
        }
    }
    const auto k_Fresh = k_Cache / std::to_string(next);
    struct Unpublished
    {
        Fs::path m_Path;
        ~Unpublished() noexcept
        {
            if (!m_Path.empty())
            {
                RemoveTreeOrWarn(m_Path);
            }
        }
    } cleanup{k_Fresh};

    // The discovery pass never emits wrappers. External style-only edits can use
    // its bundle directly when the complete generator inputs still match.
    const bool k_Reusable = intact && !k_Embed && VeylCache::Matches(current, "generator", *k_Generator);
    const bool k_Discover = k_Reusable || before.empty();
    if (auto ok = Generate(owner, options, *k_Sdk, k_Fresh, k_Embed, !k_Discover); !ok)
    {
        return std::unexpected(ok.error());
    }
    const auto k_Discovered = Inputs(owner, options, k_Fresh, *k_Generator);
    if (!k_Discovered)
    {
        return std::unexpected(k_Discovered.error());
    }
    bool reuse = false;
    if (k_Reusable && before == *k_Discovered)
    {
        auto freshMeta = VeylCache::TreeHash(k_Fresh / "meta");
        auto prevMeta = VeylCache::TreeHash(*revision / "meta");
        if (!freshMeta)
        {
            return std::unexpected(freshMeta.error());
        }
        if (!prevMeta)
        {
            return std::unexpected(prevMeta.error());
        }
        reuse = (*freshMeta == *prevMeta);
        if (reuse && !options.m_Models.empty())
        {
            auto freshModels = VeylCache::TreeHash(k_Fresh / "models");
            auto prevModels = VeylCache::TreeHash(*revision / "models");
            if (!freshModels)
            {
                return std::unexpected(freshModels.error());
            }
            if (!prevModels)
            {
                return std::unexpected(prevModels.error());
            }
            reuse = (*freshModels == *prevModels);
        }
    }
    if (!reuse && (k_Discover || before != *k_Discovered))
    {
        // First build, a contract edit or a newly discovered dependency.
        Fs::remove_all(k_Fresh, ec);
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        Fs::create_directory(k_Fresh, ec);
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        if (auto ok = Generate(owner, options, *k_Sdk, k_Fresh, k_Embed, true); !ok)
        {
            return std::unexpected(ok.error());
        }
    }
    std::string signature;
    if (reuse)
    {
        signature = *current.StringAt("bindings");
    }
    else
    {
        auto hash = VeylCache::TreeHash(k_Fresh / "src");
        if (!hash)
        {
            return std::unexpected(hash.error());
        }
        signature = std::move(*hash);
    }
    bool same = reuse;
    if (!same && previous && Fs::is_directory(*previous / "src", ec) && !ec)
    {
        auto prevHash = VeylCache::TreeHash(*previous / "src");
        if (!prevHash)
        {
            return std::unexpected(prevHash.error());
        }
        same = (*prevHash == signature);
    }
    const auto k_Src = Fs::canonical((same ? *previous : k_Fresh) / "src", ec);
    if (ec)
    {
        return Internal::PackageError("", ec.message());
    }
    if (auto ok = TryIndexSymbols(owner, options.m_Module, k_Fresh, k_Src); !ok)
    {
        return Internal::PackageError("", ok.error());
    }
    if (auto ok = AttachAndVerify(graph, k_Sdk->m_PackageVersion, k_Src,
                                  !same || !options.m_Models.empty() ? k_Fresh : Fs::path{});
        !ok)
    {
        return std::unexpected(ok.error());
    }
    auto update = Json::Object();
    update.Set("revision", Json::Number(next));
    update.Set("sdk_version", Json::String(k_Sdk->m_PackageVersion));
    update.Set("sources", Json::Number(same ? *current.IntegerAt("sources") : next));
    update.Set("generator", Json::String(*k_Generator));
    const auto k_RecheckGen = GeneratorKey(options, *k_Sdk, target, k_Embed);
    if (!k_RecheckGen)
    {
        return std::unexpected(k_RecheckGen.error());
    }
    const auto k_RecheckInputs = Inputs(owner, options, k_Fresh, *k_Generator);
    if (!k_RecheckInputs)
    {
        return std::unexpected(k_RecheckInputs.error());
    }
    if (*k_RecheckGen != *k_Generator || *k_RecheckInputs != *k_Discovered)
    {
        return Internal::PackageError("PKG0002", "Veyl inputs changed during generation. Run the build again.");
    }
    update.Set("inputs", Json::String(*k_Discovered));
    auto freshHash = VeylCache::TreeHash(k_Fresh);
    if (!freshHash)
    {
        return std::unexpected(freshHash.error());
    }
    update.Set("outputs", Json::String(*freshHash));
    update.Set("bindings", Json::String(signature));
    if (auto ok = WriteAtomic(k_Pointer, update.Dump()); !ok)
    {
        return std::unexpected(ok.error());
    }
    cleanup.m_Path.clear();
    return k_Artifacts(k_Fresh, false);
}

} // namespace Agni::Project
