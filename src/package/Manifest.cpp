#include "package/Manifest.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "GitSource.hpp"
#include "model/LanguageMode.hpp"
#include "Noop.hpp"
#include "package/CImportTable.hpp"
#include "package/CInputs.hpp"
#include "package/CInteropTable.hpp"
#include "package/CSourceTable.hpp"
#include "package/DependencyChoice.hpp"
#include "package/Diagnostic.hpp"
#include "package/Discovery.hpp"
#include "package/Document.hpp"
#include "package/LinkInputs.hpp"
#include "package/ManifestPathOptions.hpp"
#include "package/ManifestSection.hpp"
#include "package/PackageGraph.hpp"
#include "package/PanicPolicy.hpp"
#include "package/Paths.hpp"
#include "package/Workspace.hpp"
#include "RegistrySource.hpp"
#include "support/Fingerprint.hpp"
#include "Target.hpp"
#include "TomlInclude.hpp"

namespace Agni::Project
{
namespace Fs = std::filesystem;
} // namespace Agni::Project

namespace Agni::Project::Internal
{
namespace
{

auto CheckPackageName(std::string_view name) -> std::expected<void, Error>
{
    if (!std::all_of(name.begin(), name.end(),
                     [](char c)
                     {
                         return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                                c == '_' || c == '-';
                     }))
    {
        return PackageError("PKG0001", "package names use ASCII letters, digits, '_' or '-'; import "
                                       "aliases are "
                                       "explicit dependency keys");
    }
    return {};
}

} // namespace
} // namespace Agni::Project::Internal

namespace Agni::Project::Internal
{

auto ReadPackage(GitFetch gitFetch, const Fs::path& root, const Fs::path& workspace, const Fs::path& logicalRoot,
                 const Fs::path& workspaceLogical, const toml::table* replacement, const GitResolverFn* gitResolver,
                 bool resolveDependencies, const RegistryResolverFn* registryResolver,
                 std::shared_ptr<const ProjectInputs>* applicationInputs) -> std::expected<Package, Error>
{
    toml::table data;
    if (replacement)
    {
        data = *replacement;
    }
    else
    {
        auto doc = ReadDocument(RequiredManifestIn(root));
        if (!doc)
        {
            return std::unexpected(doc.error());
        }
        data = std::move(*doc);
    }
    for (const auto& [key, unused] : data)
    {
        (void)unused;
        if (key.str() != "package" && key.str() != "dependencies" && key.str() != "tool" && key.str() != "native" &&
            key.str() != "profile" && key.str() != "target" && key.str() != "c-import" && key.str() != "c-interop" &&
            key.str() != "c-source" && key.str() != "features" && key.str() != "lib" && key.str() != "workspace" &&
            key.str() != k_ProjectSection.m_Name && key.str() != "build")
        { // D-B20
            return PackageError("PKG0901", "unsupported manifest section: " + ShownKey(key.str()) +
                                               "; arbitrary hooks are not executed");
        }
    }
    std::error_code rootEc;
    const auto k_CanonicalRoot = Fs::canonical(root, rootEc);
    if (rootEc)
    {
        return PackageError("PKG0002", "cannot resolve directory: " + root.string());
    }
    std::error_code wsEc;
    const auto k_CanonicalWorkspace = Fs::canonical(workspace, wsEc);
    if (wsEc)
    {
        return PackageError("PKG0002", "cannot resolve directory: " + workspace.string());
    }
    Package package;
    if (auto ok = ParseBuildTable(data, k_CanonicalRoot, package); !ok)
    {
        return std::unexpected(ok.error());
    }
    auto inputs = ReadProjectInputs(data, root, workspace, {RequireString, ContainedPath, CImportIdentifier});
    if (!inputs)
    {
        return std::unexpected(inputs.error());
    }
    if (applicationInputs)
    {
        *applicationInputs = std::move(*inputs);
    }
    // RF2.a2 (history.md#library-output): `[lib]`. Untrusted input: the three
    // keys only, `kind` one of two words, `name` a bounded file stem
    // ([A-Za-z0-9_-], <= 64), `header` a contained `.h` path; values are never
    // echoed.
    if (data.contains("lib"))
    {
        const auto* lib = data["lib"].as_table();
        if (!lib)
        {
            return PackageError("PKG0001", "[lib] must be a table");
        }
        for (const auto& [field, value] : *lib)
        {
            const auto* text = value.as_string();
            if (field.str() != "kind" && field.str() != "name" && field.str() != "header" &&
                field.str() != "deny-panic-from" && field.str() != "panic-allowlist")
            {
                return PackageError("PKG0001", "[lib] takes kind, name, header, deny-panic-from "
                                               "and panic-allowlist only");
            }
            if (field.str() == "deny-panic-from")
            {
                // F-040: untrusted input: bounded count, C identifiers only, never
                // echoed.
                const auto* list = value.as_array();
                if (!list || list->size() > k_MaxPanicEntries)
                {
                    return PackageError("PKG0001", "[lib] deny-panic-from must be an array of at "
                                                   "most " +
                                                       std::to_string(k_MaxPanicEntries) + " C symbols");
                }
                for (const auto& item : *list)
                {
                    const auto* symbol = item.as_string();
                    if (!symbol || !ValidCSymbol(symbol->get()))
                    {
                        return PackageError("PKG0001", "[lib] deny-panic-from entries are `export C "
                                                       "fn` symbols (C identifiers, at most 255 "
                                                       "characters)");
                    }
                    auto& entries = package.m_LibDenyPanicFrom;
                    if (std::find(entries.begin(), entries.end(), symbol->get()) == entries.end())
                    {
                        entries.push_back(symbol->get());
                    }
                }
                continue;
            }
            if (!text)
            {
                return PackageError("PKG0001", "[lib] " + std::string(field.str()) + " must be a string");
            }
            const std::string& v = text->get();
            if (field.str() == "kind")
            {
                if (v != "shared" && v != "static" && v != "reloadable")
                {
                    return PackageError("PKG0001", "[lib] kind must be \"shared\", \"static\", or \"reloadable\"");
                }
                package.m_LibKind = v;
            }
            else if (field.str() == "name")
            {
                const bool k_Valid = !v.empty() && v.size() <= 64 &&
                                     std::all_of(v.begin(), v.end(),
                                                 [](char c)
                                                 {
                                                     return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                                            (c >= '0' && c <= '9') || c == '_' || c == '-';
                                                 });
                if (!k_Valid)
                {
                    return PackageError("PKG0001", "[lib] name must be 1-64 letters, digits, '_' or '-'");
                }
                package.m_LibName = v;
            }
            else if (field.str() == "panic-allowlist")
            {
                if (v.empty() || v.size() > 4096)
                {
                    return PackageError("PKG0001", "[lib] panic-allowlist must be a relative file path");
                }
                auto p = ContainedPath(root, v);
                if (!p)
                {
                    return std::unexpected(p.error());
                }
                package.m_LibPanicAllowlist = std::move(*p);
            }
            else
            {
                if (v.size() > 4096 || !v.ends_with(".h"))
                {
                    return PackageError("PKG0001", "[lib] header must be a relative .h path");
                }
                auto p = ContainedPath(root, v);
                if (!p)
                {
                    return std::unexpected(p.error());
                }
                package.m_LibHeader = std::move(*p);
            }
        }
        if (package.m_LibKind.empty())
        {
            return PackageError("PKG0001", "[lib] needs kind = \"shared\", \"static\", or \"reloadable\"");
        }
    }
    // R6a.8 (D988): `[target.<alias>] libraries = ["user32"]`. Untrusted input:
    // known target names only, the keys below, bare library names
    // (valid_link_library: never a linker flag or a path), at most
    // max_link_libraries per target, no repeats. Values are never echoed.
    if (data.contains("target"))
    {
        const auto* targets = data["target"].as_table();
        if (!targets)
        {
            return PackageError("PKG0001", "[target] must be a table of [target.<name>] tables");
        }
        std::string known;
        for (const auto& description : TargetDescriptions())
        {
            known += (known.empty() ? "" : ", ") + std::string(description.m_Name);
        }
        for (const auto& [name, node] : *targets)
        {
            if (!FindTarget(name.str()))
            {
                return PackageError("PKG0001", "unknown target in [target.*]; targets are " + known);
            }
            const std::string k_Where = "[target." + std::string(name.str()) + "]";
            const auto* table = node.as_table();
            if (!table)
            {
                return PackageError("PKG0001", k_Where + " must be a table");
            }
            for (const auto& [field, value] : *table)
            {
                if (field.str() == "cpu")
                {
                    // H5.2: a known CPU of that target; values are never echoed.
                    const auto* cpu = value.as_string();
                    const auto k_Error = cpu ? TargetConfigError(*FindTarget(name.str()), cpu->get(), {})
                                             : std::string("must be a string");
                    if (!k_Error.empty())
                    {
                        auto message = k_Where;
                        message.append(" cpu: ").append(k_Error);
                        return PackageError("PKG0001", message);
                    }
                    package.m_Cpus[std::string(name.str())] = cpu->get();
                    continue;
                }
                if (field.str() == "features")
                {
                    // H5.2: `+name` / `-name` changes of known features, bounded.
                    const auto* list = value.as_array();
                    if (!list || list->size() > k_MaxTargetFeatureChanges)
                    {
                        return PackageError("PKG0001", k_Where + " features must be an array of at most " +
                                                           std::to_string(k_MaxTargetFeatureChanges) +
                                                           " `+name` / `-name` strings");
                    }
                    std::vector<std::string> changes;
                    for (const auto& entry : *list)
                    {
                        const auto* change = entry.as_string();
                        if (!change)
                        {
                            return PackageError("PKG0001", k_Where + " features holds `+name` / `-name` strings");
                        }
                        changes.push_back(change->get());
                    }
                    if (const auto k_Error = TargetConfigError(*FindTarget(name.str()), {}, changes); !k_Error.empty())
                    {
                        auto message = k_Where;
                        message.append(" features: ").append(k_Error);
                        return PackageError("PKG0001", message);
                    }
                    package.m_TargetFeatures[std::string(name.str())] = std::move(changes);
                    continue;
                }
                if (field.str() == "library-dirs")
                {
                    // CI.2: package-relative directories, syntax only here (`check`
                    // passes before the library is built); resolve_link_inputs confines
                    // them.
                    const auto* list = value.as_array();
                    if (!list || list->size() > k_MaxLibraryDirs)
                    {
                        return PackageError("PKG0001", k_Where + " library-dirs must be an array of at most " +
                                                           std::to_string(k_MaxLibraryDirs) +
                                                           " package-relative directories");
                    }
                    if (list->empty())
                    {
                        continue;
                    }
                    auto& dirs = package.m_LibraryDirs[std::string(name.str())];
                    for (size_t i = 0; i < list->size(); ++i)
                    {
                        const auto* entry = (*list)[i].as_string();
                        const std::string k_At = k_Where + " library-dirs[" + std::to_string(i) + "]";
                        if (!entry || !ValidLibraryDir(entry->get()))
                        {
                            return PackageError("PKG0001", k_At +
                                                               " must be a package-relative directory: '/'-separated "
                                                               "segments of ASCII letters, digits, '_', '.', '+' or "
                                                               "'-', "
                                                               "no '.' or '..' segment, not starting with '-', 1 to " +
                                                               std::to_string(k_MaxLibraryDirBytes) + " bytes");
                        }
                        if (std::find(dirs.begin(), dirs.end(), entry->get()) != dirs.end())
                        {
                            return PackageError("PKG0001", k_At + " repeats an earlier directory");
                        }
                        dirs.push_back(entry->get());
                    }
                    continue;
                }
                if (field.str() != "libraries")
                {
                    return PackageError("PKG0001", k_Where + " supports only the libraries, library-dirs, cpu "
                                                             "and features keys");
                }
                const auto* list = value.as_array();
                if (!list)
                {
                    return PackageError("PKG0001", k_Where + " libraries must be an array of library names");
                }
                if (list->size() > k_MaxLinkLibraries)
                {
                    return PackageError("PKG0001", k_Where + " libraries holds at most " +
                                                       std::to_string(k_MaxLinkLibraries) + " names");
                }
                if (list->empty())
                {
                    continue; // HX1.7 (L313): names nothing -> no entry, lock digest
                              // unchanged
                }
                auto& names = package.m_Libraries[std::string(name.str())];
                for (size_t i = 0; i < list->size(); ++i)
                {
                    const auto* entry = (*list)[i].as_string();
                    const std::string k_At = k_Where + " libraries[" + std::to_string(i) + "]";
                    if (!entry || !ValidLinkLibrary(entry->get()))
                    {
                        return PackageError("PKG0001", k_At +
                                                           " must be a bare library name: ASCII letters, "
                                                           "digits, '_', '.', '+' or '-', 1 to " +
                                                           std::to_string(k_MaxLinkLibraryName) +
                                                           " bytes, not starting with '-' or '.'");
                    }
                    if (std::find(names.begin(), names.end(), entry->get()) != names.end())
                    {
                        return PackageError("PKG0001", k_At + " repeats an earlier library");
                    }
                    names.push_back(entry->get());
                }
            }
        }
    }
    if (data.contains("c-import"))
    {
        // D-C288: only the root package builds c-imports (attach_c_imports /
        // generate_c_imports act on the entry); a dependency that declared one
        // would fail later as an unresolved import, so it is a config error here.
        if (k_CanonicalRoot != k_CanonicalWorkspace)
        {
            return PackageError("PKG0001", "[c-import] is allowed only in the root package (slice 1); "
                                           "dependency at " +
                                               root.string() + " declares it");
        }
        auto ci = CImports(*data["c-import"].node(), k_CanonicalRoot);
        if (!ci)
        {
            return std::unexpected(ci.error());
        }
        package.m_CImports = std::move(*ci);
    }
    if (data.contains("c-interop"))
    {
        const bool k_IsRoot = k_CanonicalRoot == k_CanonicalWorkspace;
        auto ci = CInteropFromToml(*data["c-interop"].node(), k_IsRoot);
        if (!ci)
        {
            return std::unexpected(ci.error());
        }
        package.m_CInterop = std::move(*ci);
    }
    if (data.contains("c-source"))
    {
        auto cs = CSourcesFromToml(*data["c-source"].node());
        if (!cs)
        {
            return std::unexpected(cs.error());
        }
        package.m_CSources = std::move(*cs);
    }
    const auto* declaration = data["package"].as_table();
    if (!declaration)
    {
        return PackageError("PKG0001", "manifest requires [package]");
    }
    if (declaration->contains("build") || declaration->contains("hooks"))
    {
        return PackageError("PKG0901", "ordinary packages cannot execute arbitrary build hooks");
    }
    package.m_Root = k_CanonicalRoot;
    package.m_LogicalRoot = logicalRoot.empty() ? NormalizeLogical(package.m_Root) : NormalizeLogical(logicalRoot);
    const Fs::path k_WsLogical =
        workspaceLogical.empty() ? NormalizeLogical(workspace) : NormalizeLogical(workspaceLogical);
    auto pkgName = RequireString(*declaration, "name");
    if (!pkgName)
    {
        return std::unexpected(pkgName.error());
    }
    auto pkgVer = RequireString(*declaration, "version");
    if (!pkgVer)
    {
        return std::unexpected(pkgVer.error());
    }
    package.m_Name = std::move(*pkgName);
    package.m_Version = std::move(*pkgVer);
    if (auto ok = CheckPackageName(package.m_Name); !ok)
    {
        return std::unexpected(ok.error());
    }
    if (declaration->contains("language"))
    {
        const auto* lang = (*declaration)["language"].as_string();
        const auto k_Parsed = lang ? Agni::ParseLanguageMode(lang->get()) : std::nullopt;
        if (!k_Parsed)
        {
            return PackageError("PKG0001", "[package] language must be \"legacy\" or \"2026\"");
        }
        package.m_LanguageMode = *k_Parsed;
        package.m_LanguageModeExplicit = true;
    }
    // H1.3a: `[profile.dev|release] debug = "none|lines|full"`. Untrusted input:
    // only the two profile names and the one key are accepted, the value is one
    // of three fixed spellings (the value itself is never echoed: the diagnostic
    // names the profile only).
    if (data.contains("profile"))
    {
        const auto* profiles = data["profile"].as_table();
        if (!profiles)
        {
            return PackageError("PKG0001", "[profile] must be a table of [profile.dev] / [profile.release]");
        }
        if (profiles->size() > Agni::k_MaxBuildFeatures)
        {
            return PackageError("PKG0001", "[profile] declares more than " + std::to_string(Agni::k_MaxBuildFeatures) +
                                               " profiles");
        }
        for (const auto& [name, node] : *profiles)
        {
            const bool k_Dev = name.str() == "dev";
            if (!k_Dev && name.str() != "release")
            {
                // H5.3a (D-H5.7): a custom profile names only what it inherits. The
                // name and value are never echoed.
                const auto* custom = node.as_table();
                const auto* inherits = custom && custom->size() == 1 ? (*custom)["inherits"].as_string() : nullptr;
                if (!Agni::ValidBuildName(name.str()) || !inherits ||
                    (inherits->get() != "dev" && inherits->get() != "release"))
                {
                    return PackageError("PKG0001", "a custom [profile.<name>] (name: lowercase ASCII letters, "
                                                   "digits, '_' or '-', at most 64 bytes) takes exactly "
                                                   "inherits = \"dev\" or \"release\"");
                }
                package.m_ProfileInherits[std::string(name.str())] = inherits->get();
                continue;
            }
            const auto* profile = node.as_table();
            if (!profile)
            {
                return PackageError("PKG0001", "[profile." + std::string(name.str()) + "] must be a table");
            }
            for (const auto& [field, value] : *profile)
            {
                if (field.str() == "sanitize")
                {
                    // H1.5 slice 5c (D515): a compiler sanitizer set name or `none`;
                    // value never echoed.
                    const auto* text = value.as_string();
                    const auto k_Set = text ? SanitizerSet(text->get()) : std::nullopt;
                    if (!text || (!k_Set && text->get() != "none"))
                    {
                        return PackageError("PKG0001", "[profile." + std::string(name.str()) + "] sanitize must be " +
                                                           SanitizerChoices(true, true));
                    }
                    (k_Dev ? package.m_SanitizeDev : package.m_SanitizeRelease) = k_Set ? *k_Set : std::string("none");
                    continue;
                }
                if (field.str() == "opt-level")
                {
                    // P2 a6 (D-P2.35): the code generator's level; value never echoed.
                    const auto* number = value.as_integer();
                    if (!number || number->get() < 0 || number->get() > 3)
                    {
                        return PackageError("PKG0001",
                                            "[profile." + std::string(name.str()) + "] opt-level must be 0, 1, 2 or 3");
                    }
                    (k_Dev ? package.m_OptLevelDev : package.m_OptLevelRelease) = static_cast<int>(number->get());
                    continue;
                }
                if (field.str() == "lto")
                {
                    // R10.3 / L4.7 A6: `"off"`, `"full"`, or alias `"thin"`; value never
                    // echoed.
                    const auto* text = value.as_string();
                    if (!text || (text->get() != "off" && text->get() != "full" && text->get() != "thin"))
                    {
                        return PackageError("PKG0001", "[profile." + std::string(name.str()) +
                                                           "] lto must be \"off\", \"full\" or \"thin\"");
                    }
                    (k_Dev ? package.m_LtoDev : package.m_LtoRelease) = text->get();
                    continue;
                }
                if (field.str() != "debug")
                {
                    return PackageError("PKG0001", "[profile." + std::string(name.str()) +
                                                       "] supports only the debug, lto, opt-level and sanitize "
                                                       "keys");
                }
                const auto* level = value.as_string();
                if (!level || (level->get() != "none" && level->get() != "lines" && level->get() != "full"))
                {
                    return PackageError("PKG0001", "[profile." + std::string(name.str()) +
                                                       "] debug must be \"none\", \"lines\" or \"full\"");
                }
                (k_Dev ? package.m_DebugDev : package.m_DebugRelease) = level->get();
            }
        }
    }
    // H5.3a slice 1: `[features]` (spec 16 rule 4). Untrusted input: bounded
    // counts (D-H5.5), names checked by spelling, entries must name declared
    // features; names and values are never echoed.
    if (data.contains("features"))
    {
        const auto* table = data["features"].as_table();
        if (!table)
        {
            return PackageError("PKG0001", "[features] must be a table of name = [features]");
        }
        if (table->size() > Agni::k_MaxBuildFeatures)
        {
            return PackageError("PKG0001", "[features] declares more than " + std::to_string(Agni::k_MaxBuildFeatures) +
                                               " features");
        }
        for (const auto& [name, node] : *table)
        {
            const auto* list = node.as_array();
            const bool k_IsDefault = name.str() == "default";
            if (!list || (!k_IsDefault && !Agni::ValidBuildName(name.str())))
            {
                return PackageError("PKG0001", "a [features] entry is name = [\"feature\", ..] with a name of "
                                               "lowercase ASCII letters, digits, '_' or '-', at most 64 bytes");
            }
            if (list->size() > Agni::k_MaxBuildFeatures)
            {
                return PackageError("PKG0001", "a [features] entry lists more than " +
                                                   std::to_string(Agni::k_MaxBuildFeatures) + " features");
            }
            std::vector<std::string> entries;
            for (const auto& item : *list)
            {
                const auto* text = item.as_string();
                // H5.3a slice 2: `feature` of this package or `dep/feature` of a
                // dependency (one level; the dependency key and its feature are checked
                // below / at resolution).
                const auto k_Slash = text ? text->get().find('/') : std::string::npos;
                if (!text ||
                    (k_Slash == std::string::npos ? !Agni::ValidBuildName(text->get())
                                                  : !ValidAlias(text->get().substr(0, k_Slash)) ||
                                                        !Agni::ValidBuildName(text->get().substr(k_Slash + 1))))
                {
                    return PackageError("PKG0001", "[features] entries are \"feature\" or \"dependency/feature\" "
                                                   "(lowercase ASCII letters, digits, '_' or '-', at most 64 "
                                                   "bytes)");
                }
                entries.push_back(text->get());
            }
            (k_IsDefault ? package.m_DefaultFeatures : package.m_Features[std::string(name.str())]) =
                std::move(entries);
        }
        const auto k_Declared = [&](const std::vector<std::string>& entries) -> std::expected<void, Error>
        {
            for (const auto& entry : entries)
            {
                if (entry.find('/') == std::string::npos && !package.m_Features.contains(entry))
                {
                    return PackageError("PKG0001", "a [features] entry names a feature [features] does not "
                                                   "declare");
                }
            }
            return {};
        };
        if (auto ok = k_Declared(package.m_DefaultFeatures); !ok)
        {
            return std::unexpected(ok.error());
        }
        for (const auto& [k_Unused, k_Entries] : package.m_Features)
        {
            (void)k_Unused;
            if (auto ok = k_Declared(k_Entries); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
    }
    auto srcRoot = ContainedPath(root, (*declaration)["source_root"].value_or(std::string{"src"}));
    if (!srcRoot)
    {
        return std::unexpected(srcRoot.error());
    }
    package.m_SourceRoot = std::move(*srcRoot);
    std::string entry = (*declaration)["entry"].value_or(std::string{});
    if (entry.empty())
    {
        entry = "src/lib.agni";
        for (const std::string k_Stem : {"src/main", "src/lib"})
        {
            std::error_code ec;
            if (Fs::is_regular_file(root / (k_Stem + ".agni"), ec) && !ec)
            {
                entry = k_Stem + ".agni";
                break;
            }
        }
    }
    auto pkgEntry = ContainedPath(root, entry);
    if (!pkgEntry)
    {
        return std::unexpected(pkgEntry.error());
    }
    package.m_Entry = std::move(*pkgEntry);
    std::error_code entryError;
    if (!Fs::is_regular_file(package.m_Entry, entryError))
    {
        return PackageError("PKG0002", "missing package entry: " + package.m_Entry.string());
    }
    if (package.m_Entry.extension() != ".agni")
    {
        return PackageError("PKG0003", "package entries require .agni sources");
    }
    if (data.contains("native"))
    {
        return PackageError("PKG0901", "native recipes are being integrated; foreign-call/binding execution "
                                       "remains unsupported");
    }
    if (!resolveDependencies)
    {
        return package;
    }
    toml::table resolution{{"name", package.m_Name},
                           {"version", package.m_Version},
                           {"source_root", PortablePath(package.m_SourceRoot, root)},
                           {"entry", PortablePath(package.m_Entry, root)}};
    if (package.m_LanguageModeExplicit)
    {
        resolution.insert("language", std::string(Agni::LanguageModeName(package.m_LanguageMode)));
    }
    toml::table requirements;
    std::map<std::string, RegistryConfig> regCfgCache;
    std::map<std::pair<std::string, std::string>, std::vector<RegistryIndexVersion>> regIndexCache;
    if (const auto* dependencies = data["dependencies"].as_table())
    {
        const bool k_InRegistryPkg = FindRegistryOrigin(package.m_Root) != nullptr;
        for (const auto& [key, node] : *dependencies)
        {
            std::string alias{key.str()};
            const auto* requirement = node.as_table();
            const auto* shorthand = node.as_string();
            if (auto ok = RequireDependencyAlias(alias); !ok)
            {
                return std::unexpected(ok.error());
            }
            if (!requirement && !shorthand)
            {
                return PackageError("PKG0004", "dependency keys must be explicit source identifiers with a local "
                                               "path table or version requirement: " +
                                                   ShownKey(alias));
            }
            if (requirement)
            {
                for (const auto& [field, unused] : *requirement)
                {
                    (void)unused;
                    if (field.str() != "path" && field.str() != "version" && field.str() != "features" &&
                        field.str() != "default_features" && field.str() != "git" && field.str() != "rev" &&
                        field.str() != "tag" && field.str() != "branch" && field.str() != "subdir" &&
                        field.str() != "package" && field.str() != "registry" && field.str() != "shared")
                    {
                        return PackageError("PKG0901", "only path, git, and registry sources are "
                                                       "supported; unsupported field: " +
                                                           ShownKey(field.str()));
                    }
                }
            }
            Dependency dependency;
            toml::table locked;
            const bool k_IsGit = requirement && requirement->contains("git");
            const bool k_IsPath = requirement && requirement->contains("path");
            if (requirement && requirement->contains("registry") && (k_IsGit || k_IsPath))
            {
                return PackageError("PKG0001", "[dependencies] " + alias +
                                                   " cannot mix registry with path or git "
                                                   "sources");
            }
            if (k_InRegistryPkg && (k_IsGit || k_IsPath))
            {
                return PackageError("PKG0001", "published registry package '" + package.m_Name +
                                                   "' cannot declare path or git dependencies ('" + alias + "')");
            }
            if (k_IsGit)
            {
                // RF2.c PK.1 & G0.1: untrusted URL / ref selectors / monorepo
                // selectors.
                if (k_IsPath)
                {
                    return PackageError("PKG0001", "[dependencies] " + alias + " names both a path and a git source");
                }
                GitDepSpec spec;
                auto url = RequireString(*requirement, "git");
                if (!url)
                {
                    return std::unexpected(url.error());
                }
                spec.m_Url = std::move(*url);
                if (!ValidGitUrl(spec.m_Url))
                {
                    return PackageError("PKG0001", "[dependencies] " + alias +
                                                       " git URL must use https://, ssh://, file://, or "
                                                       "user@host:path, <= 2048 bytes of safe printable ASCII "
                                                       "without spaces, '\\', brackets, or leading '-'");
                }
                if (const auto k_Here = FindGitLocation(root);
                    k_Here && !k_Here->m_Source->m_Url.starts_with("file://") && spec.m_Url.starts_with("file://"))
                {
                    return PackageError("PKG0001", "[dependencies] " + alias +
                                                       " inside a remote git package cannot depend on a file:// "
                                                       "repository");
                }
                int refCount = 0;
                if (requirement->contains("rev"))
                {
                    auto rev = RequireString(*requirement, "rev");
                    if (!rev)
                    {
                        return std::unexpected(rev.error());
                    }
                    spec.m_Rev = std::move(*rev);
                    if (!ValidGitRevSpec(spec.m_Rev))
                    {
                        return PackageError("PKG0001", "[dependencies] " + alias +
                                                           " rev must be a 7- to 64-digit lower-case hex commit "
                                                           "hash");
                    }
                    ++refCount;
                }
                if (requirement->contains("tag"))
                {
                    auto tag = RequireString(*requirement, "tag");
                    if (!tag)
                    {
                        return std::unexpected(tag.error());
                    }
                    spec.m_Tag = std::move(*tag);
                    if (!ValidGitRef(spec.m_Tag))
                    {
                        return PackageError("PKG0001", "[dependencies] " + alias +
                                                           " tag must be 1..256 bytes of safe "
                                                           "printable ASCII without whitespace, '..', "
                                                           "or leading '-'");
                    }
                    ++refCount;
                }
                if (requirement->contains("branch"))
                {
                    auto br = RequireString(*requirement, "branch");
                    if (!br)
                    {
                        return std::unexpected(br.error());
                    }
                    spec.m_Branch = std::move(*br);
                    if (!ValidGitRef(spec.m_Branch))
                    {
                        return PackageError("PKG0001", "[dependencies] " + alias +
                                                           " branch must be 1..256 bytes of safe printable ASCII "
                                                           "without whitespace, '..', or leading '-'");
                    }
                    ++refCount;
                }
                if (requirement->contains("version"))
                {
                    auto ver = RequireString(*requirement, "version");
                    if (!ver)
                    {
                        return std::unexpected(ver.error());
                    }
                    spec.m_Version = std::move(*ver);
                    if (!ValidSemverReq(spec.m_Version))
                    {
                        return PackageError("PKG0001", "[dependencies] " + alias +
                                                           " version must be a valid semver requirement "
                                                           "(1..256 bytes, no '..', no leading '-', no control "
                                                           "bytes)");
                    }
                    ++refCount;
                }
                if (refCount != 1)
                {
                    return PackageError("PKG0001", "[dependencies] " + alias +
                                                       " git dependency requires exactly one of "
                                                       "rev, tag, branch, or version");
                }
                if (requirement->contains("subdir") && requirement->contains("package"))
                {
                    return PackageError("PKG0001", "[dependencies] " + alias +
                                                       " git dependency cannot specify both subdir and package");
                }
                if (requirement->contains("subdir"))
                {
                    auto sub = RequireString(*requirement, "subdir");
                    if (!sub)
                    {
                        return std::unexpected(sub.error());
                    }
                    spec.m_Subdir = std::move(*sub);
                    if (!ValidGitSubdir(spec.m_Subdir))
                    {
                        return PackageError("PKG0001", "[dependencies] " + alias +
                                                           " subdir must be a safe package-relative path (1..256 "
                                                           "bytes, no '..', whitespace, '\\', ':', or leading "
                                                           "'-')");
                    }
                }
                if (requirement->contains("package"))
                {
                    auto pkg = RequireString(*requirement, "package");
                    if (!pkg)
                    {
                        return std::unexpected(pkg.error());
                    }
                    spec.m_Package = std::move(*pkg);
                    if (!ValidGitPackageName(spec.m_Package))
                    {
                        return PackageError("PKG0001", "[dependencies] " + alias +
                                                           " package must be a valid package name (1..256 bytes "
                                                           "of [A-Za-z0-9_-], no '..' or leading '-')");
                    }
                }
                GitResolvedChoice chosen;
                if (gitResolver)
                {
                    auto resolved = (*gitResolver)(package.m_Name, alias, spec);
                    if (!resolved)
                    {
                        return std::unexpected(resolved.error());
                    }
                    if (!*resolved)
                    {
                        return package; // caller signalled stale lock
                    }
                    chosen = std::move(**resolved);
                }
                else
                {
                    if (!spec.m_Rev.empty())
                    {
                        auto r = TryGitResolveShortRev(spec.m_Url, spec.m_Rev, gitFetch);
                        if (!r)
                        {
                            return std::unexpected(r.error());
                        }
                        chosen.m_Rev = std::move(*r);
                    }
                    else if (!spec.m_Tag.empty())
                    {
                        auto r = TryGitResolveTag(spec.m_Url, spec.m_Tag, gitFetch);
                        if (!r)
                        {
                            return std::unexpected(r.error());
                        }
                        chosen.m_Rev = std::move(*r);
                        chosen.m_ResolvedTag = spec.m_Tag;
                    }
                    else if (!spec.m_Branch.empty())
                    {
                        auto r = TryGitResolveBranch(spec.m_Url, spec.m_Branch, gitFetch);
                        if (!r)
                        {
                            return std::unexpected(r.error());
                        }
                        chosen.m_Rev = std::move(*r);
                    }
                    else
                    {
                        const auto k_Tags = TryGitListTags(spec.m_Url, gitFetch);
                        if (!k_Tags)
                        {
                            return std::unexpected(k_Tags.error());
                        }
                        const auto k_Picked = SelectSemverTag(*k_Tags, {spec.m_Version}, spec.m_Package, spec.m_Subdir);
                        if (!k_Picked)
                        {
                            return PackageError("PKG0002", "no tag in " + spec.m_Url +
                                                               " matches version requirement "
                                                               "'" +
                                                               spec.m_Version + "'");
                        }
                        chosen.m_Rev = k_Picked->m_Rev;
                        chosen.m_ResolvedTag = k_Picked->m_Tag;
                    }
                }
                const auto k_CheckoutRes = TryGitCheckout(spec.m_Url, chosen.m_Rev, gitFetch);
                if (!k_CheckoutRes)
                {
                    return std::unexpected(k_CheckoutRes.error());
                }
                const Fs::path& checkout = *k_CheckoutRes;
                Fs::path selected;
                std::string actualSubdir;
                if (chosen.m_HasSubdir)
                {
                    if (chosen.m_Subdir.empty())
                    {
                        selected = checkout;
                    }
                    else
                    {
                        auto contained = ContainedPath(checkout, chosen.m_Subdir);
                        if (!contained)
                        {
                            return std::unexpected(contained.error());
                        }
                        selected = std::move(*contained);
                    }
                    actualSubdir = chosen.m_Subdir;
                }
                else if (!spec.m_Subdir.empty())
                {
                    auto contained = ContainedPath(checkout, spec.m_Subdir);
                    if (!contained)
                    {
                        return std::unexpected(contained.error());
                    }
                    selected = std::move(*contained);
                    std::error_code dirErr;
                    if (!Fs::is_directory(selected, dirErr))
                    {
                        return PackageError("PKG0002", "git dependency subdir '" + spec.m_Subdir +
                                                           "' does not exist in " + spec.m_Url);
                    }
                    actualSubdir = spec.m_Subdir;
                }
                else if (!spec.m_Package.empty())
                {
                    auto located = LocateGitPackage(checkout, spec.m_Package, spec.m_Url);
                    if (!located)
                    {
                        return std::unexpected(located.error());
                    }
                    selected = std::move(*located);
                    actualSubdir = selected == checkout ? std::string{} : PortablePath(selected, checkout);
                }
                else
                {
                    selected = checkout;
                }
                dependency = Dependency{selected,      selected,       spec.m_Version,      spec.m_Url,
                                        chosen.m_Rev,  actualSubdir,   spec.m_Rev,          spec.m_Tag,
                                        spec.m_Branch, spec.m_Package, chosen.m_ResolvedTag};
                dependency.m_IsGitSource = true;
                if (!spec.m_Rev.empty() && ValidGitRev(spec.m_Rev) && spec.m_Subdir.empty() && spec.m_Package.empty())
                {
                    locked = toml::table{{"git", spec.m_Url}, {"rev", spec.m_Rev}, {"version", ""}};
                }
                else
                {
                    locked = toml::table{{"git", spec.m_Url}};
                    if (!spec.m_Rev.empty())
                    {
                        locked.insert("rev", spec.m_Rev);
                    }
                    if (!spec.m_Tag.empty())
                    {
                        locked.insert("tag", spec.m_Tag);
                    }
                    if (!spec.m_Branch.empty())
                    {
                        locked.insert("branch", spec.m_Branch);
                    }
                    if (!spec.m_Version.empty())
                    {
                        locked.insert("version", spec.m_Version);
                    }
                    if (!spec.m_Subdir.empty())
                    {
                        locked.insert("subdir", spec.m_Subdir);
                    }
                    if (!spec.m_Package.empty())
                    {
                        locked.insert("package", spec.m_Package);
                    }
                }
            }
            else if (!k_IsPath)
            {
                // G0.2: registry dependency (`alias = "^1.0"` or `{ version = ...,
                // registry = ..., package = ... }`).
                std::string reqVersion;
                std::string rawRegistry;
                std::string regPkgName = alias;
                if (shorthand)
                {
                    reqVersion = shorthand->get();
                }
                else
                {
                    for (const char* gitOnly : {"rev", "tag", "branch", "subdir"})
                    {
                        if (requirement->contains(gitOnly))
                        {
                            return PackageError("PKG0001", std::string("[dependencies] ") + alias + " " + gitOnly +
                                                               " needs a git source");
                        }
                    }
                    auto ver = RequireString(*requirement, "version");
                    if (!ver)
                    {
                        return std::unexpected(ver.error());
                    }
                    reqVersion = std::move(*ver);
                    if (requirement->contains("registry"))
                    {
                        auto reg = RequireString(*requirement, "registry");
                        if (!reg)
                        {
                            return std::unexpected(reg.error());
                        }
                        rawRegistry = std::move(*reg);
                    }
                    if (requirement->contains("package"))
                    {
                        auto pkg = RequireString(*requirement, "package");
                        if (!pkg)
                        {
                            return std::unexpected(pkg.error());
                        }
                        regPkgName = std::move(*pkg);
                    }
                }
                if (!ValidSemverReq(reqVersion))
                {
                    return PackageError("PKG0001", "[dependencies] " + alias +
                                                       " version must be a valid semver "
                                                       "requirement");
                }
                if (!ValidRegistryPackageName(regPkgName))
                {
                    return PackageError("PKG0001", "[dependencies] " + alias +
                                                       " package must be a valid registry package "
                                                       "name");
                }
                const auto k_RegCfgRes = [&]() -> std::expected<const RegistryConfig*, Error>
                {
                    if (const auto k_It = regCfgCache.find(rawRegistry); k_It != regCfgCache.end())
                    {
                        return &k_It->second;
                    }
                    auto resolved =
                        TryResolveRegistryConfig(workspace, rawRegistry, gitFetch == GitFetch::Offline, false);
                    if (!resolved)
                    {
                        return std::unexpected(resolved.error());
                    }
                    return &regCfgCache.emplace(rawRegistry, std::move(*resolved)).first->second;
                }();
                if (!k_RegCfgRes)
                {
                    return std::unexpected(k_RegCfgRes.error());
                }
                const RegistryConfig& regCfg = **k_RegCfgRes;
                const RegistryDepSpec k_Spec{regCfg.m_CanonicalUrl, regPkgName, reqVersion};
                RegistryResolvedChoice chosen;
                if (registryResolver)
                {
                    auto resolved = (*registryResolver)(package.m_Name, alias, k_Spec);
                    if (!resolved)
                    {
                        return std::unexpected(resolved.error());
                    }
                    if (!*resolved)
                    {
                        return package; // caller signalled stale / restart
                    }
                    chosen = std::move(**resolved);
                }
                else
                {
                    const auto k_IdxKey = std::pair{regCfg.m_CanonicalUrl, regPkgName};
                    auto idxIt = regIndexCache.find(k_IdxKey);
                    if (idxIt == regIndexCache.end())
                    {
                        auto fetched = TryFetchSparseIndex(regCfg, regPkgName, gitFetch != GitFetch::Allowed);
                        if (!fetched)
                        {
                            return std::unexpected(fetched.error());
                        }
                        idxIt = regIndexCache.emplace(k_IdxKey, std::move(*fetched)).first;
                    }
                    const auto& versions = idxIt->second;
                    const RegistryIndexVersion* best = nullptr;
                    std::optional<SemVer> bestSv;
                    for (const auto& v : versions)
                    {
                        if (v.m_Yanked)
                        {
                            continue;
                        }
                        const auto k_Sv = ParseSemver(v.m_Vers);
                        if (k_Sv && SemverReqMatches(*k_Sv, reqVersion) && (!bestSv || *k_Sv > *bestSv))
                        {
                            best = &v;
                            bestSv = *k_Sv;
                        }
                    }
                    if (!best)
                    {
                        std::string msg = "no non-yanked version of registry package '";
                        msg += regPkgName;
                        msg += "' matches '";
                        msg += reqVersion;
                        msg += '\'';
                        return PackageError("PKG0002", msg);
                    }
                    chosen = {best->m_Vers, best->m_Cksum, best->m_TreeBlake3, regCfg};
                }
                const auto k_CheckoutRes = TryRegistryCheckout(chosen.m_Cfg, regPkgName, chosen.m_Version,
                                                               chosen.m_ArchiveSha256, chosen.m_TreeBlake3, gitFetch);
                if (!k_CheckoutRes)
                {
                    return std::unexpected(k_CheckoutRes.error());
                }
                const Fs::path& checkout = *k_CheckoutRes;
                dependency = Dependency{checkout, checkout, reqVersion};
                dependency.m_Registry = chosen.m_Cfg.m_CanonicalUrl;
                dependency.m_RegistryPackage = regPkgName;
                dependency.m_ArchiveSha256 = chosen.m_ArchiveSha256;
                dependency.m_IsRegistrySource = true;
                locked = toml::table{
                    {"registry", chosen.m_Cfg.m_CanonicalUrl}, {"package", regPkgName}, {"version", reqVersion}};
            }
            else
            {
                for (const char* gitOnly : {"rev", "tag", "branch", "subdir", "package"})
                {
                    if (requirement->contains(gitOnly))
                    {
                        return PackageError("PKG0001", std::string("[dependencies] ") + alias + " " + gitOnly +
                                                           " needs a git source");
                    }
                }
                auto version = (*requirement)["version"].value_or(std::string{});
                auto path = RequireString(*requirement, "path");
                if (!path)
                {
                    return std::unexpected(path.error());
                }
                Fs::path selected;
                Fs::path logicalSelected;
                const auto k_Here = FindGitLocation(root);
                if (k_Here)
                {
                    // A fetched package's path dependencies stay inside its checkout, at
                    // any depth: a package nested in the checkout (checkout/sub) is held
                    // to the checkout root, not to its own directory (which would break
                    // sibling packages) and not to nothing (which would let it climb
                    // out).
                    if (Fs::path(*path).is_absolute())
                    {
                        return PackageError("PKG0001", "package source paths must be relative: " + *path);
                    }
                    auto contained =
                        ContainedPath(k_Here->m_Checkout, (Fs::path(k_Here->m_Subdir) / *path).generic_string());
                    if (!contained)
                    {
                        return std::unexpected(contained.error());
                    }
                    selected = std::move(*contained);
                    logicalSelected = selected;
                }
                std::error_code selectedError;
                if (selected.empty())
                {
                    const Fs::path k_Given(*path);
                    if (k_Given.is_absolute() || k_Given.has_root_name() || k_Given.has_root_directory())
                    {
                        selected = Fs::weakly_canonical(k_Given, selectedError);
                        logicalSelected = selected;
                    }
                    else
                    {
                        logicalSelected = NormalizeLogical(package.m_LogicalRoot / k_Given);
                        selected = Fs::weakly_canonical(logicalSelected, selectedError);
                        if (logicalSelected.lexically_relative(package.m_LogicalRoot).empty())
                        {
                            logicalSelected = selected;
                        }
                    }
                }
                if (selectedError || !Fs::is_directory(selected, selectedError))
                {
                    return PackageError("PKG0002", "local dependency is unavailable: " +
                                                       (selectedError ? *path : selected.string()));
                }
                dependency = Dependency{selected, logicalSelected, version};
                // A target inside a fetched checkout is identified by the checkout,
                // never by where the cache happens to sit on this machine.
                if (const auto k_Target = FindGitLocation(selected))
                {
                    dependency.m_Git = k_Target->m_Source->m_Url;
                    dependency.m_Rev = k_Target->m_Source->m_Rev;
                    dependency.m_Subdir = k_Target->m_Subdir;
                }
                const std::string k_LockedDepPath =
                    k_Here ? PortablePath(selected, root) : PortablePath(logicalSelected, package.m_LogicalRoot);
                locked = toml::table{{"path", k_LockedDepPath}, {"version", version}};
            }
            // H5.3a slice 2: `features = [..]` / `default_features = false` request
            // features of the dependency (untrusted: bounded count, names by
            // spelling, never echoed; whether the dependency declares them is checked
            // at resolution). Only a requirement that sets them adds them to the
            // declaration digest.
            if (requirement && requirement->contains("features"))
            {
                const auto* list = (*requirement)["features"].as_array();
                if (!list || list->size() > Agni::k_MaxBuildFeatures)
                {
                    return PackageError("PKG0001", "[dependencies] " + alias +
                                                       " features must be an array of at most " +
                                                       std::to_string(Agni::k_MaxBuildFeatures) + " names");
                }
                toml::array names;
                for (const auto& item : *list)
                {
                    const auto* name = item.as_string();
                    if (!name || !Agni::ValidBuildName(name->get()))
                    {
                        return PackageError("PKG0001", "[dependencies] " + alias +
                                                           " features name features of that package "
                                                           "(lowercase ASCII letters, digits, '_' or '-', at "
                                                           "most 64 bytes)");
                    }
                    dependency.m_Features.push_back(name->get());
                    names.push_back(name->get());
                }
                locked.insert("features", std::move(names));
            }
            if (requirement && requirement->contains("default_features"))
            {
                const auto k_Flag = (*requirement)["default_features"].value<bool>();
                if (!k_Flag)
                {
                    return PackageError("PKG0001", "[dependencies] " + alias + " default_features is a boolean");
                }
                dependency.m_DefaultFeatures = *k_Flag;
                locked.insert("default_features", *k_Flag);
            }
            if (requirement && requirement->contains("shared"))
            {
                const auto k_Flag = (*requirement)["shared"].value<bool>();
                if (!k_Flag)
                {
                    return PackageError("PKG0001", "[dependencies] " + alias + " shared is a boolean");
                }
                dependency.m_Shared = k_Flag;
            }
            package.m_Requirements.emplace(alias, std::move(dependency));
            requirements.insert(alias, std::move(locked));
        }
    }
    // H5.3a slice 2: a `dep/feature` entry names a declared dependency key.
    const auto k_DependencyKeys = [&](const std::vector<std::string>& entries) -> std::expected<void, Error>
    {
        for (const auto& entry : entries)
        {
            if (const auto k_Slash = entry.find('/');
                k_Slash != std::string::npos && !package.m_Requirements.contains(entry.substr(0, k_Slash)))
            {
                return PackageError("PKG0001", "a [features] entry names a dependency [dependencies] does not "
                                               "declare");
            }
        }
        return {};
    };
    if (auto ok = k_DependencyKeys(package.m_DefaultFeatures); !ok)
    {
        return std::unexpected(ok.error());
    }
    for (const auto& [k_Unused, k_Entries] : package.m_Features)
    {
        (void)k_Unused;
        if (auto ok = k_DependencyKeys(k_Entries); !ok)
        {
            return std::unexpected(ok.error());
        }
    }
    if (!package.m_Features.empty() || !package.m_DefaultFeatures.empty())
    {
        toml::table features;
        const auto k_List = [](const std::vector<std::string>& names)
        {
            toml::array array;
            for (const auto& name : names)
            {
                array.push_back(name);
            }
            return array;
        };
        features.insert("default", k_List(package.m_DefaultFeatures));
        for (const auto& [k_Name, k_Entries] : package.m_Features)
        {
            features.insert(k_Name, k_List(k_Entries));
        }
        resolution.insert("features", std::move(features));
    }
    resolution.insert("dependencies", std::move(requirements));
    // R6a.8: only a package that names libraries changes its lock digest.
    // CI.2: and only a package that names library-dirs (keys absent otherwise,
    // digests kept).
    if (!package.m_Libraries.empty() || !package.m_LibraryDirs.empty())
    {
        toml::table targets;
        const auto k_Add = [&](const std::map<std::string, std::vector<std::string>>& byTarget, const char* key)
        {
            for (const auto& [k_Name, k_Entries] : byTarget)
            {
                toml::array list;
                for (const auto& entry : k_Entries)
                {
                    list.push_back(entry);
                }
                if (!targets.contains(k_Name))
                {
                    targets.insert(k_Name, toml::table{});
                }
                targets[k_Name].as_table()->insert(key, std::move(list));
            }
        };
        k_Add(package.m_Libraries, "libraries");
        k_Add(package.m_LibraryDirs, "library-dirs");
        resolution.insert("target", std::move(targets));
    }
    if (package.m_CInterop.m_Present)
    {
        const auto k_CfgTable = [](const CInteropConfig& cfg)
        {
            toml::table t;
            const auto k_Arr = [&](const std::vector<std::string>& vals, const char* key)
            {
                if (!vals.empty())
                {
                    toml::array a;
                    for (const auto& s : vals)
                    {
                        a.push_back(s);
                    }
                    t.insert(key, std::move(a));
                }
            };
            k_Arr(cfg.m_IncludeDirs, "include_dirs");
            k_Arr(cfg.m_SystemIncludes, "system_includes");
            k_Arr(cfg.m_Defines, "defines");
            k_Arr(cfg.m_Libs, "libs");
            k_Arr(cfg.m_LibraryDirs, "library_dirs");
            k_Arr(cfg.m_PkgConfig, "pkg_config");
            if (!cfg.m_Headers.empty())
            {
                toml::table h;
                for (const auto& [k_Ak, k_Hv] : cfg.m_Headers)
                {
                    h.insert(k_Ak, k_Hv);
                }
                t.insert("headers", std::move(h));
            }
            if (!cfg.m_Header.empty())
            {
                t.insert("header", cfg.m_Header);
            }
            if (!cfg.m_Module.empty())
            {
                t.insert("module", cfg.m_Module);
            }
            if (!cfg.m_Overlay.empty())
            {
                t.insert("overlay", cfg.m_Overlay);
            }
            if (cfg.m_ClangBuiltins.has_value())
            {
                t.insert("clang_builtins", *cfg.m_ClangBuiltins);
            }
            if (!cfg.m_StripPrefix.empty())
            {
                t.insert("strip_prefix", cfg.m_StripPrefix);
            }
            if (!cfg.m_DylibTable.empty())
            {
                t.insert("dylib_table", cfg.m_DylibTable);
            }
            return t;
        };
        toml::table ci = k_CfgTable(package.m_CInterop.m_Base);
        if (!package.m_CInterop.m_Targets.empty())
        {
            toml::table targets;
            for (const auto& [k_Tk, k_Tv] : package.m_CInterop.m_Targets)
            {
                targets.insert(k_Tk, k_CfgTable(k_Tv));
            }
            ci.insert("target", std::move(targets));
        }
        for (const auto& [k_Nk, k_Nv] : package.m_CInterop.m_Named)
        {
            toml::table sub = k_CfgTable(k_Nv);
            if (const auto k_Nt = package.m_CInterop.m_NamedTargets.find(k_Nk);
                k_Nt != package.m_CInterop.m_NamedTargets.end())
            {
                toml::table targets;
                for (const auto& [k_Tk, k_Tv] : k_Nt->second)
                {
                    targets.insert(k_Tk, k_CfgTable(k_Tv));
                }
                sub.insert("target", std::move(targets));
            }
            ci.insert(k_Nk, std::move(sub));
        }
        resolution.insert("c-interop", std::move(ci));
    }
    // Persisted in agni.lock: keep the legacy spelling so existing locks stay
    // valid.
    package.m_Declaration = LockFingerprint(FormatDocument(resolution));
    // RF2.c PK.1: a git package's identity is its (url, rev) plus, for a package
    // nested in the checkout, its path inside it; never the cache location.
    if (const auto k_At = FindGitLocation(root))
    {
        package.m_Git = k_At->m_Source->m_Url;
        package.m_Rev = k_At->m_Source->m_Rev;
        package.m_Checksum = k_At->m_Source->m_Checksum;
        package.m_Subdir = k_At->m_Subdir;
        package.m_Id =
            "p_" + LockFingerprint(package.m_Name + '\n' + package.m_Version + '\n' + "git+" + package.m_Git + '#' +
                                   package.m_Rev + (package.m_Subdir.empty() ? "" : "/" + package.m_Subdir));
        return package;
    }
    if (const auto k_Reg = FindRegistryOrigin(root))
    {
        package.m_Registry = k_Reg->m_Registry;
        package.m_ArchiveSha256 = k_Reg->m_ArchiveSha256;
        package.m_Checksum = k_Reg->m_Checksum;
        package.m_Id = "p_" + LockFingerprint(package.m_Name + '\n' + package.m_Version + '\n' + "registry+" +
                                              package.m_Registry + '#' + package.m_ArchiveSha256);
        return package;
    }
    package.m_Id = "p_" + LockFingerprint(package.m_Name + '\n' + package.m_Version + '\n' +
                                          PortablePath(package.m_LogicalRoot, k_WsLogical));
    return package;
}

} // namespace Agni::Project::Internal

namespace Agni::Project
{

auto TryManifestPackageName(const Fs::path& root) -> std::expected<std::string, Error>
{
    const auto k_Data = Internal::ReadDocument(Internal::RequiredManifestIn(root));
    if (!k_Data)
    {
        return std::unexpected(k_Data.error());
    }
    const auto* declaration = (*k_Data)["package"].as_table();
    if (!declaration)
    {
        return Internal::PackageError("PKG0001", "manifest requires [package]");
    }
    auto name = Internal::RequireString(*declaration, "name");
    if (!name)
    {
        return std::unexpected(name.error());
    }
    if (auto ok = Internal::CheckPackageName(*name); !ok)
    {
        return std::unexpected(ok.error());
    }
    return name;
}

auto TryConfiguredBuildDir(const Fs::path& root) -> std::expected<std::optional<Fs::path>, Error>
{
    std::error_code ec;
    const auto k_CanonicalRoot = Fs::canonical(root, ec);
    if (ec)
    {
        return Internal::PackageError("PKG0002", "cannot resolve directory: " + root.string());
    }
    const auto k_Manifest = Internal::ManifestIn(k_CanonicalRoot);
    if (!k_Manifest)
    {
        return std::optional<Fs::path>{std::nullopt};
    }
    const auto k_Data = Internal::ReadDocument(*k_Manifest);
    if (!k_Data)
    {
        return std::unexpected(k_Data.error());
    }
    Package package;
    if (auto ok = Internal::ParseBuildTable(*k_Data, k_CanonicalRoot, package); !ok)
    {
        return std::unexpected(ok.error());
    }
    if (package.m_BuildDirPath.empty())
    {
        return std::optional<Fs::path>{std::nullopt};
    }
    return std::optional<Fs::path>{package.m_BuildDirPath};
}

} // namespace Agni::Project
