// Editor root recheck rules (history.md#editor-tooling-r3 R3c.2, D241-D244).
#include "AnalysisSession.hpp"

#include "source/FilesystemProbe.hpp"
#include "syntax/Selection.hpp"

#include <set>
#include <unordered_map>
#include <unordered_set>
#include <string_view>

#include "base/Cancellation.hpp"

namespace Agni
{
namespace Fs = std::filesystem;
namespace
{
auto ProbePath(std::string_view bytes) -> Fs::path
{
    std::u8string u8;
    u8.reserve(bytes.size());
    for (const char k_C : bytes)
    {
        u8.push_back(static_cast<char8_t>(static_cast<unsigned char>(k_C)));
    }
    return {u8};
}
// Collect alternate spellings once. Previously, each imported unit scanned
// the entire loader log to find aliases.
using Aliases = std::unordered_map<std::string_view, std::vector<std::string_view>>;
auto LoaderAliases(const Program& program) -> Aliases
{
    Aliases aliases;
    for (const auto& probe : program.m_InputsLog)
    {
        if (probe.m_Kind == InputProbe::Kind::Canonical && probe.m_Path != probe.m_Result)
        {
            aliases[probe.m_Result].push_back(probe.m_Path);
        }
    }
    return aliases;
}
auto LoaderOverlay(const Aliases& aliases, const std::string& path, const SourceProvider& sources) -> const std::string*
{
    if (const auto* text = sources.Text(Fs::path(path)))
    {
        return text;
    }
    const auto k_Found = aliases.find(ProbePathBytes(Fs::path(path)));
    if (k_Found == aliases.end())
    {
        return nullptr;
    }
    for (const auto k_Alias : k_Found->second)
    {
        if (const auto* text = sources.Text(ProbePath(k_Alias)))
        {
            return text;
        }
    }
    return nullptr;
}
// `probe` answered now as the loader asks it (modules/paths.cc): open documents count as existing
// regular files that resolve lexically while unsaved. A query that fails differs ("#", "!").
auto LoaderAnswer(const InputProbe& probe, const SourceProvider& sources) -> std::string
{
    const auto k_Path = ProbePath(probe.m_Path);
    const auto k_Flag = [](bool value)
    {
        return std::string(value ? "1" : "0");
    };
    std::error_code error;
    switch (probe.m_Kind)
    {
    case InputProbe::Kind::Exists:
    {
        const auto k_Disk = EvaluateProbe(probe);
        return k_Disk != "1" && sources.Text(k_Path) ? "1" : k_Disk;
    }
    case InputProbe::Kind::Regular:
    {
        const bool k_Value = Fs::is_regular_file(k_Path, error);
        if (!k_Value && sources.Text(k_Path))
        {
            return "1";
        }
        return error ? "!" : k_Flag(k_Value);
    }
    case InputProbe::Kind::Canonical:
    {
        const bool k_Exists = Fs::exists(k_Path, error);
        if (error)
        {
            return "!";
        }
        const auto k_Value =
            !k_Exists && sources.Text(k_Path) ? Fs::weakly_canonical(k_Path, error) : Fs::canonical(k_Path, error);
        return error ? "!" : ProbePathBytes(k_Value);
    }
    case InputProbe::Kind::Equivalent:
    {
        const auto k_Other = ProbePath(probe.m_Other);
        const bool k_ExistsA = Fs::exists(k_Path, error);
        if (error)
        {
            return "#";
        }
        const bool k_ExistsB = Fs::exists(k_Other, error);
        if (error)
        {
            return "#";
        }
        if (k_ExistsA && k_ExistsB)
        {
            const bool k_Eq = Fs::equivalent(k_Path, k_Other, error);
            return error ? "#" : k_Flag(k_Eq);
        }
        const auto k_CanonA = Fs::weakly_canonical(k_Path, error);
        if (error)
        {
            return "#";
        }
        const auto k_CanonB = Fs::weakly_canonical(k_Other, error);
        return error ? "#" : k_Flag(k_CanonA == k_CanonB);
    }
    case InputProbe::Kind::WeaklyCanonical:
    case InputProbe::Kind::Directory:
    case InputProbe::Kind::DirListing:
        return EvaluateProbe(probe);
    }
    return "#";
}
auto Stamp(const std::string& path) -> std::optional<std::pair<uintmax_t, Fs::file_time_type>>
{
    std::error_code error;
    const auto k_Size = Fs::file_size(Fs::path(path), error);
    if (error)
    {
        return std::nullopt;
    }
    const auto k_Time = Fs::last_write_time(Fs::path(path), error);
    if (error)
    {
        return std::nullopt;
    }
    return std::pair{k_Size, k_Time};
}
auto Saturating(size_t a, size_t b) -> size_t
{
    return a > SIZE_MAX - b ? SIZE_MAX : a + b;
}
} // namespace

auto EditorProbeAnswer(const InputProbe& probe, const SourceProvider& sources) -> std::string
{
    return LoaderAnswer(probe, sources);
}

auto UnitOrigins(const Program& program, const SourceProvider& sources) -> std::vector<UnitOrigin>
{
    const auto k_Aliases = LoaderAliases(program);
    std::vector<UnitOrigin> origins;
    for (size_t i = 1; i < program.m_Units.size(); ++i)
    {
        const auto& unit = *program.m_Units[i];
        UnitOrigin origin;
        origin.m_Path = unit.m_Source->m_Path;
        // The loader's stamp around its read (equal before and after, size = the text's);
        // without one the stamp proves nothing (unstamped: the next edit runs full).
        if (!LoaderOverlay(k_Aliases, origin.m_Path, sources) && unit.m_Origin.m_DiskStamp)
        {
            origin.m_Stamped = true;
            origin.m_Size = unit.m_Origin.m_DiskStamp->m_Size;
            origin.m_Time = unit.m_Origin.m_DiskStamp->m_Time;
        }
        origins.push_back(std::move(origin));
    }
    return origins;
}

auto BaseBlocker(const Program& program, const std::vector<UnitOrigin>& origins, const SourceProvider& sources,
                 bool trustDisk) -> std::string
{
    if (program.m_Units.empty() || !program.m_Structures || !program.m_Enumerations)
    {
        return "unchecked";
    }
    if (origins.size() + 1 != program.m_Units.size())
    {
        return "origins";
    }
    for (size_t i = 1; i < program.m_Units.size(); ++i)
    {
        if (!program.m_Units[i]->m_Source->m_Diagnostics.empty())
        {
            return "import diagnostics";
        }
    }
    const auto k_Aliases = LoaderAliases(program);
    // D272: with the disk and the open-document set unchanged, every probe answers as before.
    // Repeat observations are common in import walks. Share identical
    // answers within this validation only. A conflicting result still fails.
    const auto k_Hash = [](const InputProbe* probe)
    {
        return std::hash<std::string>{}(probe->m_Path);
    };
    const auto k_Equal = [](const InputProbe* a, const InputProbe* b)
    {
        return *a == *b;
    };
    std::unordered_set<const InputProbe*, decltype(k_Hash), decltype(k_Equal)> seen;
    for (size_t i = 0; !trustDisk && i < program.m_InputsLog.size(); ++i)
    {
        const auto& probe = program.m_InputsLog[i];
        if (PollCancellationNonThrowing())
        {
            return "cancelled";
        }
        if (seen.insert(&probe).second && LoaderAnswer(probe, sources) != probe.m_Result)
        {
            return "inputs";
        }
    }
    for (size_t i = 1; i < program.m_Units.size(); ++i)
    {
        const auto& source = *program.m_Units[i]->m_Source;
        const auto& origin = origins[i - 1];
        if (origin.m_Path != source.m_Path)
        {
            return "origins";
        }
        if (const auto* open = LoaderOverlay(k_Aliases, source.m_Path, sources))
        {
            if (*open != source.m_Text)
            {
                return "import changed";
            }
            continue;
        }
        if (trustDisk && origin.m_Stamped)
        {
            continue; // D272: read from disk, which did not change
        }
        const auto k_Now = origin.m_Stamped ? Stamp(source.m_Path) : std::nullopt;
        if (!k_Now || k_Now->first != origin.m_Size || k_Now->second != origin.m_Time)
        {
            return "import changed";
        }
    }
    return {};
}

auto RootBlocker(const Program& program, const Module& module, const SourcePlan* plan, size_t rootBytes) -> std::string
{
    const auto& old = program.m_Units[0]->m_Module;
    if ((plan ? plan->m_EntryPackage + '.' + module.m_Name : module.m_Name) != old.m_Name)
    {
        return "module name";
    }
    if (module.m_Imports.size() != old.m_Imports.size())
    {
        return "imports";
    }
    std::set<std::string> aliases;
    for (size_t i = 0; i < module.m_Imports.size(); ++i)
    {
        // Changing an import into a re-export must run the loader's visibility checks.
        if (module.m_Imports[i].m_Path != old.m_Imports[i].m_Path ||
            module.m_Imports[i].m_Alias != old.m_Imports[i].m_Alias ||
            module.m_Imports[i].m_PublicSymbol != old.m_Imports[i].m_PublicSymbol)
        {
            return "imports";
        }
        aliases.insert(module.m_Imports[i].m_Alias);
    }
    // The loader reports a declaration an import alias takes (E0101, modules/import_walk.cc).
    const auto k_Clashes = [&](const auto& declarations)
    {
        return std::any_of(declarations.begin(), declarations.end(),
                           [&](const auto& declaration)
                           {
                               return aliases.contains(declaration.m_Name);
                           });
    };
    if (k_Clashes(module.m_Functions) || k_Clashes(module.m_Enumerations) || k_Clashes(module.m_Structures) ||
        k_Clashes(module.m_Constants) || k_Clashes(module.m_Aliases))
    {
        return "import name";
    }
    // D243: what the recheck starts from must leave a full check's room. The type names the
    // last full check spent (every recheck starts from them, over a reset table) stay below
    // half the new budget; the other units' result positions fit the new budget.
    size_t bytes = rootBytes;
    for (size_t i = 1; i < program.m_Units.size(); ++i)
    {
        bytes = Saturating(bytes, program.m_Units[i]->m_Source->m_Text.size());
    }
    const size_t k_PerByte = Program::k_TypeNameBytesPerSourceByte;
    const size_t k_Names =
        std::max(Program::k_MinimumTypeNameBudget, bytes > SIZE_MAX / k_PerByte ? SIZE_MAX : bytes * k_PerByte);
    if (program.m_TypeNameBytesFull > k_Names / 2)
    {
        return "type name budget";
    }
    if (program.m_AliasResultPositions == SIZE_MAX ||
        program.m_AliasResultPositions - std::min(program.m_AliasResultPositions, program.m_RootResultPositions) >
            std::max(Program::k_MinimumAliasResultBudget, bytes))
    {
        return "result budget";
    }
    return {};
}

void PrepareRoot(Source& source, Module& module, const SourcePlan* plan, const TargetDescription& target,
                 std::vector<Span>& inactiveSpans)
{
    SelectTarget(source, module, target, inactiveSpans);
    if (plan)
    {
        module.m_Name = plan->m_EntryPackage + '.' + module.m_Name;
    }
}

void PrepareRoot(Source& source, Module& module, const SourcePlan* plan, const struct BuildConfig& build,
                 std::vector<Span>& inactiveSpans)
{
    std::optional<BuildConfig> packageBuild;
    SelectTarget(source, module, build.ForPackage(plan ? plan->m_EntryPackage : std::string_view{}, packageBuild),
                 inactiveSpans);
    if (plan)
    {
        module.m_Name = plan->m_EntryPackage + '.' + module.m_Name;
    }
}

void InstallRoot(Program& program, Source& source, Module module, std::vector<Span> inactive)
{
    auto& unit = *program.m_Units[0];
    unit.m_Source = &source;
    unit.m_Module = std::move(module);
    unit.m_InactiveSpans = std::move(inactive);
    std::set<std::string> aliases;
    std::set<std::string> paths;
    for (const auto& import : unit.m_Module.m_Imports)
    {
        if (aliases.insert(import.m_Alias).second)
        {
            if (auto const k_Found = unit.m_ImportedSymbols.find(import.m_Alias);
                k_Found != unit.m_ImportedSymbols.end())
            {
                k_Found->second.m_ImportSpan = import.m_Span;
            }
        }
        if (paths.insert(import.m_Path).second)
        {
            if (auto const k_Found = unit.m_SymbolPaths.find(import.m_Path); k_Found != unit.m_SymbolPaths.end())
            {
                k_Found->second.m_ImportSpan = import.m_Span;
            }
        }
    }
}
} // namespace Agni
