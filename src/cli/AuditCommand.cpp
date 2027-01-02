#include "cli/AuditCommand.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Target.hpp"
#include "NativeTools.hpp"
#include "doc/Model.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "modules/Load.hpp"
#include "modules/SourcePlan.hpp"
#include "modules/SourceProvider.hpp"
#include "package/PackageGraph.hpp"
#include "package/SourceWalk.hpp"
#include "platform/Files.hpp"
#include "protocol/Json.hpp"
#include "query/ProjectQuery.hpp"
#include "query/QueryTypes.hpp"
#include "sema/CheckProgram.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "support/Fingerprint.hpp"
#include "syntax/Parser.hpp"

namespace Agni::Cli
{
namespace
{

namespace Fs = std::filesystem;

constexpr std::string_view k_AuditSchemaVersion = "1.0";
constexpr size_t k_MaxReportedCycles = 256;

struct NullSourceProvider final : SourceProvider
{
    [[nodiscard]]
    auto Text(const Fs::path& /*path*/) const -> const std::string* override
    {
        return nullptr;
    }
};

enum class AuditFormat : uint8_t
{
    Text = 0,
    Json = 1,
};

struct AuditArgs
{
    bool m_Help = false;
    bool m_Orphans = false;
    bool m_Release = false;
    bool m_Locked = false;
    bool m_Offline = false;
    bool m_AllFeatures = false;
    bool m_NoDefaultFeatures = false;
    AuditFormat m_Format = AuditFormat::Text;
    std::optional<std::string> m_ManifestPath;
    std::optional<std::string> m_Target;
    std::optional<std::string> m_Profile;
    std::optional<std::string> m_Language;
    std::vector<std::string> m_Features;
};

struct UnreachableEntry
{
    std::string m_Kind; // "fn" | "module"
    std::string m_Module;
    std::string m_Symbol;
    std::string m_File;
    size_t m_Line = 1;
    std::string m_Reason;
};

struct FieldAnomaly
{
    std::string m_Struct;
    std::string m_Field;
    std::string m_Kind; // "write_only" | "read_only" | "unused"
    std::string m_File;
    size_t m_Line = 1;
    size_t m_Reads = 0;
    size_t m_Writes = 0;
};

struct UnusedDepEntry
{
    std::string m_Package;
    std::string m_Dependency;
    std::string m_Manifest;
};

struct CircularImportEntry
{
    std::vector<std::string> m_Cycle;
};

struct FieldKey
{
    std::string m_Struct;
    std::string m_Field;

    auto operator==(const FieldKey& other) const -> bool = default;
    auto operator<(const FieldKey& other) const -> bool
    {
        if (m_Struct != other.m_Struct)
        {
            return m_Struct < other.m_Struct;
        }
        return m_Field < other.m_Field;
    }
};

struct FieldStats
{
    std::string m_Struct;
    std::string m_Field;
    std::string m_File;
    size_t m_Line = 1;
    size_t m_Reads = 0;
    size_t m_Writes = 0;
};

struct ModuleInfo
{
    std::string m_Name;        // dotted internal module name
    std::string m_DisplayName; // `::` display spelling
    std::string m_RelFile;
    Fs::path m_CanonicalPath;
    std::string m_PackageId;
    bool m_IsEntry = false;
    std::vector<std::pair<std::string, bool>> m_RawImports; // (dotted import path, is_pub_reexport)
    std::set<std::string> m_LocalEdges;                     // target dotted module names in same pkg
    std::set<std::string> m_PubReexportEdges;               // `pub import` edges in same pkg
};

struct FnRecord
{
    std::string m_Key;
    std::string m_LinkName;
    std::string m_Module;
    std::string m_DisplayModule;
    std::string m_Name;
    std::string m_Owner;
    std::string m_DisplaySymbol;
    std::string m_File;
    size_t m_Line = 1;
    bool m_IsPublic = false;
    bool m_IsEntryRoot = false;
    bool m_EligibleForUnreachableReport = false;
    bool m_IsPackageLib = false;
    bool m_InEntryModule = false;
    std::set<std::string> m_CalleeKeys;
};

struct AuditedPackage
{
    std::string m_PackageId;
    std::string m_Name;
    std::string m_ManifestRelPath;
    Fs::path m_Root;
    Fs::path m_SourceRoot;
    Fs::path m_Entry;
    bool m_IsLib = false;
    bool m_HasMain = false;
    std::string m_EntryModuleName;
    LanguageMode m_LanguageMode = k_DefaultLanguageMode;
    std::vector<std::string> m_ProfileChain;
    std::set<std::string> m_DeclaredDeps;
    std::vector<Fs::path> m_SourceFiles;
    std::map<std::string, std::string> m_ModuleToFile; // dotted module name -> canonical path string
    std::map<std::string, ModuleInfo> m_Modules;       // dotted module name -> ModuleInfo
    std::optional<Project::Graph> m_Graph;
    std::map<std::string, std::vector<std::string>> m_FeatureSets;
};

struct AuditState
{
    std::set<std::string> m_AuditedCanonicalFiles;
    std::set<std::string> m_VisitedDeclKeys;
    std::map<FieldKey, FieldStats> m_FieldStats;
    std::map<std::string, std::vector<std::string>> m_StructFieldOrder; // struct -> field names
    std::map<std::string, FnRecord> m_Functions;
    std::unordered_map<std::string, std::string> m_LinkToFnKey;
    std::unordered_map<std::string, std::vector<std::string>> m_ModNameToFnKeys;
    std::unordered_map<std::string, std::vector<std::string>> m_SimpleNameToFnKeys;
    std::unordered_map<std::string, std::vector<std::string>> m_OwnerMethodToFnKeys;
};

struct PendingCallRef
{
    std::string m_CallerKey;
    std::string m_CallerModule;
    std::string m_LinkName;
    std::string m_CalleeName;
    std::string m_OwnerType;
    bool m_IsMethod = false;
};

auto NormalizeSlash(std::string path) -> std::string
{
    std::replace(path.begin(), path.end(), '\\', '/');
    return path;
}

auto CanonicalPathString(const Fs::path& p) -> std::string
{
    std::error_code ec;
    const Fs::path k_Canon = Fs::weakly_canonical(p, ec);
    return NormalizeSlash((ec ? p : k_Canon).generic_string());
}

auto RelativePosix(const Fs::path& targetPath, const Fs::path& baseDir) -> std::string
{
    if (baseDir.empty())
    {
        return NormalizeSlash(targetPath.generic_string());
    }
    std::error_code ec;
    const Fs::path k_Base = Fs::weakly_canonical(baseDir, ec);
    if (ec)
    {
        return NormalizeSlash(targetPath.generic_string());
    }
    ec.clear();
    const Fs::path k_Target = Fs::weakly_canonical(targetPath, ec);
    if (ec)
    {
        return NormalizeSlash(targetPath.generic_string());
    }
    std::error_code relEc;
    const Fs::path k_Rel = Fs::relative(k_Target, k_Base, relEc);
    if (!relEc && !k_Rel.empty())
    {
        return NormalizeSlash(k_Rel.generic_string());
    }
    return NormalizeSlash(targetPath.filename().generic_string());
}

auto DeriveModuleNameFromPath(const Fs::path& filePath, const Fs::path& sourceRoot) -> std::string
{
    std::string rel = RelativePosix(filePath, sourceRoot);
    if (rel.ends_with(".agni"))
    {
        rel.resize(rel.size() - 5);
    }
    std::replace(rel.begin(), rel.end(), '/', '.');
    if (rel.ends_with(".mod"))
    {
        rel.resize(rel.size() - 4);
    }
    if (rel.empty())
    {
        return filePath.stem().generic_string();
    }
    return rel;
}

auto FirstPathSegment(std::string_view dottedPath) -> std::string_view
{
    const size_t k_Dot = dottedPath.find('.');
    return k_Dot == std::string_view::npos ? dottedPath : dottedPath.substr(0, k_Dot);
}

auto ParentDottedPath(std::string_view dottedPath) -> std::string_view
{
    const size_t k_Dot = dottedPath.rfind('.');
    return k_Dot == std::string_view::npos ? std::string_view{} : dottedPath.substr(0, k_Dot);
}

auto MatchesFlag(std::string_view arg, std::string_view flag) -> bool
{
    return arg == flag || (arg.starts_with(flag) && arg.size() > flag.size() && arg[flag.size()] == '=');
}

auto ReadFlagValue(int argc, char* const* argv, int& index, std::string_view flag, std::optional<std::string>& out,
                   std::string& errorMessage) -> bool
{
    const std::string_view k_Arg(argv[index]);
    std::string_view value;
    if (k_Arg == flag)
    {
        if (index + 1 >= argc || argv[index + 1] == nullptr)
        {
            errorMessage = "missing value for " + std::string(flag);
            return false;
        }
        value = std::string_view(argv[++index]);
    }
    else if (k_Arg.starts_with(flag) && k_Arg.size() > flag.size() && k_Arg[flag.size()] == '=')
    {
        value = k_Arg.substr(flag.size() + 1);
    }
    else
    {
        return false;
    }
    if (out.has_value())
    {
        errorMessage = "duplicate flag " + std::string(flag);
        return false;
    }
    out = std::string(value);
    return true;
}

auto ReadRepeatableFlagValue(int argc, char* const* argv, int& index, std::string_view flag, std::string& out,
                             std::string& errorMessage) -> bool
{
    const std::string_view k_Arg(argv[index]);
    if (k_Arg == flag)
    {
        if (index + 1 >= argc || argv[index + 1] == nullptr)
        {
            errorMessage = "missing value for " + std::string(flag);
            return false;
        }
        out = std::string(argv[++index]);
        return true;
    }
    if (k_Arg.starts_with(flag) && k_Arg.size() > flag.size() && k_Arg[flag.size()] == '=')
    {
        out = std::string(k_Arg.substr(flag.size() + 1));
        return true;
    }
    return false;
}

auto AppendFeatureList(std::string_view rawList, std::vector<std::string>& out, std::string& errorMessage) -> bool
{
    if (rawList.empty())
    {
        errorMessage = "invalid --features value (must be non-empty)";
        return false;
    }
    size_t pos = 0;
    while (pos <= rawList.size())
    {
        const size_t k_Comma = rawList.find(',', pos);
        const size_t k_End = k_Comma == std::string_view::npos ? rawList.size() : k_Comma;
        std::string_view item = rawList.substr(pos, k_End - pos);
        while (!item.empty() && (item.front() == ' ' || item.front() == '\t'))
        {
            item.remove_prefix(1);
        }
        while (!item.empty() && (item.back() == ' ' || item.back() == '\t'))
        {
            item.remove_suffix(1);
        }
        if (item.empty())
        {
            errorMessage = "invalid --features value (empty feature name)";
            return false;
        }
        const std::string k_Feat(item);
        if (std::find(out.begin(), out.end(), k_Feat) == out.end())
        {
            out.push_back(k_Feat);
        }
        if (k_Comma == std::string_view::npos)
        {
            break;
        }
        pos = k_Comma + 1;
    }
    return true;
}

void PrintAuditUsage()
{
    std::cout << "usage: agni audit [--orphans] [--format text|json] [--json] [--manifest-path PATH]\n"
              << "                  [--target T] [--profile P] [--release] [--features F1,F2]\n"
              << "                  [--all-features] [--no-default-features] [--locked] [--offline]\n"
              << "                  [--language 2026|legacy]\n";
}

auto ParseAuditArgs(int argc, char* const* argv, AuditArgs& args, std::string& errorMessage) -> bool
{
    std::optional<std::string> formatStr;
    for (int i = 2; i < argc; ++i)
    {
        if (argv[i] == nullptr)
        {
            continue;
        }
        const std::string_view k_Arg(argv[i]);
        if (k_Arg == "--help" || k_Arg == "-h")
        {
            args.m_Help = true;
            return true;
        }
        if (k_Arg == "--orphans")
        {
            args.m_Orphans = true;
        }
        else if (k_Arg == "--json")
        {
            args.m_Format = AuditFormat::Json;
        }
        else if (k_Arg == "--release")
        {
            args.m_Release = true;
        }
        else if (k_Arg == "--locked")
        {
            args.m_Locked = true;
        }
        else if (k_Arg == "--offline")
        {
            args.m_Offline = true;
        }
        else if (k_Arg == "--all-features")
        {
            args.m_AllFeatures = true;
        }
        else if (k_Arg == "--no-default-features")
        {
            args.m_NoDefaultFeatures = true;
        }
        else if (MatchesFlag(k_Arg, "--format"))
        {
            if (!ReadFlagValue(argc, argv, i, "--format", formatStr, errorMessage))
            {
                return false;
            }
        }
        else if (MatchesFlag(k_Arg, "--manifest-path"))
        {
            if (!ReadFlagValue(argc, argv, i, "--manifest-path", args.m_ManifestPath, errorMessage))
            {
                return false;
            }
        }
        else if (MatchesFlag(k_Arg, "--target"))
        {
            if (!ReadFlagValue(argc, argv, i, "--target", args.m_Target, errorMessage))
            {
                return false;
            }
        }
        else if (MatchesFlag(k_Arg, "--profile"))
        {
            if (!ReadFlagValue(argc, argv, i, "--profile", args.m_Profile, errorMessage))
            {
                return false;
            }
        }
        else if (MatchesFlag(k_Arg, "--language"))
        {
            if (!ReadFlagValue(argc, argv, i, "--language", args.m_Language, errorMessage))
            {
                return false;
            }
        }
        else if (MatchesFlag(k_Arg, "--features"))
        {
            std::string raw;
            if (!ReadRepeatableFlagValue(argc, argv, i, "--features", raw, errorMessage))
            {
                return false;
            }
            if (!AppendFeatureList(raw, args.m_Features, errorMessage))
            {
                return false;
            }
        }
        else if (k_Arg.starts_with('-'))
        {
            errorMessage = "unknown flag '" + std::string(k_Arg) + "'";
            return false;
        }
        else
        {
            errorMessage = "unexpected positional argument '" + std::string(k_Arg) + "'";
            return false;
        }
    }

    if (formatStr.has_value())
    {
        if (*formatStr == "json")
        {
            args.m_Format = AuditFormat::Json;
        }
        else if (*formatStr == "text")
        {
            args.m_Format = AuditFormat::Text;
        }
        else
        {
            errorMessage = "invalid --format value (expected text or json)";
            return false;
        }
    }

    if (args.m_Language.has_value() && *args.m_Language != "2026" && *args.m_Language != "legacy")
    {
        errorMessage = "invalid --language value (expected 2026 or legacy)";
        return false;
    }

    if (args.m_Release && args.m_Profile.has_value() && *args.m_Profile != "release")
    {
        errorMessage = "--release cannot be combined with --profile '" + *args.m_Profile + "'";
        return false;
    }

    if (args.m_ManifestPath.has_value() && args.m_ManifestPath->empty())
    {
        errorMessage = "invalid --manifest-path value (must be non-empty)";
        return false;
    }

    return true;
}

auto CollectDeclaredFeatures(const Project::Package& pkg) -> std::vector<std::string>
{
    std::set<std::string> names;
    for (const auto& [k_Name, k_Targets] : pkg.m_Features)
    {
        (void)k_Targets;
        names.insert(k_Name);
    }
    for (const auto& name : pkg.m_DefaultFeatures)
    {
        names.insert(name);
    }
    return {names.begin(), names.end()};
}

auto BuildSourcePlan(const Project::Graph& graph, const std::string& entryId,
                     const std::map<std::string, std::vector<std::string>>& featureSets,
                     const std::vector<std::string>& profileChain, SourcePlan& plan) -> void
{
    plan.m_EntryPackage = entryId;
    plan.m_Profiles = profileChain;
    plan.m_Packages.clear();

    std::set<std::string> reached;
    std::vector<std::string> work = {entryId};
    while (!work.empty())
    {
        const std::string k_Cur = std::move(work.back());
        work.pop_back();
        if (!reached.insert(k_Cur).second)
        {
            continue;
        }
        const auto k_It = graph.m_Packages.find(k_Cur);
        if (k_It == graph.m_Packages.end())
        {
            continue;
        }
        for (const auto& [k_Alias, k_TargetId] : k_It->second.m_Dependencies)
        {
            (void)k_Alias;
            if (!reached.contains(k_TargetId))
            {
                work.push_back(k_TargetId);
            }
        }
    }

    for (const std::string& id : reached)
    {
        const auto k_PkgIt = graph.m_Packages.find(id);
        if (k_PkgIt == graph.m_Packages.end())
        {
            continue;
        }
        const Project::Package& pkg = k_PkgIt->second;
        CompilerPackage cpkg;
        cpkg.m_Root = pkg.m_Root;
        cpkg.m_SourceRoot = pkg.m_SourceRoot;
        cpkg.m_Entry = pkg.m_Entry;
        cpkg.m_Name = pkg.m_Name;
        cpkg.m_Version = pkg.m_Version;
        if (pkg.m_LanguageModeExplicit)
        {
            cpkg.m_Language = std::string(LanguageModeName(pkg.m_LanguageMode));
        }
        cpkg.m_Dependencies = pkg.m_Dependencies;
        cpkg.m_DeclaredFeatures = CollectDeclaredFeatures(pkg);
        if (const auto k_FeatIt = featureSets.find(id); k_FeatIt != featureSets.end())
        {
            cpkg.m_Features = k_FeatIt->second;
        }
        plan.m_Packages.emplace(id, std::move(cpkg));
    }

    AssignPackageLabels(plan);
    std::string idInput = entryId;
    for (const auto& [k_Id, k_Cpkg] : plan.m_Packages)
    {
        idInput.push_back('\n');
        idInput.append(k_Id);
        idInput.push_back('=');
        idInput.append(k_Cpkg.m_Name);
        idInput.push_back('@');
        idInput.append(k_Cpkg.m_Version);
    }
    plan.m_Identity = Fingerprint(idInput);
}

auto BuildPackageConfig(const TargetDescription& target, const SourcePlan& plan,
                        const std::vector<std::string>& profileChain) -> BuildConfig
{
    const std::string k_Profile = profileChain.empty() ? std::string("dev") : profileChain.front();
    const bool k_Release = !profileChain.empty() && profileChain.back() == "release";

    std::vector<std::string> entryEnabled;
    std::vector<std::string> entryDeclared;
    bool entryCheckDeclared = false;
    if (const auto k_EntryIt = plan.m_Packages.find(plan.m_EntryPackage); k_EntryIt != plan.m_Packages.end())
    {
        entryEnabled = k_EntryIt->second.m_Features;
        entryDeclared = k_EntryIt->second.m_DeclaredFeatures;
        entryCheckDeclared = true;
    }

    BuildConfig build = MakeBuildConfig(target, k_Profile, k_Release, std::move(entryEnabled), std::move(entryDeclared),
                                        entryCheckDeclared);
    if (!profileChain.empty())
    {
        build.m_Profiles = profileChain;
    }
    build.m_Packages.reserve(plan.m_Packages.size());
    for (const auto& [k_Id, k_Pkg] : plan.m_Packages)
    {
        BuildConfig::PackageFeatures pf;
        pf.m_Id = k_Id;
        pf.m_Features = k_Pkg.m_Features;
        pf.m_Declared = k_Pkg.m_DeclaredFeatures;
        build.m_Packages.push_back(std::move(pf));
    }
    return build;
}

auto IsExportAnnotated(const Function& fn) -> bool
{
    if (fn.m_CAbi == Function::CAbi::Export)
    {
        return true;
    }
    for (const auto& ann : fn.m_Annotations)
    {
        if (ann.m_Name == "export" || (ann.m_Space == "link" && ann.m_Name == "export"))
        {
            return true;
        }
    }
    for (const auto& uann : fn.m_UserAnnotations)
    {
        if (uann.m_Path == "export" || uann.m_Path.ends_with(".export"))
        {
            return true;
        }
    }
    return false;
}

auto IsHiddenDeclName(std::string_view name) -> bool
{
    return name.empty() || name.find('$') != std::string_view::npos;
}

auto UnwrapNominalType(const Type& type) -> const Type*
{
    const Type* cur = &type;
    for (size_t depth = 0; depth < 16 && cur != nullptr; ++depth)
    {
        switch (cur->m_Form)
        {
        case Type::Form::SharedReference:
        case Type::Form::MutableReference:
        case Type::Form::Owner:
        case Type::Form::Pointer:
        case Type::Form::ConstPointer:
            cur = cur->m_Element.get();
            break;
        case Type::Form::Named:
            return cur;
        case Type::Form::Optional:
        case Type::Form::Result:
        case Type::Form::Array:
        case Type::Form::Parameter:
        case Type::Form::Interface:
        case Type::Form::FnPointer:
        case Type::Form::Tuple:
            return nullptr;
        }
    }
    return nullptr;
}

auto ResolveStructKey(const Program& program, const Type& type) -> std::string
{
    const Type* nom = UnwrapNominalType(type);
    if (nom == nullptr)
    {
        return {};
    }
    std::string name = nom->m_Name.Str();
    if (name.empty())
    {
        return {};
    }
    if (program.m_Structures != nullptr)
    {
        if (const auto k_It = program.m_Structures->find(name);
            k_It != program.m_Structures->end() && k_It->second != nullptr)
        {
            const Structure* st = k_It->second;
            if (st->m_InstanceOf != nullptr && !st->m_InstanceOf->m_Name.empty())
            {
                return st->m_InstanceOf->m_Name;
            }
            return st->m_Name;
        }
    }
    return name;
}

auto IsTrackedUserStruct(const Structure& st) -> bool
{
    if (st.m_CLayout || st.m_CUnion || st.m_CEnum || st.m_COpaque || st.m_Tuple || st.m_Reflect)
    {
        return false;
    }
    if (st.m_Closure != nullptr || st.m_AsyncFn != nullptr || st.m_InstanceOf != nullptr)
    {
        return false;
    }
    if (st.m_Poisoned || st.m_Placeholder || IsHiddenDeclName(st.m_Name))
    {
        return false;
    }
    return !st.m_Fields.empty();
}

enum class AccessMode : uint8_t
{
    Read = 0,
    Write = 1,
    ReadWrite = 2,
};

void RecordFieldAccess(AuditState& state, const std::string& structKey, const std::string& fieldName, AccessMode mode)
{
    if (structKey.empty() || fieldName.empty())
    {
        return;
    }
    const FieldKey k_Key{structKey, fieldName};
    auto it = state.m_FieldStats.find(k_Key);
    if (it == state.m_FieldStats.end())
    {
        // Insert placeholder until (or unless) a tracked audited struct declaration fills file/line.
        FieldStats fs;
        fs.m_Struct = structKey;
        fs.m_Field = fieldName;
        it = state.m_FieldStats.emplace(k_Key, std::move(fs)).first;
    }

    switch (mode)
    {
    case AccessMode::Read:
        ++it->second.m_Reads;
        break;
    case AccessMode::Write:
        ++it->second.m_Writes;
        break;
    case AccessMode::ReadWrite:
        ++it->second.m_Reads;
        ++it->second.m_Writes;
        break;
    }
}

void WalkMatchPattern(const Program& program, AuditState& state, const MatchPattern* pat,
                      const std::string& fallbackStructKey)
{
    if (pat == nullptr)
    {
        return;
    }
    switch (pat->m_Kind)
    {
    case MatchPattern::Kind::Wildcard:
    case MatchPattern::Kind::Binding:
    case MatchPattern::Kind::Value:
    case MatchPattern::Kind::Bool:
        break;
    case MatchPattern::Kind::Tuple:
        for (const auto& entry : pat->m_Entries)
        {
            WalkMatchPattern(program, state, entry.m_Sub.get(), {});
        }
        break;
    case MatchPattern::Kind::Struct:
    {
        const std::string k_StructKey =
            pat->m_StructType.HasValue() ? ResolveStructKey(program, *pat->m_StructType) : fallbackStructKey;
        for (const auto& entry : pat->m_Entries)
        {
            if (!k_StructKey.empty() && !entry.m_Key.empty())
            {
                RecordFieldAccess(state, k_StructKey, entry.m_Key, AccessMode::Read);
            }
            WalkMatchPattern(program, state, entry.m_Sub.get(), {});
        }
        break;
    }
    case MatchPattern::Kind::Variant:
        for (const auto& entry : pat->m_Entries)
        {
            WalkMatchPattern(program, state, entry.m_Sub.get(), {});
        }
        break;
    }
}

void WalkStmt(const Program& program, AuditState& state, const std::string& callerKey, const std::string& callerModule,
              std::vector<PendingCallRef>& pendingCalls, const Stmt* stmt);

void WalkExpr(const Program& program, AuditState& state, const std::string& callerKey, const std::string& callerModule,
              std::vector<PendingCallRef>& pendingCalls, const Expr* expr, AccessMode mode)
{
    if (expr == nullptr)
    {
        return;
    }

    const auto k_RecordCallRef =
        [&](const std::string& linkName, const std::string& rawName, const std::string& ownerType, bool isMethod)
    {
        if (callerKey.empty())
        {
            return;
        }
        if (linkName.empty() && rawName.empty())
        {
            return;
        }
        pendingCalls.push_back(PendingCallRef{callerKey, callerModule, linkName, rawName, ownerType, isMethod});
    };

    switch (expr->m_Kind)
    {
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Null:
        break;

    case Expr::Kind::Name:
        if (!expr->m_LinkName.Empty())
        {
            k_RecordCallRef(expr->m_LinkName.Str(), expr->m_Text, {}, false);
        }
        else if (expr->m_DynSlot == Expr::k_FnPointerSlot && !expr->m_Text.empty())
        {
            k_RecordCallRef({}, expr->m_Text, {}, false);
        }
        break;

    case Expr::Kind::Call:
        if (!expr->m_LinkName.Empty())
        {
            k_RecordCallRef(expr->m_LinkName.Str(), expr->m_Text, {}, false);
        }
        else if (expr->m_InstanceCall != nullptr && expr->m_InstanceCall->m_Generic != nullptr)
        {
            const Function* gen = expr->m_InstanceCall->m_Generic;
            k_RecordCallRef(gen->m_LinkName, gen->m_Name,
                            gen->m_MethodType.HasValue() ? ResolveStructKey(program, *gen->m_MethodType)
                                                         : std::string{},
                            gen->m_MethodType.HasValue());
        }
        else if (!expr->m_Text.empty())
        {
            k_RecordCallRef({}, expr->m_Text, {}, false);
        }
        for (const auto& arg : expr->m_Args)
        {
            WalkExpr(program, state, callerKey, callerModule, pendingCalls, arg.Get(), AccessMode::Read);
        }
        break;

    case Expr::Kind::MethodCall:
    {
        std::string ownerType;
        if (!expr->m_Args.empty() && expr->m_Args[0] != nullptr)
        {
            ownerType = ResolveStructKey(program, expr->m_Args[0]->m_Type);
        }
        if (!expr->m_LinkName.Empty())
        {
            k_RecordCallRef(expr->m_LinkName.Str(), expr->m_Text, ownerType, true);
        }
        else if (expr->m_InstanceCall != nullptr && expr->m_InstanceCall->m_Generic != nullptr)
        {
            const Function* gen = expr->m_InstanceCall->m_Generic;
            k_RecordCallRef(gen->m_LinkName, gen->m_Name, ownerType, true);
        }
        else if (!expr->m_Text.empty())
        {
            k_RecordCallRef({}, expr->m_Text, ownerType, true);
        }
        for (const auto& arg : expr->m_Args)
        {
            WalkExpr(program, state, callerKey, callerModule, pendingCalls, arg.Get(), AccessMode::Read);
        }
        break;
    }

    case Expr::Kind::Initializer:
    {
        const std::string k_StructKey = ResolveStructKey(program, expr->m_Type);
        if (!k_StructKey.empty())
        {
            for (const auto& fieldName : expr->m_FieldNames)
            {
                RecordFieldAccess(state, k_StructKey, fieldName, AccessMode::Write);
            }
            if (expr->m_RestDefaults)
            {
                if (const auto k_OrdIt = state.m_StructFieldOrder.find(k_StructKey);
                    k_OrdIt != state.m_StructFieldOrder.end())
                {
                    std::unordered_set<std::string_view> explicitFields;
                    for (const auto& fn : expr->m_FieldNames)
                    {
                        explicitFields.insert(fn);
                    }
                    for (const auto& fName : k_OrdIt->second)
                    {
                        if (!explicitFields.contains(fName))
                        {
                            RecordFieldAccess(state, k_StructKey, fName, AccessMode::Write);
                        }
                    }
                }
            }
        }
        if (expr->m_UpdateBase != nullptr)
        {
            WalkExpr(program, state, callerKey, callerModule, pendingCalls, expr->m_UpdateBase.Get(), AccessMode::Read);
        }
        for (const auto& arg : expr->m_Args)
        {
            WalkExpr(program, state, callerKey, callerModule, pendingCalls, arg.Get(), AccessMode::Read);
        }
        break;
    }

    case Expr::Kind::Member:
        if (!expr->m_Args.empty() && expr->m_Args[0] != nullptr)
        {
            const std::string k_StructKey = ResolveStructKey(program, expr->m_Args[0]->m_Type);
            if (!k_StructKey.empty() && !expr->m_Text.empty())
            {
                RecordFieldAccess(state, k_StructKey, expr->m_Text, mode);
            }
            // Inner receiver expressions are always read (e.g., `a.b.c = 1` reads `a.b`, writes `c`).
            WalkExpr(program, state, callerKey, callerModule, pendingCalls, expr->m_Args[0].Get(), AccessMode::Read);
        }
        break;

    case Expr::Kind::Borrow:
    {
        const bool k_MutBorrow = expr->m_Text == "&mut" || expr->m_Text == "mut";
        const AccessMode k_ChildMode = k_MutBorrow ? AccessMode::ReadWrite : AccessMode::Read;
        for (size_t i = 0; i < expr->m_Args.size(); ++i)
        {
            const Expr* child = expr->m_Args[i].Get();
            WalkExpr(program, state, callerKey, callerModule, pendingCalls, child,
                     (i == 0 && child != nullptr && child->m_Kind == Expr::Kind::Member) ? k_ChildMode
                                                                                         : AccessMode::Read);
        }
        break;
    }

    case Expr::Kind::RawAddress:
    {
        const bool k_MutRaw = expr->m_Text == "&raw mut";
        const AccessMode k_ChildMode = k_MutRaw ? AccessMode::ReadWrite : AccessMode::Read;
        for (size_t i = 0; i < expr->m_Args.size(); ++i)
        {
            const Expr* child = expr->m_Args[i].Get();
            WalkExpr(program, state, callerKey, callerModule, pendingCalls, child,
                     (i == 0 && child != nullptr && child->m_Kind == Expr::Kind::Member) ? k_ChildMode
                                                                                         : AccessMode::Read);
        }
        break;
    }

    case Expr::Kind::Cast:
        // Trait-object coercion `&T -> &I` carries vtable slot link names in m_FieldNames.
        if (expr->m_Type.InterfaceReference() && !expr->m_FieldNames.empty())
        {
            for (const auto& slotLink : expr->m_FieldNames)
            {
                if (!slotLink.empty())
                {
                    k_RecordCallRef(slotLink, {}, {}, false);
                }
            }
        }
        for (const auto& arg : expr->m_Args)
        {
            WalkExpr(program, state, callerKey, callerModule, pendingCalls, arg.Get(), AccessMode::Read);
        }
        break;

    case Expr::Kind::Match:
    {
        std::string scrutineeStructKey;
        if (!expr->m_Args.empty() && expr->m_Args[0] != nullptr)
        {
            scrutineeStructKey = ResolveStructKey(program, expr->m_Args[0]->m_Type);
            WalkExpr(program, state, callerKey, callerModule, pendingCalls, expr->m_Args[0].Get(), AccessMode::Read);
        }
        for (size_t i = 1; i < expr->m_Args.size(); ++i)
        {
            WalkExpr(program, state, callerKey, callerModule, pendingCalls, expr->m_Args[i].Get(), AccessMode::Read);
        }
        for (const auto& arm : expr->m_Arms)
        {
            if (arm == nullptr)
            {
                continue;
            }
            if (arm->m_IsStructPattern && !scrutineeStructKey.empty())
            {
                for (const auto& f : arm->m_Fields)
                {
                    RecordFieldAccess(state, scrutineeStructKey, f, AccessMode::Read);
                }
            }
            WalkMatchPattern(program, state, arm->m_Pattern.get(), scrutineeStructKey);
            for (const auto& pp : arm->m_PayloadPatterns)
            {
                WalkMatchPattern(program, state, pp.get(), {});
            }
            WalkExpr(program, state, callerKey, callerModule, pendingCalls, arm->m_Guard.Get(), AccessMode::Read);
            WalkExpr(program, state, callerKey, callerModule, pendingCalls, arm->m_Expr.Get(), AccessMode::Read);
            WalkStmt(program, state, callerKey, callerModule, pendingCalls, arm->m_Body.Get());
        }
        break;
    }

    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Dereference:
    case Expr::Kind::Move:
    case Expr::Kind::Temporary:
    case Expr::Kind::PlaceValue:
    case Expr::Kind::New:
    case Expr::Kind::Variant:
    case Expr::Kind::Try:
    case Expr::Kind::Await:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    case Expr::Kind::Index:
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::PointerMethod:
        for (const auto& arg : expr->m_Args)
        {
            WalkExpr(program, state, callerKey, callerModule, pendingCalls, arg.Get(), AccessMode::Read);
        }
        break;
    }
}

void WalkStmt(const Program& program, AuditState& state, const std::string& callerKey, const std::string& callerModule,
              std::vector<PendingCallRef>& pendingCalls, const Stmt* stmt)
{
    if (stmt == nullptr)
    {
        return;
    }
    switch (stmt->m_Kind)
    {
    case Stmt::Kind::Block:
        for (const auto& child : stmt->m_Statements)
        {
            WalkStmt(program, state, callerKey, callerModule, pendingCalls, child.Get());
        }
        break;

    case Stmt::Kind::Binding:
        if (stmt->m_Destructure != nullptr)
        {
            const std::string k_StructKey = ResolveStructKey(program, stmt->m_Destructure->m_Type);
            if (!k_StructKey.empty())
            {
                for (const auto& fName : stmt->m_Destructure->m_Fields)
                {
                    RecordFieldAccess(state, k_StructKey, fName, AccessMode::Read);
                }
            }
        }
        if (!stmt->m_DestructurePart)
        {
            WalkExpr(program, state, callerKey, callerModule, pendingCalls, stmt->m_Expr.Get(), AccessMode::Read);
        }
        break;

    case Stmt::Kind::Expression:
    case Stmt::Kind::Return:
    case Stmt::Kind::Discard:
        WalkExpr(program, state, callerKey, callerModule, pendingCalls, stmt->m_Expr.Get(), AccessMode::Read);
        break;

    case Stmt::Kind::Assign:
    {
        const std::string_view k_Op = stmt->m_Op.Str();
        const bool k_Compound = !k_Op.empty() && k_Op != "=";
        const AccessMode k_PlaceMode = k_Compound ? AccessMode::ReadWrite : AccessMode::Write;
        WalkExpr(program, state, callerKey, callerModule, pendingCalls, stmt->m_Place.Get(), k_PlaceMode);
        WalkExpr(program, state, callerKey, callerModule, pendingCalls, stmt->m_Expr.Get(), AccessMode::Read);
        break;
    }

    case Stmt::Kind::If:
    case Stmt::Kind::IfLet:
        WalkExpr(program, state, callerKey, callerModule, pendingCalls, stmt->m_Condition.Get(), AccessMode::Read);
        WalkExpr(program, state, callerKey, callerModule, pendingCalls, stmt->m_Expr.Get(), AccessMode::Read);
        WalkStmt(program, state, callerKey, callerModule, pendingCalls, stmt->m_Body.Get());
        WalkStmt(program, state, callerKey, callerModule, pendingCalls, stmt->m_Otherwise.Get());
        break;

    case Stmt::Kind::While:
        WalkExpr(program, state, callerKey, callerModule, pendingCalls, stmt->m_Condition.Get(), AccessMode::Read);
        WalkStmt(program, state, callerKey, callerModule, pendingCalls, stmt->m_Body.Get());
        break;

    case Stmt::Kind::For:
        WalkStmt(program, state, callerKey, callerModule, pendingCalls, stmt->m_Init.Get());
        WalkExpr(program, state, callerKey, callerModule, pendingCalls, stmt->m_Condition.Get(), AccessMode::Read);
        WalkStmt(program, state, callerKey, callerModule, pendingCalls, stmt->m_Increment.Get());
        WalkStmt(program, state, callerKey, callerModule, pendingCalls, stmt->m_Body.Get());
        break;

    case Stmt::Kind::Defer:
        WalkExpr(program, state, callerKey, callerModule, pendingCalls, stmt->m_Expr.Get(), AccessMode::Read);
        WalkStmt(program, state, callerKey, callerModule, pendingCalls, stmt->m_Body.Get());
        break;

    case Stmt::Kind::Match:
        WalkExpr(program, state, callerKey, callerModule, pendingCalls, stmt->m_Expr.Get(), AccessMode::Read);
        break;

    case Stmt::Kind::ConstFor:
        WalkExpr(program, state, callerKey, callerModule, pendingCalls, stmt->m_Expr.Get(), AccessMode::Read);
        WalkStmt(program, state, callerKey, callerModule, pendingCalls, stmt->m_Body.Get());
        break;

    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
        break;
    }
}

auto MakeFnKey(const Module& mod, const Function& fn, const std::string& ownerName) -> std::string
{
    if (!fn.m_LinkName.empty())
    {
        return fn.m_LinkName;
    }
    std::string key = mod.m_Name + "::";
    if (!ownerName.empty())
    {
        key += ownerName + ".";
    }
    key += fn.m_Name;
    return key;
}

void RegisterProgramData(const Program& program, const Fs::path& workspaceRoot,
                         const std::map<std::string, AuditedPackage*>& pkgById, AuditState& state,
                         std::vector<PendingCallRef>& pendingCalls)
{
    for (const auto& unitPtr : program.m_Units)
    {
        if (unitPtr == nullptr || unitPtr->m_Source == nullptr || unitPtr->m_Module.m_Inactive || unitPtr->m_ShippedStd)
        {
            continue;
        }
        const Unit& unit = *unitPtr;
        const Module& mod = unit.m_Module;
        const std::string k_CanonPath = CanonicalPathString(Fs::path(unit.m_Source->m_Path));
        const std::string k_RelFile = RelativePosix(Fs::path(unit.m_Source->m_Path), workspaceRoot);
        const bool k_IsAuditedFile = state.m_AuditedCanonicalFiles.contains(k_CanonPath);
        const auto k_PkgIt = pkgById.find(unit.m_PackageId);
        const AuditedPackage* pkg = (k_PkgIt != pkgById.end()) ? k_PkgIt->second : nullptr;

        // 1. Register user-defined structs belonging to audited packages/files.
        if (k_IsAuditedFile)
        {
            for (const auto& st : mod.m_Structures)
            {
                if (!IsTrackedUserStruct(st))
                {
                    continue;
                }
                const auto [k_Line, k_Col] = unit.m_Source->Position(st.m_Span.m_Start);
                (void)k_Col;
                auto& order = state.m_StructFieldOrder[st.m_Name];
                if (order.empty())
                {
                    for (const auto& field : st.m_Fields)
                    {
                        order.push_back(field.m_Name);
                    }
                }
                for (const auto& field : st.m_Fields)
                {
                    const auto [k_FLine, k_FCol] = unit.m_Source->Position(field.m_Span.m_Start);
                    (void)k_FCol;
                    const FieldKey k_Key{st.m_Name, field.m_Name};
                    auto& fs = state.m_FieldStats[k_Key];
                    if (fs.m_File.empty())
                    {
                        fs.m_Struct = st.m_Name;
                        fs.m_Field = field.m_Name;
                        fs.m_File = k_RelFile;
                        fs.m_Line = k_FLine > 0 ? k_FLine : k_Line;
                    }
                }
            }
        }

        // 2. Register functions (for reachability) and walk bodies (for both reachability and field accesses).
        for (const auto& fn : mod.m_Functions)
        {
            if (fn.m_Instance || fn.m_DefaultBodyTemplate || fn.m_Placeholder)
            {
                continue;
            }
            const std::string k_DeclKey = k_CanonPath + "|fn|" + fn.m_Name + "|" + std::to_string(fn.m_Span.m_Start) +
                                          "|" + std::to_string(fn.m_Span.m_End);
            if (!state.m_VisitedDeclKeys.insert(k_DeclKey).second)
            {
                continue;
            }

            std::string ownerName;
            if (fn.m_MethodType.HasValue())
            {
                ownerName = ResolveStructKey(program, *fn.m_MethodType);
            }
            const std::string k_FnKey = MakeFnKey(mod, fn, ownerName);
            const auto [k_Line, k_Col] = unit.m_Source->Position(fn.m_Span.m_Start);
            (void)k_Col;

            if (k_IsAuditedFile)
            {
                FnRecord rec;
                rec.m_Key = k_FnKey;
                rec.m_LinkName = fn.m_LinkName;
                rec.m_Module = mod.m_Name;
                rec.m_DisplayModule = Doc::SpellModule(mod.m_Name);
                rec.m_Name = fn.m_Name;
                rec.m_Owner = ownerName;
                rec.m_DisplaySymbol = ownerName.empty() ? fn.m_Name : (ownerName + "." + fn.m_Name);
                rec.m_File = k_RelFile;
                rec.m_Line = k_Line > 0 ? k_Line : 1;
                rec.m_IsPublic = fn.m_PublicSymbol;
                rec.m_IsPackageLib = (pkg != nullptr && pkg->m_IsLib && !pkg->m_HasMain);
                rec.m_InEntryModule = (pkg != nullptr && mod.m_Name == pkg->m_EntryModuleName);

                const bool k_IsMain =
                    (fn.m_Name == "main" || fn.m_Name == "$main") && !fn.m_MethodType.HasValue() && rec.m_InEntryModule;
                const bool k_IsExport = IsExportAnnotated(fn);
                const bool k_IsTestOrBench = fn.m_Test || fn.m_Bench || fn.m_PanicHook;
                rec.m_IsEntryRoot = k_IsMain || k_IsExport || k_IsTestOrBench ||
                                    (rec.m_IsPackageLib && rec.m_InEntryModule && fn.m_PublicSymbol);

                rec.m_EligibleForUnreachableReport =
                    fn.m_PublicSymbol && !fn.m_Closure && !fn.m_Test && !fn.m_Bench && !fn.m_PanicHook &&
                    !fn.m_Builtin && fn.m_CAbi != Function::CAbi::Export && fn.m_CAbi != Function::CAbi::Extern &&
                    fn.m_Name != "main" && fn.m_Name != "$main" && !IsHiddenDeclName(fn.m_Name);

                state.m_Functions[k_FnKey] = rec;
                if (!fn.m_LinkName.empty())
                {
                    state.m_LinkToFnKey[fn.m_LinkName] = k_FnKey;
                }
                state.m_ModNameToFnKeys[mod.m_Name + "::" + fn.m_Name].push_back(k_FnKey);
                state.m_SimpleNameToFnKeys[fn.m_Name].push_back(k_FnKey);
                if (!ownerName.empty())
                {
                    state.m_OwnerMethodToFnKeys[ownerName + "::" + fn.m_Name].push_back(k_FnKey);
                }
            }

            const std::string k_CallerKey = k_IsAuditedFile ? k_FnKey : std::string{};
            WalkStmt(program, state, k_CallerKey, mod.m_Name, pendingCalls, fn.m_Body.Get());
        }

        // 3. Walk constants and globals for field accesses & function references.
        for (const auto& c : mod.m_Constants)
        {
            if (c.m_Expr == nullptr || c.m_Placeholder)
            {
                continue;
            }
            const std::string k_DeclKey = k_CanonPath + "|const|" + c.m_Name + "|" + std::to_string(c.m_Span.m_Start);
            if (!state.m_VisitedDeclKeys.insert(k_DeclKey).second)
            {
                continue;
            }
            WalkExpr(program, state, {}, mod.m_Name, pendingCalls, c.m_Expr.Get(), AccessMode::Read);
        }
        for (const auto& g : mod.m_Globals)
        {
            if (g.m_Initializer == nullptr)
            {
                continue;
            }
            const std::string k_DeclKey = k_CanonPath + "|global|" + g.m_Name + "|" + std::to_string(g.m_Span.m_Start);
            if (!state.m_VisitedDeclKeys.insert(k_DeclKey).second)
            {
                continue;
            }
            WalkExpr(program, state, {}, mod.m_Name, pendingCalls, g.m_Initializer.Get(), AccessMode::Read);
        }
    }
}

void ResolvePendingCalls(AuditState& state, const std::vector<PendingCallRef>& pendingCalls)
{
    for (const auto& ref : pendingCalls)
    {
        const auto k_CallerIt = state.m_Functions.find(ref.m_CallerKey);
        if (k_CallerIt == state.m_Functions.end())
        {
            continue;
        }
        if (!ref.m_LinkName.empty())
        {
            if (const auto k_It = state.m_LinkToFnKey.find(ref.m_LinkName); k_It != state.m_LinkToFnKey.end())
            {
                k_CallerIt->second.m_CalleeKeys.insert(k_It->second);
                continue;
            }
        }
        if (ref.m_IsMethod && !ref.m_OwnerType.empty() && !ref.m_CalleeName.empty())
        {
            if (const auto k_It = state.m_OwnerMethodToFnKeys.find(ref.m_OwnerType + "::" + ref.m_CalleeName);
                k_It != state.m_OwnerMethodToFnKeys.end())
            {
                for (const auto& target : k_It->second)
                {
                    k_CallerIt->second.m_CalleeKeys.insert(target);
                }
                continue;
            }
        }
        if (!ref.m_CalleeName.empty())
        {
            if (const auto k_ModIt = state.m_ModNameToFnKeys.find(ref.m_CallerModule + "::" + ref.m_CalleeName);
                k_ModIt != state.m_ModNameToFnKeys.end())
            {
                for (const auto& target : k_ModIt->second)
                {
                    k_CallerIt->second.m_CalleeKeys.insert(target);
                }
                continue;
            }
            if (const auto k_SimpleIt = state.m_SimpleNameToFnKeys.find(ref.m_CalleeName);
                k_SimpleIt != state.m_SimpleNameToFnKeys.end() && k_SimpleIt->second.size() == 1)
            {
                k_CallerIt->second.m_CalleeKeys.insert(k_SimpleIt->second.front());
            }
        }
    }
}

void FindCircularImports(const std::map<std::string, ModuleInfo>& modules, std::vector<CircularImportEntry>& outCycles)
{
    std::vector<std::string> nodes;
    nodes.reserve(modules.size());
    for (const auto& [k_Name, k_Info] : modules)
    {
        (void)k_Info;
        nodes.push_back(k_Name);
    }

    std::set<std::vector<std::string>> seenCycles;
    auto recordCycle = [&](const std::vector<std::string>& rawCycle)
    {
        if (rawCycle.empty() || seenCycles.size() >= k_MaxReportedCycles)
        {
            return;
        }
        size_t minIdx = 0;
        for (size_t i = 1; i < rawCycle.size(); ++i)
        {
            if (rawCycle[i] < rawCycle[minIdx])
            {
                minIdx = i;
            }
        }
        std::vector<std::string> normalized;
        normalized.reserve(rawCycle.size() + 1);
        for (size_t i = 0; i < rawCycle.size(); ++i)
        {
            normalized.push_back(Doc::SpellModule(rawCycle[(minIdx + i) % rawCycle.size()]));
        }
        normalized.push_back(normalized.front());
        seenCycles.insert(std::move(normalized));
    };

    std::vector<std::string> stack;
    std::unordered_set<std::string> onStack;

    auto dfs = [&](auto& self, const std::string& start, const std::string& cur) -> void
    {
        if (seenCycles.size() >= k_MaxReportedCycles)
        {
            return;
        }
        const auto k_ModIt = modules.find(cur);
        if (k_ModIt == modules.end())
        {
            return;
        }
        for (const auto& next : k_ModIt->second.m_LocalEdges)
        {
            if (next < start)
            {
                continue;
            }
            if (next == start)
            {
                recordCycle(stack);
            }
            else if (!onStack.contains(next))
            {
                onStack.insert(next);
                stack.push_back(next);
                self(self, start, next);
                stack.pop_back();
                onStack.erase(next);
            }
        }
    };

    for (const auto& start : nodes)
    {
        stack.clear();
        onStack.clear();
        stack.push_back(start);
        onStack.insert(start);
        dfs(dfs, start, start);
    }

    for (const auto& cyc : seenCycles)
    {
        outCycles.push_back(CircularImportEntry{cyc});
    }
}

auto CollectAuditedPackages(const AuditArgs& args, const Query::ProjectSnapshot& snap, std::string& errorMessage)
    -> std::optional<std::vector<AuditedPackage>>
{
    std::vector<AuditedPackage> packages;

    const auto k_AppendFromSnapshot = [&](const Query::ProjectSnapshot& pkgSnap) -> bool
    {
        if (pkgSnap.m_Kind != Query::ProjectSnapshot::Kind::Package)
        {
            return true;
        }
        AuditedPackage ap;
        ap.m_Name = pkgSnap.m_PackageName;
        ap.m_ManifestRelPath = pkgSnap.m_ManifestRelPath;
        ap.m_Root = pkgSnap.m_PackageRoot;
        ap.m_LanguageMode = pkgSnap.m_LanguageMode;
        ap.m_ProfileChain = pkgSnap.m_ProfileChain;
        ap.m_Graph = pkgSnap.m_Graph;
        ap.m_FeatureSets = pkgSnap.m_FeatureSets;

        if (pkgSnap.m_Graph.has_value())
        {
            ap.m_PackageId = pkgSnap.m_Graph->m_Entry;
            if (const auto k_It = pkgSnap.m_Graph->m_Packages.find(ap.m_PackageId);
                k_It != pkgSnap.m_Graph->m_Packages.end())
            {
                const Project::Package& pkg = k_It->second;
                ap.m_SourceRoot = pkg.m_SourceRoot;
                ap.m_Entry = pkg.m_Entry;
                ap.m_IsLib = !pkg.m_LibKind.empty();
                for (const auto& [k_Alias, k_Target] : pkg.m_Dependencies)
                {
                    (void)k_Target;
                    ap.m_DeclaredDeps.insert(k_Alias);
                }
                for (const auto& [k_Alias, k_Req] : pkg.m_Requirements)
                {
                    (void)k_Req;
                    ap.m_DeclaredDeps.insert(k_Alias);
                }
                const auto k_Sources = Project::TryModuleSources(pkg);
                if (!k_Sources)
                {
                    errorMessage =
                        "failed to enumerate sources for package '" + ap.m_Name + "': " + k_Sources.error().what();
                    return false;
                }
                ap.m_SourceFiles = *k_Sources;
            }
        }
        else
        {
            for (const auto& dep : pkgSnap.m_Dependencies)
            {
                ap.m_DeclaredDeps.insert(dep.m_Alias);
            }
            ap.m_SourceRoot = pkgSnap.m_PackageRoot / "src";
            std::error_code ec;
            if (!Fs::is_directory(ap.m_SourceRoot, ec))
            {
                ap.m_SourceRoot = pkgSnap.m_PackageRoot;
            }
            if (!pkgSnap.m_EntryRelPath.empty())
            {
                ap.m_Entry = pkgSnap.m_PackageRoot / pkgSnap.m_EntryRelPath;
            }
            const auto k_Sources = Project::TryDirectorySources(ap.m_SourceRoot);
            if (k_Sources)
            {
                ap.m_SourceFiles = *k_Sources;
            }
        }

        // Ensure entry file is in source list even if outside source root walk edge case.
        if (!ap.m_Entry.empty())
        {
            const std::string k_EntryCanon = CanonicalPathString(ap.m_Entry);
            bool foundEntry = false;
            for (const auto& sf : ap.m_SourceFiles)
            {
                if (CanonicalPathString(sf) == k_EntryCanon)
                {
                    foundEntry = true;
                    break;
                }
            }
            if (!foundEntry)
            {
                std::error_code ec;
                if (Fs::is_regular_file(ap.m_Entry, ec))
                {
                    ap.m_SourceFiles.push_back(ap.m_Entry);
                }
            }
        }

        std::sort(ap.m_SourceFiles.begin(), ap.m_SourceFiles.end());
        packages.push_back(std::move(ap));
        return true;
    };

    if (snap.m_Kind == Query::ProjectSnapshot::Kind::VirtualWorkspace)
    {
        for (const auto& member : snap.m_Members)
        {
            Query::ProjectQueryOptions memberOpts;
            memberOpts.m_ManifestPath = (member.m_Root / "agni.toml").string();
            memberOpts.m_Language = args.m_Language;
            memberOpts.m_Target = args.m_Target;
            memberOpts.m_Profile = args.m_Profile;
            memberOpts.m_Release = args.m_Release;
            memberOpts.m_Locked = args.m_Locked;
            memberOpts.m_Features = args.m_Features;
            memberOpts.m_AllFeatures = args.m_AllFeatures;
            memberOpts.m_NoDefaultFeatures = args.m_NoDefaultFeatures;
            const Query::ProjectSnapshot k_MemberSnap = Query::InspectProjectReadOnly(memberOpts);
            if (k_MemberSnap.m_Kind == Query::ProjectSnapshot::Kind::Error)
            {
                errorMessage = k_MemberSnap.m_Error.has_value() ? k_MemberSnap.m_Error->m_Message
                                                                : "failed to inspect workspace member";
                return std::nullopt;
            }
            if (!k_AppendFromSnapshot(k_MemberSnap))
            {
                return std::nullopt;
            }
        }
    }
    else if (snap.m_Kind == Query::ProjectSnapshot::Kind::Package)
    {
        if (!k_AppendFromSnapshot(snap))
        {
            return std::nullopt;
        }
    }
    else if (snap.m_Kind == Query::ProjectSnapshot::Kind::OutsideProject)
    {
        errorMessage = "no agni.toml found in current directory or ancestors";
        return std::nullopt;
    }
    else
    {
        errorMessage = snap.m_Error.has_value() ? snap.m_Error->m_Message : "failed to inspect project";
        return std::nullopt;
    }

    return packages;
}

auto AuditPackageSources(AuditedPackage& ap, const Fs::path& workspaceRoot, std::vector<UnusedDepEntry>& outUnusedDeps,
                         std::vector<CircularImportEntry>& outCycles, AuditState& state) -> void
{
    const std::string k_EntryCanon = ap.m_Entry.empty() ? std::string{} : CanonicalPathString(ap.m_Entry);
    std::set<std::string> importedDepAliases;

    for (const auto& filePath : ap.m_SourceFiles)
    {
        const BoundedRead k_Read = ReadBounded(filePath, SourceSizeLimit());
        if (k_Read.m_Status != BoundedRead::Status::Ok)
        {
            continue;
        }
        Source src;
        src.m_Path = filePath.string();
        src.m_Text = k_Read.m_Text;
        Module mod;
        ParseOptions parseOpts;
        parseOpts.m_LanguageMode = ap.m_LanguageMode;
        (void)TryValidateLexParse(src, nullptr, parseOpts, mod);

        const std::string k_Canon = CanonicalPathString(filePath);
        state.m_AuditedCanonicalFiles.insert(k_Canon);

        std::string modName = mod.m_Name;
        if (modName.empty())
        {
            modName = DeriveModuleNameFromPath(filePath, ap.m_SourceRoot);
        }

        ModuleInfo info;
        info.m_Name = modName;
        info.m_DisplayName = Doc::SpellModule(modName);
        info.m_RelFile = RelativePosix(filePath, workspaceRoot);
        info.m_CanonicalPath = Fs::path(k_Canon);
        info.m_PackageId = ap.m_PackageId;
        info.m_IsEntry = (!k_EntryCanon.empty() && k_Canon == k_EntryCanon);

        if (info.m_IsEntry)
        {
            ap.m_EntryModuleName = modName;
            for (const auto& fn : mod.m_Functions)
            {
                if ((fn.m_Name == "main" || fn.m_Name == "$main") && !fn.m_MethodType.HasValue())
                {
                    ap.m_HasMain = true;
                    break;
                }
            }
        }

        for (const auto& imp : mod.m_Imports)
        {
            if (imp.m_Alias.starts_with('$') || imp.m_Path.empty())
            {
                continue;
            }
            const std::string_view k_RootSeg = FirstPathSegment(imp.m_Path);
            if (!k_RootSeg.empty())
            {
                importedDepAliases.insert(std::string(k_RootSeg));
            }
            info.m_RawImports.emplace_back(imp.m_Path, imp.m_PublicSymbol);
        }

        ap.m_ModuleToFile[modName] = k_Canon;
        ap.m_Modules[modName] = std::move(info);
    }

    if (ap.m_EntryModuleName.empty() && !ap.m_Modules.empty())
    {
        ap.m_EntryModuleName = ap.m_Modules.begin()->first;
    }

    // Resolve local module import edges inside this package.
    for (auto& [k_ModName, info] : ap.m_Modules)
    {
        (void)k_ModName;
        for (const auto& [k_ImpPath, k_IsPub] : info.m_RawImports)
        {
            std::string targetMod;
            if (ap.m_Modules.contains(k_ImpPath))
            {
                targetMod = k_ImpPath;
            }
            else
            {
                std::string_view prefix = ParentDottedPath(k_ImpPath);
                while (!prefix.empty())
                {
                    const std::string k_Candidate(prefix);
                    if (ap.m_Modules.contains(k_Candidate))
                    {
                        targetMod = k_Candidate;
                        break;
                    }
                    prefix = ParentDottedPath(prefix);
                }
            }
            if (!targetMod.empty())
            {
                info.m_LocalEdges.insert(targetMod);
                if (k_IsPub)
                {
                    info.m_PubReexportEdges.insert(targetMod);
                }
            }
        }
    }

    // Unused dependencies.
    for (const auto& depAlias : ap.m_DeclaredDeps)
    {
        if (!importedDepAliases.contains(depAlias))
        {
            outUnusedDeps.push_back(UnusedDepEntry{ap.m_Name, depAlias, ap.m_ManifestRelPath});
        }
    }

    // Circular module imports.
    FindCircularImports(ap.m_Modules, outCycles);
}

void CheckAndCollectPackageAst(const AuditedPackage& ap, const TargetDescription& target, const Fs::path& workspaceRoot,
                               const std::map<std::string, AuditedPackage*>& pkgById, AuditState& state,
                               std::vector<PendingCallRef>& pendingCalls)
{
    NullSourceProvider nullSources;
    SourcePlan plan;
    const SourcePlan* planPtr = nullptr;
    BuildConfig build;
    if (ap.m_Graph.has_value())
    {
        BuildSourcePlan(*ap.m_Graph, ap.m_PackageId, ap.m_FeatureSets, ap.m_ProfileChain, plan);
        build = BuildPackageConfig(target, plan, ap.m_ProfileChain);
        planPtr = &plan;
    }
    else
    {
        build = MakeBuildConfig(target, "dev", false, {}, {});
    }

    std::set<std::string> loadedFiles;

    const auto k_LoadAndAnalyzeFile = [&](const Fs::path& filePath)
    {
        const BoundedRead k_Read = ReadBounded(filePath, SourceSizeLimit());
        if (k_Read.m_Status != BoundedRead::Status::Ok)
        {
            return;
        }
        Source src;
        src.m_Path = filePath.string();
        src.m_Text = k_Read.m_Text;
        Module mod;
        ParseOptions parseOpts;
        parseOpts.m_LanguageMode = ap.m_LanguageMode;
        if (!TryValidateLexParse(src, nullptr, parseOpts, mod))
        {
            return;
        }

        const Fs::path k_LoadRoot = ap.m_SourceRoot.empty() ? filePath.parent_path() : ap.m_SourceRoot;
        Program program = LoadProgramPartial(src, std::move(mod), k_LoadRoot, planPtr, build, nullSources);
        Check(program, false);

        for (const auto& u : program.m_Units)
        {
            if (u != nullptr && u->m_Source != nullptr && !u->m_Source->m_Path.empty())
            {
                loadedFiles.insert(CanonicalPathString(Fs::path(u->m_Source->m_Path)));
            }
        }
        RegisterProgramData(program, workspaceRoot, pkgById, state, pendingCalls);
    };

    if (!ap.m_Entry.empty())
    {
        k_LoadAndAnalyzeFile(ap.m_Entry);
    }

    for (const auto& filePath : ap.m_SourceFiles)
    {
        if (!loadedFiles.contains(CanonicalPathString(filePath)))
        {
            k_LoadAndAnalyzeFile(filePath);
        }
    }
}

void ComputeUnreachable(const std::vector<AuditedPackage>& packages, const AuditState& state,
                        std::vector<UnreachableEntry>& outUnreachable)
{
    // 1. Unreachable modules (BFS from entry module along local import edges).
    std::set<std::string> pubReexportedModules;
    for (const auto& ap : packages)
    {
        if (ap.m_EntryModuleName.empty())
        {
            continue;
        }
        std::set<std::string> reachedMods;
        std::queue<std::string> q;
        reachedMods.insert(ap.m_EntryModuleName);
        q.push(ap.m_EntryModuleName);
        while (!q.empty())
        {
            const std::string k_Cur = q.front();
            q.pop();
            const auto k_It = ap.m_Modules.find(k_Cur);
            if (k_It == ap.m_Modules.end())
            {
                continue;
            }
            for (const auto& next : k_It->second.m_LocalEdges)
            {
                if (reachedMods.insert(next).second)
                {
                    q.push(next);
                }
            }
        }

        // Pub-reexport BFS (for [lib] packages).
        if (ap.m_IsLib && !ap.m_HasMain)
        {
            std::queue<std::string> pq;
            pubReexportedModules.insert(ap.m_EntryModuleName);
            pq.push(ap.m_EntryModuleName);
            while (!pq.empty())
            {
                const std::string k_Cur = pq.front();
                pq.pop();
                const auto k_It = ap.m_Modules.find(k_Cur);
                if (k_It == ap.m_Modules.end())
                {
                    continue;
                }
                for (const auto& next : k_It->second.m_PubReexportEdges)
                {
                    if (pubReexportedModules.insert(next).second)
                    {
                        pq.push(next);
                    }
                }
            }
        }

        for (const auto& [k_ModName, k_Info] : ap.m_Modules)
        {
            if (k_Info.m_IsEntry)
            {
                continue;
            }
            if (!reachedMods.contains(k_ModName))
            {
                outUnreachable.push_back(UnreachableEntry{
                    "module",
                    k_Info.m_DisplayName,
                    k_Info.m_DisplayName,
                    k_Info.m_RelFile,
                    1,
                    "module is never imported from package entry",
                });
            }
        }
    }

    // 2. Unreachable `pub fn` items (BFS from main, exports, tests, and lib entry pub items).
    std::unordered_set<std::string> liveFns;
    std::queue<std::string> fnQueue;
    for (const auto& [k_Key, k_Rec] : state.m_Functions)
    {
        const bool k_IsReexportedLibPub =
            k_Rec.m_IsPackageLib && k_Rec.m_IsPublic && pubReexportedModules.contains(k_Rec.m_Module);
        if (k_Rec.m_IsEntryRoot || k_IsReexportedLibPub)
        {
            liveFns.insert(k_Key);
            fnQueue.push(k_Key);
        }
    }
    while (!fnQueue.empty())
    {
        const std::string k_Cur = fnQueue.front();
        fnQueue.pop();
        const auto k_It = state.m_Functions.find(k_Cur);
        if (k_It == state.m_Functions.end())
        {
            continue;
        }
        for (const auto& calleeKey : k_It->second.m_CalleeKeys)
        {
            if (liveFns.insert(calleeKey).second)
            {
                fnQueue.push(calleeKey);
            }
        }
    }

    for (const auto& [k_Key, k_Rec] : state.m_Functions)
    {
        if (!k_Rec.m_EligibleForUnreachableReport || liveFns.contains(k_Key))
        {
            continue;
        }
        if (k_Rec.m_IsPackageLib)
        {
            if (k_Rec.m_InEntryModule || pubReexportedModules.contains(k_Rec.m_Module))
            {
                continue;
            }
            outUnreachable.push_back(UnreachableEntry{
                "fn",
                k_Rec.m_DisplayModule,
                k_Rec.m_DisplaySymbol,
                k_Rec.m_File,
                k_Rec.m_Line,
                "pub fn in non-reexported module is not reachable from library entry",
            });
        }
        else
        {
            outUnreachable.push_back(UnreachableEntry{
                "fn",
                k_Rec.m_DisplayModule,
                k_Rec.m_DisplaySymbol,
                k_Rec.m_File,
                k_Rec.m_Line,
                "pub fn is not reachable from main, export, or test entrypoints",
            });
        }
    }

    std::sort(outUnreachable.begin(), outUnreachable.end(),
              [](const UnreachableEntry& a, const UnreachableEntry& b)
              {
                  return std::tie(a.m_Kind, a.m_Module, a.m_Symbol, a.m_File, a.m_Line) <
                         std::tie(b.m_Kind, b.m_Module, b.m_Symbol, b.m_File, b.m_Line);
              });
}

void ComputeFieldAnomalies(const AuditState& state, std::vector<FieldAnomaly>& outAnomalies)
{
    for (const auto& [k_Key, k_Stats] : state.m_FieldStats)
    {
        (void)k_Key;
        // Skip placeholder records for external/C-ABI structs without a tracked audited declaration.
        if (k_Stats.m_File.empty())
        {
            continue;
        }
        std::string kind;
        if (k_Stats.m_Writes > 0 && k_Stats.m_Reads == 0)
        {
            kind = "write_only";
        }
        else if (k_Stats.m_Reads > 0 && k_Stats.m_Writes == 0)
        {
            kind = "read_only";
        }
        else if (k_Stats.m_Reads == 0 && k_Stats.m_Writes == 0)
        {
            kind = "unused";
        }
        else
        {
            continue;
        }
        outAnomalies.push_back(FieldAnomaly{
            k_Stats.m_Struct,
            k_Stats.m_Field,
            std::move(kind),
            k_Stats.m_File,
            k_Stats.m_Line,
            k_Stats.m_Reads,
            k_Stats.m_Writes,
        });
    }

    std::sort(outAnomalies.begin(), outAnomalies.end(),
              [](const FieldAnomaly& a, const FieldAnomaly& b)
              {
                  return std::tie(a.m_Struct, a.m_Field) < std::tie(b.m_Struct, b.m_Field);
              });
}

auto BuildAuditJson(const std::string& packageName, const std::vector<UnreachableEntry>& unreachable,
                    const std::vector<FieldAnomaly>& fieldAnomalies, const std::vector<UnusedDepEntry>& unusedDeps,
                    const std::vector<CircularImportEntry>& cycles) -> Protocol::Json
{
    auto root = Protocol::Json::Object();
    root.Set("schema_version", Protocol::Json::String(std::string(k_AuditSchemaVersion)));
    root.Set("package", Protocol::Json::String(packageName));

    auto unreachArr = Protocol::Json::Array();
    for (const auto& u : unreachable)
    {
        auto obj = Protocol::Json::Object();
        obj.Set("kind", Protocol::Json::String(u.m_Kind));
        obj.Set("module", Protocol::Json::String(u.m_Module));
        obj.Set("symbol", Protocol::Json::String(u.m_Symbol));
        obj.Set("file", Protocol::Json::String(u.m_File));
        obj.Set("line", Protocol::Json::Number(static_cast<int64_t>(u.m_Line)));
        obj.Set("reason", Protocol::Json::String(u.m_Reason));
        unreachArr.Push(std::move(obj));
    }
    root.Set("unreachable_pub", std::move(unreachArr));

    auto fieldArr = Protocol::Json::Array();
    for (const auto& f : fieldAnomalies)
    {
        auto obj = Protocol::Json::Object();
        obj.Set("struct", Protocol::Json::String(f.m_Struct));
        obj.Set("field", Protocol::Json::String(f.m_Field));
        obj.Set("kind", Protocol::Json::String(f.m_Kind));
        obj.Set("file", Protocol::Json::String(f.m_File));
        obj.Set("line", Protocol::Json::Number(static_cast<int64_t>(f.m_Line)));
        obj.Set("reads", Protocol::Json::Number(static_cast<int64_t>(f.m_Reads)));
        obj.Set("writes", Protocol::Json::Number(static_cast<int64_t>(f.m_Writes)));
        fieldArr.Push(std::move(obj));
    }
    root.Set("field_anomalies", std::move(fieldArr));

    auto depArr = Protocol::Json::Array();
    for (const auto& d : unusedDeps)
    {
        auto obj = Protocol::Json::Object();
        obj.Set("package", Protocol::Json::String(d.m_Package));
        obj.Set("dependency", Protocol::Json::String(d.m_Dependency));
        obj.Set("manifest", Protocol::Json::String(d.m_Manifest));
        depArr.Push(std::move(obj));
    }
    root.Set("unused_dependencies", std::move(depArr));

    auto cycleArr = Protocol::Json::Array();
    for (const auto& c : cycles)
    {
        auto obj = Protocol::Json::Object();
        auto chain = Protocol::Json::Array();
        for (const auto& node : c.m_Cycle)
        {
            chain.Push(Protocol::Json::String(node));
        }
        obj.Set("cycle", std::move(chain));
        cycleArr.Push(std::move(obj));
    }
    root.Set("circular_imports", std::move(cycleArr));

    return root;
}

void PrintAuditText(const std::string& packageName, const std::vector<UnreachableEntry>& unreachable,
                    const std::vector<FieldAnomaly>& fieldAnomalies, const std::vector<UnusedDepEntry>& unusedDeps,
                    const std::vector<CircularImportEntry>& cycles)
{
    std::cout << "Audit: " << packageName << '\n';
    std::cout << "\nUnreachable pub (" << unreachable.size() << "):\n";
    for (const auto& u : unreachable)
    {
        std::cout << "  - [" << u.m_Kind << "] " << u.m_Module << "::" << u.m_Symbol << " (" << u.m_File << ':'
                  << u.m_Line << ") - " << u.m_Reason << '\n';
    }
    std::cout << "\nField anomalies (" << fieldAnomalies.size() << "):\n";
    for (const auto& f : fieldAnomalies)
    {
        std::cout << "  - [" << f.m_Kind << "] " << f.m_Struct << '.' << f.m_Field << " (" << f.m_File << ':'
                  << f.m_Line << ", reads=" << f.m_Reads << ", writes=" << f.m_Writes << ")\n";
    }
    std::cout << "\nUnused dependencies (" << unusedDeps.size() << "):\n";
    for (const auto& d : unusedDeps)
    {
        std::cout << "  - " << d.m_Package << ": " << d.m_Dependency << " (" << d.m_Manifest << ")\n";
    }
    std::cout << "\nCircular imports (" << cycles.size() << "):\n";
    for (const auto& c : cycles)
    {
        std::cout << "  - ";
        for (size_t i = 0; i < c.m_Cycle.size(); ++i)
        {
            if (i != 0)
            {
                std::cout << " -> ";
            }
            std::cout << c.m_Cycle[i];
        }
        std::cout << '\n';
    }
}

auto EmitAuditError(AuditFormat format, const std::string& message, int exitCode) -> int
{
    if (format == AuditFormat::Json)
    {
        auto obj = Protocol::Json::Object();
        obj.Set("schema_version", Protocol::Json::String(std::string(k_AuditSchemaVersion)));
        obj.Set("error", Protocol::Json::String(message));
        std::cout << obj.Dump() << '\n';
    }
    else
    {
        std::cerr << "error: " << message << '\n';
    }
    return exitCode;
}

} // namespace

auto RunAuditCommand(int argc, char* const* argv) -> int
{
    bool earlyJson = false;
    for (int i = 2; i < argc; ++i)
    {
        if (argv[i] == nullptr)
        {
            continue;
        }
        const std::string_view k_Arg(argv[i]);
        if (k_Arg == "--json" || k_Arg == "--format=json" ||
            (k_Arg == "--format" && i + 1 < argc && argv[i + 1] != nullptr && std::string_view(argv[i + 1]) == "json"))
        {
            earlyJson = true;
        }
    }

    AuditArgs args;
    std::string errMsg;
    if (!ParseAuditArgs(argc, argv, args, errMsg))
    {
        return EmitAuditError(earlyJson ? AuditFormat::Json : args.m_Format, errMsg, 2);
    }

    if (args.m_Help)
    {
        PrintAuditUsage();
        return 0;
    }

    Query::ProjectQueryOptions opts;
    opts.m_ManifestPath = args.m_ManifestPath;
    opts.m_Language = args.m_Language;
    opts.m_Target = args.m_Target;
    opts.m_Profile = args.m_Profile;
    opts.m_Release = args.m_Release;
    opts.m_Locked = args.m_Locked;
    opts.m_Features = args.m_Features;
    opts.m_AllFeatures = args.m_AllFeatures;
    opts.m_NoDefaultFeatures = args.m_NoDefaultFeatures;

    const Query::ProjectSnapshot k_Snap = Query::InspectProjectReadOnly(opts);
    auto packagesOpt = CollectAuditedPackages(args, k_Snap, errMsg);
    if (!packagesOpt.has_value())
    {
        return EmitAuditError(args.m_Format, errMsg, 1);
    }
    std::vector<AuditedPackage>& packages = *packagesOpt;

    const TargetDescription& defaultTarget = ResolveDefaultTarget(NativeTools::BundledDefaultProfile());
    const TargetDescription* targetPtr =
        k_Snap.m_SelectedTarget.empty() ? &defaultTarget : FindTarget(k_Snap.m_SelectedTarget);
    if (targetPtr == nullptr)
    {
        targetPtr = &defaultTarget;
    }
    const Fs::path k_WsRoot = !k_Snap.m_WorkspaceRoot.empty() ? k_Snap.m_WorkspaceRoot : k_Snap.m_PackageRoot;

    std::string auditPackageName = k_Snap.m_PackageName;
    if (auditPackageName.empty())
    {
        auditPackageName = k_WsRoot.filename().generic_string();
    }
    if (auditPackageName.empty())
    {
        auditPackageName = "workspace";
    }

    AuditState state;
    std::vector<UnusedDepEntry> unusedDeps;
    std::vector<CircularImportEntry> cycles;
    std::map<std::string, AuditedPackage*> pkgById;

    for (auto& ap : packages)
    {
        AuditPackageSources(ap, k_WsRoot, unusedDeps, cycles, state);
        if (!ap.m_PackageId.empty())
        {
            pkgById[ap.m_PackageId] = &ap;
        }
    }

    std::vector<PendingCallRef> pendingCalls;
    for (const auto& ap : packages)
    {
        CheckAndCollectPackageAst(ap, *targetPtr, k_WsRoot, pkgById, state, pendingCalls);
    }
    ResolvePendingCalls(state, pendingCalls);

    std::vector<UnreachableEntry> unreachable;
    ComputeUnreachable(packages, state, unreachable);

    std::vector<FieldAnomaly> fieldAnomalies;
    ComputeFieldAnomalies(state, fieldAnomalies);

    std::sort(unusedDeps.begin(), unusedDeps.end(),
              [](const UnusedDepEntry& a, const UnusedDepEntry& b)
              {
                  return std::tie(a.m_Package, a.m_Dependency, a.m_Manifest) <
                         std::tie(b.m_Package, b.m_Dependency, b.m_Manifest);
              });
    std::sort(cycles.begin(), cycles.end(),
              [](const CircularImportEntry& a, const CircularImportEntry& b)
              {
                  return a.m_Cycle < b.m_Cycle;
              });

    if (args.m_Format == AuditFormat::Json)
    {
        const Protocol::Json k_Json = BuildAuditJson(auditPackageName, unreachable, fieldAnomalies, unusedDeps, cycles);
        std::cout << k_Json.Dump() << '\n';
    }
    else
    {
        PrintAuditText(auditPackageName, unreachable, fieldAnomalies, unusedDeps, cycles);
    }
    return 0;
}

} // namespace Agni::Cli
