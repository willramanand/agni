#include "lsp/FeaturesTypeHierarchy.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "lsp/Documents.hpp"
#include "lsp/NavigationConformance.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Server.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "protocol/Json.hpp"
#include "source/PackageSpelling.hpp"
#include "source/Span.hpp"
#include "syntax/PathSpans.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;

void InitTypeHierarchyHook()
{
}

namespace
{
auto SafeSelection(Span extent, Span selection) -> Span
{
    if (selection.m_End > selection.m_Start && selection.m_Start >= extent.m_Start && selection.m_End <= extent.m_End)
    {
        return selection;
    }
    return extent;
}

auto StripGenerics(const std::string& name) -> std::string
{
    const auto k_Angle = name.find('<');
    return k_Angle == std::string::npos ? name : name.substr(0, k_Angle);
}

auto SameNominalTarget(const std::string& canonicalName, const std::string& candidate) -> bool
{
    if (canonicalName.empty() || candidate.empty())
    {
        return false;
    }
    if (canonicalName == candidate)
    {
        return true;
    }
    const auto k_BaseA = StripGenerics(canonicalName);
    const auto k_BaseB = StripGenerics(candidate);
    if (k_BaseA == k_BaseB)
    {
        return true;
    }
    const auto k_DotA = k_BaseA.rfind('.');
    const auto k_DotB = k_BaseB.rfind('.');
    if (k_DotA == std::string::npos && k_DotB != std::string::npos)
    {
        return k_BaseA == k_BaseB.substr(k_DotB + 1);
    }
    if (k_DotB == std::string::npos && k_DotA != std::string::npos)
    {
        return k_BaseB == k_BaseA.substr(k_DotA + 1);
    }
    return false;
}

auto IsUserVisibleStruct(const Structure& structure) -> bool
{
    return !structure.m_Name.empty() && !structure.m_Name.starts_with('$') && !structure.m_Tuple &&
           !structure.m_Closure && !structure.m_AsyncFn && !structure.m_Placeholder && !structure.m_InstanceOf;
}

auto IsUserVisibleEnum(const Enumeration& enumeration) -> bool
{
    return !enumeration.m_Name.empty() && !enumeration.m_Name.starts_with('$') && !enumeration.m_Placeholder &&
           !enumeration.m_InstanceOf;
}

auto IsUserVisibleInterface(const Interface& interface) -> bool
{
    return !interface.m_Name.empty() && !interface.m_Name.starts_with('$') && !interface.m_Placeholder;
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

auto CanonicalStructKey(const Unit& unit, const Structure& structure) -> std::string
{
    if (!structure.m_Type.m_Name.Empty())
    {
        return StripGenerics(structure.m_Type.m_Name.Str());
    }
    if (!structure.m_ModuleName.empty())
    {
        return structure.m_ModuleName + "." + structure.m_Name;
    }
    if (!unit.m_Module.m_Name.empty())
    {
        return unit.m_Module.m_Name + "." + structure.m_Name;
    }
    return structure.m_Name;
}

auto CanonicalEnumKey(const Unit& unit, const Enumeration& enumeration) -> std::string
{
    if (!enumeration.m_Type.m_Name.Empty())
    {
        return StripGenerics(enumeration.m_Type.m_Name.Str());
    }
    if (!enumeration.m_ModuleName.empty())
    {
        return enumeration.m_ModuleName + "." + enumeration.m_Name;
    }
    if (!unit.m_Module.m_Name.empty())
    {
        return unit.m_Module.m_Name + "." + enumeration.m_Name;
    }
    return enumeration.m_Name;
}

auto ContainsOffset(Span span, size_t offset) -> bool
{
    return span.m_End > span.m_Start && span.m_Start <= offset && offset <= span.m_End;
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

auto FindUnitByPathKey(const Program& program, const std::string& fileKey) -> const Unit*
{
    for (const auto& unit : program.m_Units)
    {
        if (unit && unit->m_Source && PathKey(Fs::path(unit->m_Source->m_Path)) == fileKey)
        {
            return unit.get();
        }
    }
    return nullptr;
}

struct TypeItemInfo
{
    std::string m_Name;
    int m_Kind = 0; // 23 = Struct, 10 = Enum, 11 = Interface
    std::string m_ModuleName;
    std::string m_Canonical;
    std::string m_FilePath;
    std::string m_FileKey;
    std::shared_ptr<const std::string> m_Text;
    Span m_Range;
    Span m_Selection;
};

auto MakeTypeHierarchyJson(const TypeItemInfo& info, const std::map<std::string, Document>& documents, bool utf8)
    -> Json
{
    auto uri = PathUri(Fs::path(info.m_FilePath));
    if (const auto k_Open = documents.find(info.m_FileKey); k_Open != documents.end())
    {
        uri = k_Open->second.m_Uri;
    }
    const LineIndex k_Lines(*info.m_Text);
    const auto k_SafeSel = SafeSelection(info.m_Range, info.m_Selection);
    auto data = Json::Object()
                    .Set("module", Json::String(info.m_ModuleName))
                    .Set("symbol", Json::String(info.m_Canonical))
                    .Set("kind", Json::Number(info.m_Kind));
    return Json::Object()
        .Set("name", Json::String(info.m_Name))
        .Set("kind", Json::Number(info.m_Kind))
        .Set("detail", Json::String(DisplayName(info.m_ModuleName)))
        .Set("uri", Json::String(std::move(uri)))
        .Set("range", k_Lines.Range(info.m_Range, utf8))
        .Set("selectionRange", k_Lines.Range(k_SafeSel, utf8))
        .Set("data", std::move(data));
}

auto InfoForStruct(const Unit& unit, const Structure& structure) -> TypeItemInfo
{
    TypeItemInfo info;
    info.m_Name = structure.m_Name;
    info.m_Kind = 23;
    info.m_ModuleName = unit.m_Module.m_Name;
    info.m_Canonical = CanonicalStructKey(unit, structure);
    info.m_FilePath = unit.m_Source->m_Path;
    info.m_FileKey = PathKey(Fs::path(info.m_FilePath));
    info.m_Text = std::make_shared<const std::string>(unit.m_Source->m_Text);
    info.m_Range = structure.m_Span;
    info.m_Selection = SafeSelection(structure.m_Span, StructureSelectionSpan(unit, structure));
    return info;
}

auto InfoForEnum(const Unit& unit, const Enumeration& enumeration) -> TypeItemInfo
{
    TypeItemInfo info;
    info.m_Name = enumeration.m_Name;
    info.m_Kind = 10;
    info.m_ModuleName = unit.m_Module.m_Name;
    info.m_Canonical = CanonicalEnumKey(unit, enumeration);
    info.m_FilePath = unit.m_Source->m_Path;
    info.m_FileKey = PathKey(Fs::path(info.m_FilePath));
    info.m_Text = std::make_shared<const std::string>(unit.m_Source->m_Text);
    info.m_Range = enumeration.m_Span;
    info.m_Selection = SafeSelection(enumeration.m_Span, EnumerationSelectionSpan(unit, enumeration));
    return info;
}

auto InfoForInterface(const Unit& unit, const Interface& interface) -> TypeItemInfo
{
    TypeItemInfo info;
    info.m_Name = interface.m_Name;
    info.m_Kind = 11;
    info.m_ModuleName = unit.m_Module.m_Name;
    info.m_Canonical = CanonicalInterfaceKey(unit, interface);
    info.m_FilePath = unit.m_Source->m_Path;
    info.m_FileKey = PathKey(Fs::path(info.m_FilePath));
    info.m_Text = std::make_shared<const std::string>(unit.m_Source->m_Text);
    info.m_Range = interface.m_Span;
    info.m_Selection = SafeSelection(interface.m_Span, InterfaceSelectionSpan(unit, interface));
    return info;
}

auto ResolveTypeTargetAt(const Program& program, const Unit& rootUnit, size_t offset,
                         const std::optional<SymbolReference>& resolved) -> std::optional<TypeItemInfo>
{
    // 1. Resolved struct or enum reference/declaration.
    if (resolved && !resolved->m_Target.empty() && resolved->m_Declaration.m_End > resolved->m_Declaration.m_Start &&
        (resolved->m_Kind == SymbolReference::Kind::Structure ||
         resolved->m_Kind == SymbolReference::Kind::Enumeration))
    {
        const auto k_TargetKey = PathKey(Fs::path(resolved->m_Target));
        if (const auto* owner = FindUnitByPathKey(program, k_TargetKey))
        {
            if (resolved->m_Kind == SymbolReference::Kind::Structure)
            {
                for (const auto& s : owner->m_Module.m_Structures)
                {
                    if (!IsUserVisibleStruct(s))
                    {
                        continue;
                    }
                    const auto k_Sel = StructureSelectionSpan(*owner, s);
                    if (k_Sel.m_Start == resolved->m_Declaration.m_Start &&
                        k_Sel.m_End == resolved->m_Declaration.m_End)
                    {
                        return InfoForStruct(*owner, s);
                    }
                }
            }
            else
            {
                for (const auto& e : owner->m_Module.m_Enumerations)
                {
                    if (!IsUserVisibleEnum(e))
                    {
                        continue;
                    }
                    const auto k_Sel = EnumerationSelectionSpan(*owner, e);
                    if (k_Sel.m_Start == resolved->m_Declaration.m_Start &&
                        k_Sel.m_End == resolved->m_Declaration.m_End)
                    {
                        return InfoForEnum(*owner, e);
                    }
                }
            }
        }
    }
    if (!rootUnit.m_Source)
    {
        return std::nullopt;
    }
    // 2. Direct interface declaration in root unit.
    for (const auto& iface : rootUnit.m_Module.m_Interfaces)
    {
        if (!IsUserVisibleInterface(iface))
        {
            continue;
        }
        const auto k_Sel = InterfaceSelectionSpan(rootUnit, iface);
        if (ContainsOffset(k_Sel, offset))
        {
            return InfoForInterface(rootUnit, iface);
        }
    }
    // 3. Direct struct/enum declaration in root unit (fallback).
    for (const auto& s : rootUnit.m_Module.m_Structures)
    {
        if (!IsUserVisibleStruct(s))
        {
            continue;
        }
        const auto k_Sel = StructureSelectionSpan(rootUnit, s);
        if (ContainsOffset(k_Sel, offset))
        {
            return InfoForStruct(rootUnit, s);
        }
    }
    for (const auto& e : rootUnit.m_Module.m_Enumerations)
    {
        if (!IsUserVisibleEnum(e))
        {
            continue;
        }
        const auto k_Sel = EnumerationSelectionSpan(rootUnit, e);
        if (ContainsOffset(k_Sel, offset))
        {
            return InfoForEnum(rootUnit, e);
        }
    }
    // 4. Interface reference inside a parent interface list (`interface Sub: Base`).
    for (const auto& iface : rootUnit.m_Module.m_Interfaces)
    {
        for (const auto& parent : iface.m_Parents)
        {
            if (!ContainsOffset(parent.m_Span, offset))
            {
                continue;
            }
            const Interface* target = parent.m_Resolved;
            const Unit* home = FindUnitOwningInterface(program, target);
            if (!target)
            {
                std::tie(target, home) = InterfaceNamed(program, rootUnit, StripGenerics(parent.m_Type.m_Name.Str()));
            }
            if (target && home && home->m_Source)
            {
                return InfoForInterface(*home, *target);
            }
        }
    }
    // 5. Interface reference in a conformance list or statement (`struct S impl I` / `T impl I;`).
    for (const auto& conf : rootUnit.m_Module.m_Conformances)
    {
        Span path = conf.m_InterfaceSpan;
        if (const auto k_Open = rootUnit.m_Source->m_Text.find('<', path.m_Start);
            k_Open != std::string::npos && k_Open < path.m_End)
        {
            path.m_End = k_Open;
        }
        if (ContainsOffset(path, offset))
        {
            const auto [k_Iface, k_Home] =
                InterfaceNamed(program, rootUnit, StripGenerics(conf.m_InterfaceType.m_Name.Str()));
            if (k_Iface && k_Home && k_Home->m_Source)
            {
                return InfoForInterface(*k_Home, *k_Iface);
            }
        }
    }
    // 6. Interface reference in generic parameter bounds (`fn f<T: I>(...)`, `struct S<T: I>`).
    const auto k_CheckBounds = [&](const std::vector<GenericParam>& params) -> std::optional<TypeItemInfo>
    {
        for (const auto& gp : params)
        {
            if (!ContainsOffset(gp.m_Span, offset))
            {
                continue;
            }
            for (const auto& [k_HomeUnit, k_BoundIface] : gp.m_Interfaces)
            {
                if (k_BoundIface && k_HomeUnit && k_HomeUnit->m_Source)
                {
                    const auto k_Pos = rootUnit.m_Source->m_Text.find(k_BoundIface->m_Name, gp.m_Span.m_Start);
                    if (k_Pos != std::string::npos && k_Pos < gp.m_Span.m_End &&
                        ContainsOffset({k_Pos, k_Pos + k_BoundIface->m_Name.size()}, offset))
                    {
                        return InfoForInterface(*k_HomeUnit, *k_BoundIface);
                    }
                }
            }
        }
        return std::nullopt;
    };
    for (const auto& fn : rootUnit.m_Module.m_Functions)
    {
        if (auto hit = k_CheckBounds(fn.m_Generics))
        {
            return hit;
        }
    }
    for (const auto& s : rootUnit.m_Module.m_Structures)
    {
        if (auto hit = k_CheckBounds(s.m_Generics))
        {
            return hit;
        }
    }
    for (const auto& e : rootUnit.m_Module.m_Enumerations)
    {
        if (auto hit = k_CheckBounds(e.m_Generics))
        {
            return hit;
        }
    }
    return std::nullopt;
}

auto FindNominalInProgram(const Program& program, const std::string& canonicalName) -> std::optional<TypeItemInfo>
{
    for (const auto& unit : program.m_Units)
    {
        if (!unit || !unit->m_Source)
        {
            continue;
        }
        for (const auto& s : unit->m_Module.m_Structures)
        {
            if (IsUserVisibleStruct(s) && SameNominalTarget(CanonicalStructKey(*unit, s), canonicalName))
            {
                return InfoForStruct(*unit, s);
            }
        }
        for (const auto& e : unit->m_Module.m_Enumerations)
        {
            if (IsUserVisibleEnum(e) && SameNominalTarget(CanonicalEnumKey(*unit, e), canonicalName))
            {
                return InfoForEnum(*unit, e);
            }
        }
    }
    return std::nullopt;
}

auto ConformanceMatchesInterface(const Program& program, const Unit& unit, const ConformanceDecl& conf,
                                 const std::string& targetCanonical) -> bool
{
    if (conf.m_Negated)
    {
        return false;
    }
    const auto [k_Iface, k_Home] = InterfaceNamed(program, unit, StripGenerics(conf.m_InterfaceType.m_Name.Str()));
    if (!k_Iface || !k_Home)
    {
        return false;
    }
    return CanonicalInterfaceKey(*k_Home, *k_Iface) == targetCanonical;
}

auto ConformanceMatchesNominal(const Unit& unit, const ConformanceDecl& conf, const std::string& targetCanonical,
                               int targetKind) -> bool
{
    if (conf.m_Negated)
    {
        return false;
    }
    if (!conf.m_Statement && conf.m_Owner)
    {
        if (targetKind == 23 && !conf.m_OwnerEnumeration && *conf.m_Owner < unit.m_Module.m_Structures.size())
        {
            return CanonicalStructKey(unit, unit.m_Module.m_Structures[*conf.m_Owner]) == targetCanonical;
        }
        if (targetKind == 10 && conf.m_OwnerEnumeration && *conf.m_Owner < unit.m_Module.m_Enumerations.size())
        {
            return CanonicalEnumKey(unit, unit.m_Module.m_Enumerations[*conf.m_Owner]) == targetCanonical;
        }
    }
    const std::string k_ConfTarget =
        conf.m_ResolvedTarget ? conf.m_ResolvedTarget->m_Name.Str() : conf.m_Target.m_Name.Str();
    return SameNominalTarget(k_ConfTarget, targetCanonical);
}
} // namespace

auto InterfaceSelectionSpan(const Unit& unit, const Interface& interface) -> Span
{
    if (!unit.m_Source)
    {
        return {};
    }
    const auto& text = unit.m_Source->m_Text;
    const auto k_Names = KeywordPath(text, interface.m_Span, "interface");
    if (!k_Names.empty())
    {
        return k_Names.front();
    }
    const auto k_Fallback = IdentifierSpan(text, interface.m_Span, interface.m_Name);
    return k_Fallback.m_End > k_Fallback.m_Start ? k_Fallback : interface.m_Span;
}

auto StructureSelectionSpan(const Unit& unit, const Structure& structure) -> Span
{
    if (!unit.m_Source)
    {
        return {};
    }
    const auto k_Decl = Describe(unit, structure).m_Declaration;
    if (k_Decl.m_End > k_Decl.m_Start)
    {
        return k_Decl;
    }
    const auto k_Names = KeywordPath(unit.m_Source->m_Text, structure.m_Span, "struct");
    return k_Names.empty() ? structure.m_Span : k_Names.front();
}

auto EnumerationSelectionSpan(const Unit& unit, const Enumeration& enumeration) -> Span
{
    if (!unit.m_Source)
    {
        return {};
    }
    const auto k_Decl = Describe(unit, enumeration).m_Declaration;
    if (k_Decl.m_End > k_Decl.m_Start)
    {
        return k_Decl;
    }
    const auto k_Names = KeywordPath(unit.m_Source->m_Text, enumeration.m_Span, "enum");
    return k_Names.empty() ? enumeration.m_Span : k_Names.front();
}

auto Server::PrepareTypeHierarchy(Document& document, const Json& params) -> Json
{
    auto* analysis = Current(document);
    if (!analysis || !analysis->m_Source || !analysis->m_Program || analysis->m_Program->m_Units.empty())
    {
        return {};
    }
    const LineIndex k_Here(analysis->m_Source->m_Text);
    const auto k_Offset = k_Here.Offset(params.Get("position"), m_Utf8);
    if (!k_Offset)
    {
        return {};
    }
    const auto k_Key = PathKey(Fs::path(analysis->m_Source->m_Path));
    const auto* rootUnit = FindUnitByPathKey(*analysis->m_Program, k_Key);
    if (!rootUnit)
    {
        rootUnit = analysis->m_Program->m_Units[0].get();
    }
    const auto k_Resolved = ResolveAt(*analysis, *k_Offset);
    const auto k_Target = ResolveTypeTargetAt(*analysis->m_Program, *rootUnit, *k_Offset, k_Resolved);
    if (!k_Target)
    {
        return {};
    }
    return Json::Array().Push(MakeTypeHierarchyJson(*k_Target, m_Documents, m_Utf8));
}

auto Server::TypeHierarchy(const Json& params, bool supertypes) -> Json
{
    auto result = Json::Array();
    const auto* item = params.Get("item");
    const auto k_Path = UriPath(*item->StringAt("uri"));
    if (!k_Path)
    {
        return result;
    }
    const auto k_ItemKey = PathKey(*k_Path);
    if (const auto k_Open = m_Documents.find(k_ItemKey); k_Open != m_Documents.end())
    {
        Current(k_Open->second);
    }

    // Gather all current analyzed programs from open documents.
    std::vector<const Analysis*> analyses;
    if (const auto k_Open = m_Documents.find(k_ItemKey);
        k_Open != m_Documents.end() && k_Open->second.m_Analysis && k_Open->second.m_Analysis->m_Program &&
        k_Open->second.m_Analysis->m_Version == k_Open->second.m_Version)
    {
        analyses.push_back(k_Open->second.m_Analysis.get());
    }
    for (const auto& [k_DocKey, k_Doc] : m_Documents)
    {
        if (k_DocKey != k_ItemKey && k_Doc.m_Analysis && k_Doc.m_Analysis->m_Program &&
            k_Doc.m_Analysis->m_Version == k_Doc.m_Version)
        {
            analyses.push_back(k_Doc.m_Analysis.get());
        }
    }
    if (analyses.empty())
    {
        return result;
    }

    // Re-resolve the subject from uri + selectionRange.start (never blindly trust `data`).
    std::optional<TypeItemInfo> subject;
    for (const auto* analysis : analyses)
    {
        const auto* unit = FindUnitByPathKey(*analysis->m_Program, k_ItemKey);
        if (!unit || !unit->m_Source)
        {
            continue;
        }
        const auto k_At = LineIndex(unit->m_Source->m_Text).Offset(item->Get("selectionRange")->Get("start"), m_Utf8);
        if (!k_At)
        {
            continue;
        }
        subject = ResolveTypeTargetAt(*analysis->m_Program, *unit, *k_At, std::nullopt);
        if (subject)
        {
            break;
        }
    }
    if (!subject)
    {
        return result;
    }

    std::vector<TypeItemInfo> found;
    std::set<std::tuple<std::string, size_t, size_t>> seen;
    const auto k_Add = [&](TypeItemInfo info)
    {
        if (info.m_Range.m_End <= info.m_Range.m_Start)
        {
            return;
        }
        if (info.m_FileKey == subject->m_FileKey && info.m_Selection.m_Start == subject->m_Selection.m_Start &&
            info.m_Selection.m_End == subject->m_Selection.m_End)
        {
            return;
        }
        if (seen.emplace(info.m_FileKey, info.m_Selection.m_Start, info.m_Selection.m_End).second)
        {
            found.push_back(std::move(info));
        }
    };

    if (supertypes)
    {
        for (const auto* analysis : analyses)
        {
            const auto& program = *analysis->m_Program;
            if (subject->m_Kind == 11)
            {
                // Interface -> parent interfaces.
                for (const auto& unit : program.m_Units)
                {
                    if (!unit || !unit->m_Source)
                    {
                        continue;
                    }
                    for (const auto& iface : unit->m_Module.m_Interfaces)
                    {
                        if (CanonicalInterfaceKey(*unit, iface) != subject->m_Canonical)
                        {
                            continue;
                        }
                        for (const auto& parent : iface.m_Parents)
                        {
                            const Interface* pIface = parent.m_Resolved;
                            const Unit* pHome = FindUnitOwningInterface(program, pIface);
                            if (!pIface)
                            {
                                std::tie(pIface, pHome) =
                                    InterfaceNamed(program, *unit, StripGenerics(parent.m_Type.m_Name.Str()));
                            }
                            if (pIface && pHome && pHome->m_Source)
                            {
                                k_Add(InfoForInterface(*pHome, *pIface));
                            }
                        }
                    }
                }
            }
            else
            {
                // Struct / Enum -> conformed interfaces.
                for (const auto& [k_Iface, k_TargetName] : program.m_Conformances)
                {
                    if (!k_Iface || !SameNominalTarget(k_TargetName, subject->m_Canonical))
                    {
                        continue;
                    }
                    if (const auto* home = FindUnitOwningInterface(program, k_Iface); home && home->m_Source)
                    {
                        k_Add(InfoForInterface(*home, *k_Iface));
                    }
                }
                for (const auto& unit : program.m_Units)
                {
                    if (!unit || !unit->m_Source)
                    {
                        continue;
                    }
                    for (const auto& conf : unit->m_Module.m_Conformances)
                    {
                        if (!ConformanceMatchesNominal(*unit, conf, subject->m_Canonical, subject->m_Kind))
                        {
                            continue;
                        }
                        const auto [k_Iface, k_Home] =
                            InterfaceNamed(program, *unit, StripGenerics(conf.m_InterfaceType.m_Name.Str()));
                        if (k_Iface && k_Home && k_Home->m_Source)
                        {
                            k_Add(InfoForInterface(*k_Home, *k_Iface));
                        }
                    }
                }
            }
        }
    }
    else if (subject->m_Kind == 11)
    {
        // Subtypes of an interface: conforming structs, enums, and sub-interfaces.
        for (const auto* analysis : analyses)
        {
            const auto& program = *analysis->m_Program;
            for (const auto& [k_Iface, k_TargetName] : program.m_Conformances)
            {
                if (!k_Iface)
                {
                    continue;
                }
                const auto* home = FindUnitOwningInterface(program, k_Iface);
                if (!home || CanonicalInterfaceKey(*home, *k_Iface) != subject->m_Canonical)
                {
                    continue;
                }
                if (auto info = FindNominalInProgram(program, k_TargetName))
                {
                    k_Add(std::move(*info));
                }
            }
            for (const auto& unit : program.m_Units)
            {
                if (!unit || !unit->m_Source)
                {
                    continue;
                }
                for (const auto& conf : unit->m_Module.m_Conformances)
                {
                    if (!ConformanceMatchesInterface(program, *unit, conf, subject->m_Canonical))
                    {
                        continue;
                    }
                    if (!conf.m_Statement && conf.m_Owner)
                    {
                        if (!conf.m_OwnerEnumeration && *conf.m_Owner < unit->m_Module.m_Structures.size())
                        {
                            const auto& s = unit->m_Module.m_Structures[*conf.m_Owner];
                            if (IsUserVisibleStruct(s))
                            {
                                k_Add(InfoForStruct(*unit, s));
                            }
                            continue;
                        }
                        if (conf.m_OwnerEnumeration && *conf.m_Owner < unit->m_Module.m_Enumerations.size())
                        {
                            const auto& e = unit->m_Module.m_Enumerations[*conf.m_Owner];
                            if (IsUserVisibleEnum(e))
                            {
                                k_Add(InfoForEnum(*unit, e));
                            }
                            continue;
                        }
                    }
                    const std::string k_TargetName =
                        conf.m_ResolvedTarget ? conf.m_ResolvedTarget->m_Name.Str() : conf.m_Target.m_Name.Str();
                    if (auto info = FindNominalInProgram(program, k_TargetName))
                    {
                        k_Add(std::move(*info));
                    }
                }
                for (const auto& iface : unit->m_Module.m_Interfaces)
                {
                    if (!IsUserVisibleInterface(iface))
                    {
                        continue;
                    }
                    for (const auto& parent : iface.m_Parents)
                    {
                        const Interface* pIface = parent.m_Resolved;
                        const Unit* pHome = FindUnitOwningInterface(program, pIface);
                        if (!pIface)
                        {
                            std::tie(pIface, pHome) =
                                InterfaceNamed(program, *unit, StripGenerics(parent.m_Type.m_Name.Str()));
                        }
                        if (pIface && pHome && CanonicalInterfaceKey(*pHome, *pIface) == subject->m_Canonical)
                        {
                            k_Add(InfoForInterface(*unit, iface));
                            break;
                        }
                    }
                }
            }
        }
    }

    std::sort(found.begin(), found.end(),
              [](const TypeItemInfo& a, const TypeItemInfo& b)
              {
                  return std::tie(a.m_Kind, a.m_Name, a.m_FileKey, a.m_Selection.m_Start) <
                         std::tie(b.m_Kind, b.m_Name, b.m_FileKey, b.m_Selection.m_Start);
              });
    for (const auto& info : found)
    {
        result.Push(MakeTypeHierarchyJson(info, m_Documents, m_Utf8));
    }
    return result;
}
} // namespace Agni::Lsp
