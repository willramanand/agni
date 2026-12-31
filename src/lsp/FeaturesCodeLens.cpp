#include "lsp/FeaturesCodeLens.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "lsp/Documents.hpp"
#include "lsp/FeaturesTypeHierarchy.hpp"
#include "lsp/NavigationConformance.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Server.hpp"
#include "lsp/Workspace.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "protocol/Json.hpp"
#include "source/Span.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;

void InitCodeLensHook()
{
}

namespace
{
auto StripGenerics(const std::string& name) -> std::string
{
    const auto k_Angle = name.find('<');
    return k_Angle == std::string::npos ? name : name.substr(0, k_Angle);
}

auto CanonicalInterfaceKey(const Unit& unit, const Interface& interface) -> std::string
{
    if (!interface.m_ModuleName.empty())
    {
        return interface.m_ModuleName + "." + interface.m_Name;
    }
    if (!unit.m_Module.m_Name.empty())
    {
        return unit.m_Module.m_Name + "." + interface.m_Name;
    }
    return interface.m_Name;
}

auto FindUnitOwningInterface(const Program& program, const Interface* target) -> const Unit*
{
    if (!target)
    {
        return nullptr;
    }
    for (const auto& unit : program.m_Units)
    {
        if (!unit)
        {
            continue;
        }
        for (const auto& iface : unit->m_Module.m_Interfaces)
        {
            if (&iface == target)
            {
                return unit.get();
            }
        }
    }
    return nullptr;
}

auto MakeCommandLens(const LineIndex& lines, Span span, bool utf8, std::string title, std::string command,
                     Json arguments) -> Json
{
    return Json::Object()
        .Set("range", lines.Range(span, utf8))
        .Set("command", Json::Object()
                            .Set("title", Json::String(std::move(title)))
                            .Set("command", Json::String(std::move(command)))
                            .Set("arguments", std::move(arguments)));
}

auto CountLabel(size_t count, const char* singular, const char* plural) -> std::string
{
    return std::to_string(count) + " " + (count == 1 ? singular : plural);
}

auto ReferenceCountFromSources(const std::string& declKey, Span declSpan, const Analysis& rootAnalysis,
                               const std::map<std::string, Document>& openDocs, const WorkspaceIndex* workspace)
    -> size_t
{
    std::set<std::tuple<std::string, size_t, size_t>> seen;
    const auto k_Consider = [&](const std::string& fileKey, Span useSpan)
    {
        if (fileKey == declKey && useSpan.m_Start == declSpan.m_Start && useSpan.m_End == declSpan.m_End)
        {
            return;
        }
        seen.emplace(fileKey, useSpan.m_Start, useSpan.m_End);
    };
    const auto k_Id = DeclarationIdentity(declKey, declSpan);
    if (workspace)
    {
        if (const auto* sites = workspace->Sites(k_Id))
        {
            for (const auto& site : *sites)
            {
                if (!site.m_Declaration && site.m_File < workspace->m_Files.size())
                {
                    k_Consider(workspace->m_Files[site.m_File].m_Key, site.m_Span);
                }
            }
        }
    }
    std::map<std::string, std::string> keyCache;
    const auto k_KeyOf = [&](const std::string& path) -> const std::string&
    {
        auto it = keyCache.find(path);
        if (it == keyCache.end())
        {
            it = keyCache.emplace(path, PathKey(Fs::path(path))).first;
        }
        return it->second;
    };
    const auto k_ScanIndex = [&](const ResolutionIndex& index)
    {
        for (const auto& ref : index.m_References)
        {
            if (ref.m_Target.empty() || ref.m_Declaration.m_Start != declSpan.m_Start ||
                ref.m_Declaration.m_End != declSpan.m_End)
            {
                continue;
            }
            if (k_KeyOf(ref.m_Target) != declKey)
            {
                continue;
            }
            k_Consider(k_KeyOf(ref.m_File), ref.m_Span);
        }
    };
    k_ScanIndex(rootAnalysis.m_Index);
    for (const auto& [k_DocKey, k_Doc] : openDocs)
    {
        (void)k_DocKey;
        if (k_Doc.m_Analysis && k_Doc.m_Analysis.get() != &rootAnalysis &&
            k_Doc.m_Analysis->m_Version == k_Doc.m_Version)
        {
            k_ScanIndex(k_Doc.m_Analysis->m_Index);
        }
    }
    return seen.size();
}
} // namespace

auto Server::CodeLens(Document& document) -> Json
{
    auto lenses = Json::Array();
    auto* analysis = Current(document);
    if (!analysis || !analysis->m_Source || !analysis->m_Program || analysis->m_Program->m_Units.empty())
    {
        return lenses;
    }
    const auto& source = *analysis->m_Source;
    const LineIndex k_Lines(source.m_Text);
    const auto k_RootKey = PathKey(Fs::path(source.m_Path));
    const Unit* root = nullptr;
    for (const auto& unit : analysis->m_Program->m_Units)
    {
        if (unit && unit->m_Source && PathKey(Fs::path(unit->m_Source->m_Path)) == k_RootKey)
        {
            root = unit.get();
            break;
        }
    }
    if (!root)
    {
        root = analysis->m_Program->m_Units[0].get();
    }
    if (!root || !root->m_Source)
    {
        return lenses;
    }

    const auto k_Workspace = CurrentWorkspace();
    const auto k_ShowRefsArgs = [&](Span span) -> Json
    {
        return Json::Array().Push(Json::String(document.m_Uri)).Push(k_Lines.Position(span.m_Start, m_Utf8));
    };

    // Collect available checked programs for interface conformance/reference counts.
    std::vector<const Program*> programs;
    programs.push_back(&*analysis->m_Program);
    for (const auto& [k_DocKey, k_Doc] : m_Documents)
    {
        if (k_DocKey != k_RootKey && k_Doc.m_Analysis && k_Doc.m_Analysis->m_Program &&
            k_Doc.m_Analysis->m_Version == k_Doc.m_Version)
        {
            programs.push_back(&*k_Doc.m_Analysis->m_Program);
        }
    }

    // 1. Top-level functions, `main`, and `test` declarations.
    for (const auto& fn : root->m_Module.m_Functions)
    {
        if (fn.m_Closure || fn.m_Instance || fn.m_Placeholder || fn.m_Span.m_End <= fn.m_Span.m_Start)
        {
            continue;
        }
        if (fn.m_Test)
        {
            const Span k_Kw{fn.m_Span.m_Start, std::min(fn.m_Span.m_Start + 4, source.m_Text.size())};
            auto args = Json::Array().Push(Json::String(document.m_Uri)).Push(Json::String(fn.m_TestName));
            lenses.Push(MakeCommandLens(k_Lines, k_Kw, m_Utf8, "Run test", "agni.runTest", std::move(args)));
            continue;
        }
        if (!fn.m_DestructorTarget.empty() || fn.m_Name.find('.') != std::string::npos || fn.m_Name.starts_with('$'))
        {
            continue; // skip methods and destructors for top-level lenses
        }
        const auto k_Decl = Describe(*root, fn).m_Declaration;
        if (k_Decl.m_End <= k_Decl.m_Start)
        {
            continue;
        }
        if (fn.m_Name == "main")
        {
            auto args = Json::Array().Push(Json::String(document.m_Uri)).Push(Json::String("main"));
            lenses.Push(MakeCommandLens(k_Lines, k_Decl, m_Utf8, "Run main", "agni.runMain", std::move(args)));
        }
        const size_t k_Refs = ReferenceCountFromSources(k_RootKey, k_Decl, *analysis, m_Documents, k_Workspace.get());
        lenses.Push(MakeCommandLens(k_Lines, k_Decl, m_Utf8, CountLabel(k_Refs, "reference", "references"),
                                    "agni.showReferences", k_ShowRefsArgs(k_Decl)));
    }

    // 2. Top-level structs.
    for (const auto& structure : root->m_Module.m_Structures)
    {
        if (structure.m_Tuple || structure.m_Closure || structure.m_AsyncFn || structure.m_Placeholder ||
            structure.m_InstanceOf || structure.m_Name.starts_with('$'))
        {
            continue;
        }
        const auto k_Decl = StructureSelectionSpan(*root, structure);
        if (k_Decl.m_End <= k_Decl.m_Start)
        {
            continue;
        }
        const size_t k_Refs = ReferenceCountFromSources(k_RootKey, k_Decl, *analysis, m_Documents, k_Workspace.get());
        lenses.Push(MakeCommandLens(k_Lines, k_Decl, m_Utf8, CountLabel(k_Refs, "reference", "references"),
                                    "agni.showReferences", k_ShowRefsArgs(k_Decl)));
    }

    // 3. Top-level enums.
    for (const auto& enumeration : root->m_Module.m_Enumerations)
    {
        if (enumeration.m_Placeholder || enumeration.m_InstanceOf || enumeration.m_Name.starts_with('$'))
        {
            continue;
        }
        const auto k_Decl = EnumerationSelectionSpan(*root, enumeration);
        if (k_Decl.m_End <= k_Decl.m_Start)
        {
            continue;
        }
        const size_t k_Refs = ReferenceCountFromSources(k_RootKey, k_Decl, *analysis, m_Documents, k_Workspace.get());
        lenses.Push(MakeCommandLens(k_Lines, k_Decl, m_Utf8, CountLabel(k_Refs, "reference", "references"),
                                    "agni.showReferences", k_ShowRefsArgs(k_Decl)));
    }

    // 4. Top-level interfaces: reference count + implementation count.
    for (const auto& iface : root->m_Module.m_Interfaces)
    {
        if (iface.m_Placeholder || iface.m_Name.starts_with('$'))
        {
            continue;
        }
        const auto k_Decl = InterfaceSelectionSpan(*root, iface);
        if (k_Decl.m_End <= k_Decl.m_Start)
        {
            continue;
        }
        const auto k_Canonical = CanonicalInterfaceKey(*root, iface);
        std::set<std::string> implTargets;
        std::set<std::tuple<std::string, size_t, size_t>> refSites;

        for (const auto* program : programs)
        {
            for (const auto& [k_TargetIface, k_TargetName] : program->m_Conformances)
            {
                if (!k_TargetIface)
                {
                    continue;
                }
                if (const auto* home = FindUnitOwningInterface(*program, k_TargetIface);
                    home && CanonicalInterfaceKey(*home, *k_TargetIface) == k_Canonical)
                {
                    implTargets.insert("conf:" + StripGenerics(k_TargetName));
                }
            }
            for (const auto& unit : program->m_Units)
            {
                if (!unit || !unit->m_Source)
                {
                    continue;
                }
                const auto k_UnitKey = PathKey(Fs::path(unit->m_Source->m_Path));
                for (const auto& conf : unit->m_Module.m_Conformances)
                {
                    if (conf.m_Negated)
                    {
                        continue;
                    }
                    const auto [k_Iface, k_Home] =
                        InterfaceNamed(*program, *unit, StripGenerics(conf.m_InterfaceType.m_Name.Str()));
                    if (!k_Iface || !k_Home || CanonicalInterfaceKey(*k_Home, *k_Iface) != k_Canonical)
                    {
                        continue;
                    }
                    std::string implName =
                        conf.m_ResolvedTarget ? conf.m_ResolvedTarget->m_Name.Str() : conf.m_Target.m_Name.Str();
                    implName = StripGenerics(implName);
                    if (implName.find('.') == std::string::npos && !unit->m_Module.m_Name.empty())
                    {
                        std::string qualified;
                        qualified.reserve(unit->m_Module.m_Name.size() + 1 + implName.size());
                        qualified += unit->m_Module.m_Name;
                        qualified += '.';
                        qualified += implName;
                        implName = std::move(qualified);
                    }
                    implTargets.insert("conf:" + implName);
                    refSites.emplace(k_UnitKey, conf.m_InterfaceSpan.m_Start, conf.m_InterfaceSpan.m_End);
                }
                for (const auto& other : unit->m_Module.m_Interfaces)
                {
                    for (const auto& parent : other.m_Parents)
                    {
                        const Interface* pIface = parent.m_Resolved;
                        const Unit* pHome = FindUnitOwningInterface(*program, pIface);
                        if (!pIface)
                        {
                            std::tie(pIface, pHome) =
                                InterfaceNamed(*program, *unit, StripGenerics(parent.m_Type.m_Name.Str()));
                        }
                        if (pIface && pHome && CanonicalInterfaceKey(*pHome, *pIface) == k_Canonical)
                        {
                            implTargets.insert("iface:" + CanonicalInterfaceKey(*unit, other));
                            refSites.emplace(k_UnitKey, parent.m_Span.m_Start, parent.m_Span.m_End);
                        }
                    }
                }
                const auto k_ScanParams = [&](const std::vector<GenericParam>& params)
                {
                    for (const auto& gp : params)
                    {
                        for (const auto& [k_HomeUnit, k_BoundIface] : gp.m_Interfaces)
                        {
                            if (k_BoundIface && k_HomeUnit &&
                                CanonicalInterfaceKey(*k_HomeUnit, *k_BoundIface) == k_Canonical)
                            {
                                refSites.emplace(k_UnitKey, gp.m_Span.m_Start, gp.m_Span.m_End);
                            }
                        }
                    }
                };
                for (const auto& fn : unit->m_Module.m_Functions)
                {
                    k_ScanParams(fn.m_Generics);
                }
                for (const auto& s : unit->m_Module.m_Structures)
                {
                    k_ScanParams(s.m_Generics);
                }
                for (const auto& e : unit->m_Module.m_Enumerations)
                {
                    k_ScanParams(e.m_Generics);
                }
                for (const auto& ad : unit->m_Module.m_AssociatedDefinitions)
                {
                    if (ad.m_Interface)
                    {
                        const auto [k_Iface, k_Home] =
                            InterfaceNamed(*program, *unit, StripGenerics(ad.m_Interface->m_Name.Str()));
                        if (k_Iface && k_Home && CanonicalInterfaceKey(*k_Home, *k_Iface) == k_Canonical)
                        {
                            refSites.emplace(k_UnitKey, ad.m_Span.m_Start, ad.m_Span.m_End);
                        }
                    }
                }
            }
        }
        const size_t k_Refs =
            refSites.size() + ReferenceCountFromSources(k_RootKey, k_Decl, *analysis, m_Documents, k_Workspace.get());
        const size_t k_Impls = implTargets.size();
        lenses.Push(MakeCommandLens(k_Lines, k_Decl, m_Utf8, CountLabel(k_Refs, "reference", "references"),
                                    "agni.showReferences", k_ShowRefsArgs(k_Decl)));
        lenses.Push(MakeCommandLens(k_Lines, k_Decl, m_Utf8, CountLabel(k_Impls, "implementation", "implementations"),
                                    "agni.showImplementations", k_ShowRefsArgs(k_Decl)));
    }
    return lenses;
}
} // namespace Agni::Lsp
