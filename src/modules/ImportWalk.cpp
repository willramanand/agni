#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "analysis/ModuleAdmission.hpp"
#include "base/Cancellation.hpp"
#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "modules/EmbeddedInputs.hpp"
#include "modules/Loader.hpp"
#include "modules/SnapshotProvider.hpp"
#include "source/BodySkips.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"

namespace Agni::ModulesInternal
{

namespace
{
void FailRuleAndStop(Source& source, DiagnosticRules::Rule rule, Span span, std::string message, std::string operation,
                     std::string note, std::string place = {},
                     std::initializer_list<DiagnosticRules::LocalOrigin> origins = {})
{
    auto diagnostic =
        DiagnosticRules::Error(source, rule, span, std::move(message), std::move(operation), std::move(note));
    if (diagnostic.m_Facts)
    {
        auto& facts = *diagnostic.m_Facts;
        facts.m_Place = std::move(place);
        for (const auto& item : origins)
        {
            if (item.m_Span.m_Start < item.m_Span.m_End && item.m_Span.m_End <= source.m_Text.size())
            {
                facts.m_Origin.push_back({item.m_Role, source.Locate(item.m_Span), item.m_Message});
            }
        }
    }
    RecordFailure(source, std::move(diagnostic));
}

auto FindPublicFunctionSymbol(const Unit& importer, size_t depIdx, const Unit& depUnit, const std::string& name,
                              Span importSpan, Unit::ImportedSymbol& out) -> bool
{
    const auto& target = depUnit.m_Module;
    for (const auto& fn : target.m_Functions)
    {
        if (fn.m_Name != name)
        {
            continue;
        }
        if (!fn.m_PublicSymbol)
        {
            return false;
        }
        if (!importer.m_ShippedStd && target.IsStdOnly(name))
        {
            return false;
        }
        if (target.IsPkgOnly(name) && !SamePackage(importer, depUnit))
        {
            return false;
        }
        out = Unit::ImportedSymbol{Unit::ImportedSymbol::Kind::Function, depIdx, name, fn.m_Span, importSpan, false};
        return true;
    }
    if (const auto k_Found = depUnit.m_ImportedSymbols.find(name);
        k_Found != depUnit.m_ImportedSymbols.end() && k_Found->second.m_Reexported &&
        k_Found->second.m_Kind == Unit::ImportedSymbol::Kind::Function)
    {
        out = k_Found->second;
        out.m_ImportSpan = importSpan;
        out.m_Reexported = false;
        return true;
    }
    return false;
}
} // namespace

auto ModuleLoader::ResolveSymbol(Unit& unit, const Import& import, size_t dependency, const std::string& name,
                                 Unit::ImportedSymbol& out) -> bool
{
    const auto& target = m_Program.m_Units[dependency]->m_Module;
    std::optional<Unit::ImportedSymbol> result;
    const auto k_Find = [&](const auto& declarations, Unit::ImportedSymbol::Kind kind) -> bool
    {
        for (const auto& declaration : declarations)
        {
            if (declaration.m_Name == name)
            {
                if (!declaration.m_PublicSymbol)
                {
                    FailAndStop(*unit.m_Source, "E0111",
                                "imported symbol '" + ImportSpelling(import.m_Path) +
                                    "' is private; expose it with pub",
                                import.m_Span);
                    return false;
                }
                result = Unit::ImportedSymbol{kind,          dependency,           name, declaration.m_Span,
                                              import.m_Span, import.m_PublicSymbol};
            }
        }
        return true;
    };
    if (!k_Find(target.m_Structures, Unit::ImportedSymbol::Kind::Structure) ||
        !k_Find(target.m_Enumerations, Unit::ImportedSymbol::Kind::Enumeration) ||
        !k_Find(target.m_Functions, Unit::ImportedSymbol::Kind::Function) ||
        !k_Find(target.m_Constants, Unit::ImportedSymbol::Kind::Constant) ||
        !k_Find(target.m_Aliases, Unit::ImportedSymbol::Kind::Alias) ||
        !k_Find(target.m_Interfaces, Unit::ImportedSymbol::Kind::Interface))
    { // D733: `import std::ops::Add;`
        return false;
    }
    if (result && !unit.m_ShippedStd && target.IsStdOnly(name))
    {
        FailAndStop(*unit.m_Source, "E0111",
                    "imported symbol '" + ImportSpelling(import.m_Path) +
                        "' is std-internal (pub(std)); use the public std API",
                    import.m_Span);
        return false;
    }
    if (result && target.IsPkgOnly(name) && !SamePackage(unit, *m_Program.m_Units[dependency]))
    {
        FailAndStop(*unit.m_Source, "E0111",
                    "imported symbol '" + ImportSpelling(import.m_Path) +
                        "' is package-internal (pub(pkg)) in another package",
                    import.m_Span);
        return false;
    }
    else if (result && import.m_PublicSymbol && target.IsPkgOnly(name))
    {
        // A re-export would hand the item to other packages.
        FailAndStop(*unit.m_Source, "E0111",
                    "'" + ImportSpelling(import.m_Path) + "' is pub(pkg); a pub import cannot re-export it",
                    import.m_Span);
        return false;
    }
    if (!result)
    {
        // HX1.4 (H4.3): `import m::TICKS;` binds a `static` (not an `extern C`
        // global).
        for (const auto& global : target.m_Globals)
        {
            if (!global.m_IsStatic || global.m_Name != name)
            {
                continue;
            }
            if (!global.m_PublicSymbol)
            {
                FailAndStop(*unit.m_Source, "E0111",
                            "imported symbol '" + ImportSpelling(import.m_Path) + "' is private; expose it with pub",
                            import.m_Span);
                return false;
            }
            result = Unit::ImportedSymbol{Unit::ImportedSymbol::Kind::Static,
                                          dependency,
                                          name,
                                          global.m_Span,
                                          import.m_Span,
                                          import.m_PublicSymbol};
        }
    }
    if (!result)
    {
        // R5.3d: a `pub import` of the dependency re-exports the defining
        // declaration itself (same unit + name, never a copy); Follow() visited the
        // dependency first.
        const auto& bound = m_Program.m_Units[dependency]->m_ImportedSymbols;
        if (const auto k_Found = bound.find(name); k_Found != bound.end())
        {
            if (!k_Found->second.m_Reexported)
            {
                FailAndStop(*unit.m_Source, "E0110",
                            "module '" + target.m_Name + "' imports '" + name +
                                "' without re-exporting it; only 'pub import' "
                                "re-exports",
                            import.m_Span);
                return false;
            }
            result = k_Found->second;
            result->m_ImportSpan = import.m_Span;
            result->m_Reexported = import.m_PublicSymbol;
        }
    }
    if (!result)
    {
        FailAndStop(*unit.m_Source, "E0110",
                    "module '" + target.m_Name + "' declares no symbol '" + name +
                        "'; imports do not re-export other imports",
                    import.m_Span);
        return false;
    }
    out = std::move(*result);
    return true;
}

auto ModuleLoader::EnterUnit(size_t index) -> ModuleLoader::Frame
{
    const auto& unit = *m_Program.m_Units[index];
    Frame frame{index, std::make_unique<Introduced>(), 0, false};
    const auto k_Declarations = [&](const auto& members)
    {
        for (const auto& declaration : members)
        {
            frame.m_Introduced->emplace(declaration.m_Name,
                                        std::pair{declaration.m_Span, "declaration '" + declaration.m_Name + "'"});
        }
    };
    k_Declarations(unit.m_Module.m_Functions);
    k_Declarations(unit.m_Module.m_Enumerations);
    k_Declarations(unit.m_Module.m_Structures);
    k_Declarations(unit.m_Module.m_Constants);
    k_Declarations(unit.m_Module.m_Aliases);
    return frame;
}

auto ModuleLoader::Follow(Unit& unit, const Import& import, Introduced& introduced, std::vector<Frame>& stack,
                          bool& deferred) -> bool
{
    deferred = false;
    if (const auto k_Previous = introduced.find(import.m_Alias); k_Previous != introduced.end())
    {
        Diagnostic diagnostic{"E0101",
                              "import '" + ImportSpelling(import.m_Path) + "' introduces conflicting name '" +
                                  import.m_Alias + "'; use 'as Alias' or a qualified name",
                              import.m_Span, unit.m_Source->Locate(import.m_Span)};
        diagnostic.m_Related.push_back(
            {unit.m_Source->Locate(k_Previous->second.first), "conflicts with " + k_Previous->second.second});
        RecordFailure(*unit.m_Source, std::move(diagnostic));
        return false;
    }
    introduced.emplace(import.m_Alias, std::pair{import.m_Span, "import '" + ImportSpelling(import.m_Path) + "'"});
    if (import.m_Path == Type::k_StringViewPath)
    {
        // D780: `std::string::StringView` names the lang item in the leaf
        // (auto-loaded by the name), without loading std::string itself.
        unit.m_BuiltinTypes[import.m_Alias] = LangItem::StringView;
        return true;
    }
    if (import.m_Path == Type::k_CstrPath || import.m_Path == Type::k_WstrPath)
    {
        // SA.5 (D785): `std::ffi::CStr` / `WStr` name the lang items in the leaf
        // std::ffi::cstr (auto-loaded by the name), without loading std::ffi
        // itself.
        unit.m_BuiltinTypes[import.m_Alias] = import.m_Path == Type::k_CstrPath ? LangItem::CStr : LangItem::WStr;
        return true;
    }
    Request selected;
    if (!ResolveRequest(unit, import, import.m_Path, selected))
    {
        return false;
    }
    std::string member;
    std::optional<Request> secondaryParent;
    std::string secondaryMember;
    const auto k_SummaryHasVisibleFunction = [&](const Request& req, const ExportSummary& sum, const std::string& name)
    {
        const bool k_SamePkg =
            unit.m_ShippedStd == req.m_ShippedStd && (unit.m_ShippedStd || unit.m_PackageId == req.m_PackageId);
        return sum.m_PubOwnFunctions.contains(name) || (k_SamePkg && sum.m_PkgOnlyFunctions.contains(name)) ||
               (unit.m_ShippedStd && sum.m_StdOnlyFunctions.contains(name));
    };
    const auto k_RollbackUnits = [&](size_t before)
    {
        if (m_Program.m_Units.size() <= before)
        {
            return;
        }
        std::erase_if(m_Names,
                      [&](const auto& entry)
                      {
                          return entry.second >= before;
                      });
        m_Program.m_Units.erase(m_Program.m_Units.begin() + static_cast<ptrdiff_t>(before), m_Program.m_Units.end());
        m_Snapshots.Trim(m_Program.m_Units.size());
    };
    if (!selected.m_PackageEntry)
    {
        bool selectedAvailable = false;
        if (!Available(unit, import, selected, selectedAvailable))
        {
            return false;
        }
        if (!selectedAvailable)
        {
            const auto k_Dot = import.m_Path.find_last_of('.');
            if (k_Dot != std::string::npos)
            {
                Request parent;
                if (!ResolveRequest(unit, import, import.m_Path.substr(0, k_Dot), parent))
                {
                    return false;
                }
                bool parentAvailable = false;
                if (!Available(unit, import, parent, parentAvailable))
                {
                    return false;
                }
                if (parentAvailable || parent.m_PackageEntry)
                {
                    member = import.m_Path.substr(k_Dot + 1);
                    selected = std::move(parent);
                }
            }
        }
        else if (import.m_PublicSymbol)
        {
            const auto k_Dot = import.m_Path.find_last_of('.');
            if (k_Dot != std::string::npos)
            {
                Request parent;
                if (!ResolveRequest(unit, import, import.m_Path.substr(0, k_Dot), parent))
                {
                    return false;
                }
                bool parentAvailable = false;
                if (!Available(unit, import, parent, parentAvailable))
                {
                    return false;
                }
                if (parentAvailable || parent.m_PackageEntry)
                {
                    const std::string k_Candidate = import.m_Path.substr(k_Dot + 1);
                    bool parentExports = false;
                    if (const auto k_Loaded = m_Names.find(parent.m_Key); k_Loaded != m_Names.end())
                    {
                        const size_t k_Dep = k_Loaded->second;
                        if (!m_Active.contains(k_Dep))
                        {
                            const auto& parentUnit = *m_Program.m_Units[k_Dep];
                            const auto& pm = parentUnit.m_Module;
                            const auto k_HasPubDecl = [&](const auto& decls)
                            {
                                return std::ranges::any_of(
                                    decls,
                                    [&](const auto& d)
                                    {
                                        return d.m_Name == k_Candidate && d.m_PublicSymbol && !pm.IsStdOnly(d.m_Name) &&
                                               (!pm.IsPkgOnly(d.m_Name) || SamePackage(unit, parentUnit));
                                    });
                            };
                            parentExports = k_HasPubDecl(pm.m_Structures) || k_HasPubDecl(pm.m_Enumerations) ||
                                            k_HasPubDecl(pm.m_Functions) || k_HasPubDecl(pm.m_Constants) ||
                                            k_HasPubDecl(pm.m_Aliases) || k_HasPubDecl(pm.m_Interfaces) ||
                                            std::ranges::any_of(
                                                pm.m_Globals,
                                                [&](const auto& g)
                                                {
                                                    return g.m_IsStatic && g.m_Name == k_Candidate &&
                                                           g.m_PublicSymbol && !pm.IsStdOnly(g.m_Name) &&
                                                           (!pm.IsPkgOnly(g.m_Name) || SamePackage(unit, parentUnit));
                                                });
                            if (!parentExports)
                            {
                                if (const auto k_Sym = parentUnit.m_ImportedSymbols.find(k_Candidate);
                                    k_Sym != parentUnit.m_ImportedSymbols.end() && k_Sym->second.m_Reexported)
                                {
                                    parentExports = true;
                                }
                            }
                            if (!parentExports && !m_Complete.contains(k_Dep))
                            {
                                parentExports = std::ranges::any_of(pm.m_Imports,
                                                                    [&](const Import& candidate)
                                                                    {
                                                                        return candidate.m_Alias == k_Candidate &&
                                                                               candidate.m_PublicSymbol &&
                                                                               candidate.m_Path != import.m_Path;
                                                                    });
                            }
                        }
                    }
                    else if (const ExportSummary* sum = PeekExportSummary(parent, parent.m_PackageEntry);
                             sum && sum->m_Usable)
                    {
                        const bool k_SamePkg = unit.m_ShippedStd == parent.m_ShippedStd &&
                                               (unit.m_ShippedStd || unit.m_PackageId == parent.m_PackageId);
                        parentExports = sum->m_PubOwnDecls.contains(k_Candidate) ||
                                        (k_SamePkg && sum->m_PkgOnlyDecls.contains(k_Candidate));
                        if (!parentExports)
                        {
                            if (const auto k_ReIt = sum->m_PubReexports.find(k_Candidate);
                                k_ReIt != sum->m_PubReexports.end() && k_ReIt->second != import.m_Path)
                            {
                                parentExports = true;
                            }
                        }
                    }
                    if (parentExports)
                    {
                        member = k_Candidate;
                        selected = std::move(parent);
                    }
                }
            }
        }
        else
        {
            const auto k_Dot = import.m_Path.find_last_of('.');
            if (k_Dot != std::string::npos)
            {
                Request parent;
                if (!ResolveRequest(unit, import, import.m_Path.substr(0, k_Dot), parent))
                {
                    return false;
                }
                bool parentAvailable = false;
                if (!Available(unit, import, parent, parentAvailable))
                {
                    return false;
                }
                if (parentAvailable || parent.m_PackageEntry)
                {
                    const std::string k_Candidate = import.m_Path.substr(k_Dot + 1);
                    if (const auto k_Loaded = m_Names.find(parent.m_Key); k_Loaded != m_Names.end())
                    {
                        const size_t k_Dep = k_Loaded->second;
                        if (!m_Active.contains(k_Dep))
                        {
                            const auto& parentUnit = *m_Program.m_Units[k_Dep];
                            const auto& pm = parentUnit.m_Module;
                            const bool k_HasDeferredReexport =
                                !m_Complete.contains(k_Dep) &&
                                std::ranges::any_of(pm.m_Imports,
                                                    [&](const Import& candidate)
                                                    {
                                                        return candidate.m_Alias == k_Candidate &&
                                                               candidate.m_PublicSymbol &&
                                                               candidate.m_Path != import.m_Path;
                                                    });
                            if (k_HasDeferredReexport)
                            {
                                introduced.erase(import.m_Alias);
                                stack.push_back(EnterUnit(k_Dep));
                                deferred = true;
                                return true;
                            }
                            Unit::ImportedSymbol probe;
                            if (FindPublicFunctionSymbol(unit, k_Dep, parentUnit, k_Candidate, import.m_Span, probe))
                            {
                                secondaryParent = std::move(parent);
                                secondaryMember = k_Candidate;
                            }
                        }
                    }
                    else if (const ExportSummary* sum = PeekExportSummary(parent, parent.m_PackageEntry);
                             sum && sum->m_Usable)
                    {
                        const bool k_HasOwnFn = k_SummaryHasVisibleFunction(parent, *sum, k_Candidate);
                        const auto k_ReIt = sum->m_PubReexports.find(k_Candidate);
                        const bool k_HasReexport =
                            k_ReIt != sum->m_PubReexports.end() && k_ReIt->second != import.m_Path;
                        if (k_HasOwnFn || k_HasReexport)
                        {
                            secondaryParent = std::move(parent);
                            secondaryMember = k_Candidate;
                        }
                    }
                }
            }
        }
    }
    if (!member.empty())
    {
        Request routedReq;
        std::string routedSym;
        if (ResolveExportRoute(unit, selected, member, routedReq, routedSym))
        {
            size_t dependency = 0;
            if (!LoadUnit(unit, import, routedReq, dependency))
            {
                return false;
            }
            if (m_Active.contains(dependency))
            {
                FailAndStop(*unit.m_Source, "E0901",
                            "cyclic module imports are not implemented: '" + ImportSpelling(import.m_Path) + "'",
                            import.m_Span);
                return false;
            }
            Unit::ImportedSymbol imported;
            if (!ResolveSymbol(unit, import, dependency, routedSym, imported))
            {
                return false;
            }
            unit.m_ImportedSymbols.emplace(import.m_Alias, imported);
            unit.m_SymbolPaths.emplace(import.m_Path, std::move(imported));
            if (!m_Complete.contains(dependency))
            {
                stack.push_back(EnterUnit(dependency));
            }
            return true;
        }
    }
    size_t dependency = 0;
    if (!LoadUnit(unit, import, selected, dependency))
    {
        return false;
    }
    if (m_Active.contains(dependency))
    {
        FailAndStop(*unit.m_Source, "E0901",
                    "cyclic module imports are not implemented: '" + ImportSpelling(import.m_Path) + "'",
                    import.m_Span);
        return false;
    }
    if (member.empty() && import.m_PublicSymbol)
    {
        const auto k_Path = ImportSpelling(import.m_Path);
        FailRuleAndStop(*unit.m_Source, DiagnosticRules::k_ModuleReexport, import.m_Span,
                        "re-exporting module '" + k_Path +
                            "' is not implemented; re-export its items with "
                            "'pub import path::Item;'",
                        "reexport-module",
                        "Re-export each public item by name, for example `pub import " + k_Path +
                            "::Item;`. Use `Item` directly in place of the module-qualified "
                            "name.",
                        k_Path, {{"declaration", import.m_Span, "this public import names a whole module"}});
        return false;
    }
    if (!member.empty() && !m_Complete.contains(dependency))
    {
        const auto& imports = m_Program.m_Units[dependency]->m_Module.m_Imports;
        if (std::any_of(imports.begin(), imports.end(),
                        [&](const Import& candidate)
                        {
                            return candidate.m_Alias == member;
                        }))
        {
            // The dependency binds `member` by an import: resolve its imports first.
            introduced.erase(import.m_Alias);
            stack.push_back(EnterUnit(dependency));
            deferred = true;
            return true;
        }
    }
    if (member.empty())
    {
        if (const auto k_Existing = unit.m_ImportPaths.find(import.m_Path);
            k_Existing != unit.m_ImportPaths.end() && k_Existing->second != dependency)
        {
            FailAndStop(*unit.m_Source, "E0112", "one imported module path selects two identities", import.m_Span);
            return false;
        }
        std::optional<Unit::ImportedSymbol> boundSecondary;
        std::optional<size_t> extraDep;
        if (!secondaryMember.empty() && secondaryParent)
        {
            Request routedReq;
            std::string routedSym;
            if (ResolveExportRoute(unit, *secondaryParent, secondaryMember, routedReq, routedSym))
            {
                bool shouldLoad = false;
                if (const auto k_Loaded = m_Names.find(routedReq.m_Key); k_Loaded != m_Names.end())
                {
                    const size_t k_SymDep = k_Loaded->second;
                    Unit::ImportedSymbol probe;
                    shouldLoad = !m_Active.contains(k_SymDep) &&
                                 FindPublicFunctionSymbol(unit, k_SymDep, *m_Program.m_Units[k_SymDep], routedSym,
                                                          import.m_Span, probe);
                }
                else if (const ExportSummary* routedSum = PeekExportSummary(routedReq, routedReq.m_PackageEntry);
                         routedSum && routedSum->m_Usable)
                {
                    shouldLoad = k_SummaryHasVisibleFunction(routedReq, *routedSum, routedSym);
                }
                if (shouldLoad)
                {
                    const size_t k_BeforeSym = m_Program.m_Units.size();
                    size_t symDep = 0;
                    if (!LoadUnit(unit, import, routedReq, symDep))
                    {
                        return false;
                    }
                    Unit::ImportedSymbol imported;
                    if (!m_Active.contains(symDep) && FindPublicFunctionSymbol(unit, symDep, *m_Program.m_Units[symDep],
                                                                               routedSym, import.m_Span, imported))
                    {
                        boundSecondary = std::move(imported);
                        if (symDep != dependency && !m_Complete.contains(symDep))
                        {
                            extraDep = symDep;
                        }
                    }
                    else
                    {
                        k_RollbackUnits(k_BeforeSym);
                    }
                }
            }
            else
            {
                const size_t k_BeforeSym = m_Program.m_Units.size();
                size_t symDep = 0;
                if (!LoadUnit(unit, import, *secondaryParent, symDep))
                {
                    return false;
                }
                if (!m_Active.contains(symDep))
                {
                    const auto& symUnit = *m_Program.m_Units[symDep];
                    const bool k_HasDeferredReexport =
                        !m_Complete.contains(symDep) &&
                        std::ranges::any_of(symUnit.m_Module.m_Imports,
                                            [&](const Import& candidate)
                                            {
                                                return candidate.m_Alias == secondaryMember &&
                                                       candidate.m_PublicSymbol && candidate.m_Path != import.m_Path;
                                            });
                    if (k_HasDeferredReexport)
                    {
                        introduced.erase(import.m_Alias);
                        stack.push_back(EnterUnit(symDep));
                        deferred = true;
                        return true;
                    }
                    Unit::ImportedSymbol imported;
                    if (FindPublicFunctionSymbol(unit, symDep, symUnit, secondaryMember, import.m_Span, imported))
                    {
                        boundSecondary = std::move(imported);
                        if (symDep != dependency && !m_Complete.contains(symDep))
                        {
                            extraDep = symDep;
                        }
                    }
                    else
                    {
                        k_RollbackUnits(k_BeforeSym);
                    }
                }
                else
                {
                    k_RollbackUnits(k_BeforeSym);
                }
            }
        }
        unit.m_Imports[import.m_Alias] = dependency;
        unit.m_ImportPaths[import.m_Path] = dependency;
        if (boundSecondary)
        {
            unit.m_ImportedSymbols.emplace(import.m_Alias, *boundSecondary);
            unit.m_SymbolPaths.emplace(import.m_Path, std::move(*boundSecondary));
        }
        if (extraDep)
        {
            stack.push_back(EnterUnit(*extraDep));
        }
    }
    else
    {
        Unit::ImportedSymbol imported;
        if (!ResolveSymbol(unit, import, dependency, member, imported))
        {
            return false;
        }
        unit.m_ImportedSymbols.emplace(import.m_Alias, imported);
        unit.m_SymbolPaths.emplace(import.m_Path, std::move(imported));
    }
    if (!m_Complete.contains(dependency))
    {
        stack.push_back(EnterUnit(dependency));
    }
    return true;
}

void ModuleLoader::Forget(Unit& unit, const Import& import, size_t loaded, bool aliasTaken, bool symAliasTaken,
                          bool importPathTaken, bool symPathTaken)
{
    if (!aliasTaken)
    {
        unit.m_Imports.erase(import.m_Alias);
    }
    if (!importPathTaken)
    {
        unit.m_ImportPaths.erase(import.m_Path);
    }
    if (!symAliasTaken)
    {
        unit.m_ImportedSymbols.erase(import.m_Alias);
    }
    if (!symPathTaken)
    {
        unit.m_SymbolPaths.erase(import.m_Path);
    }
    std::erase_if(m_Names,
                  [&](const auto& entry)
                  {
                      return entry.second >= loaded;
                  });
    m_Program.m_Units.erase(m_Program.m_Units.begin() + static_cast<ptrdiff_t>(loaded), m_Program.m_Units.end());
    m_Snapshots.Trim(m_Program.m_Units.size());
}

auto ModuleLoader::VisitImports(size_t rootIndex) -> LoadOutcome
{
    if (m_Complete.contains(rootIndex))
    {
        return LoadOutcome::Ok;
    }
    std::vector<Frame> stack;
    stack.push_back(EnterUnit(rootIndex));
    while (!stack.empty())
    {
        if (PollCancellationNonThrowing())
        { // each module step (D212)
            return LoadOutcome::Cancelled;
        }
        auto& frame = stack.back();
        if (!frame.m_Started)
        {
            if (m_Complete.contains(frame.m_Index))
            {
                stack.pop_back();
                continue;
            }
            frame.m_Started = true;
            m_Active.insert(frame.m_Index);
        }
        auto& unit = *m_Program.m_Units[frame.m_Index];
        if (frame.m_Next == unit.m_Module.m_Imports.size())
        {
            const LoadOutcome k_Embeds = ResolveEmbeds(unit, m_Root, m_SourcePlan, m_Program.m_InputsLog);
            if (k_Embeds != LoadOutcome::Ok)
            {
                return k_Embeds;
            }
            m_Active.erase(frame.m_Index);
            m_Complete.insert(frame.m_Index);
            m_Program.m_Order.push_back(frame.m_Index);
            stack.pop_back();
            continue;
        }
        const auto& import = unit.m_Module.m_Imports[frame.m_Next++];
        // One recovery per import (D201); `frame` may move when Follow() queues a
        // visit.
        const size_t k_Loaded = m_Program.m_Units.size();
        const bool k_AliasTaken = unit.m_Imports.contains(import.m_Alias);
        const bool k_SymAliasTaken = unit.m_ImportedSymbols.contains(import.m_Alias);
        const bool k_ImportPathTaken = unit.m_ImportPaths.contains(import.m_Path);
        const bool k_SymPathTaken = unit.m_SymbolPaths.contains(import.m_Path);
        const size_t k_FrameIndex = stack.size() - 1;
        if (PollCancellationNonThrowing())
        {
            return LoadOutcome::Cancelled;
        }
        const auto k_Before = LastFailure().m_Count;
        bool deferred = false;
        const bool k_Followed = Follow(unit, import, *frame.m_Introduced, stack, deferred);
        bool fatalStop = false;
        if (!k_Followed)
        {
            const auto k_Mark = LastFailure();
            if (k_Mark.m_Count == k_Before || k_Mark.m_Source != unit.m_Source ||
                unit.m_Source->m_Diagnostics.empty() || unit.m_Source->m_Diagnostics.back().m_Code == "E0002")
            {
                fatalStop = true;
            }
            else if (const size_t k_Limit = ErrorLimit();
                     k_Limit != 0 && unit.m_Source->m_Diagnostics.size() >= k_Limit)
            {
                FailAndStop(*unit.m_Source, "E0002", ErrorLimitNote(k_Limit),
                            unit.m_Source->m_Diagnostics.back().m_Span);
                fatalStop = true;
            }
        }
        if (fatalStop && !k_Partial)
        {
            return LoadOutcome::Stopped;
        }
        if (!k_Followed)
        {
            Forget(unit, import, k_Loaded, k_AliasTaken, k_SymAliasTaken, k_ImportPathTaken, k_SymPathTaken);
        }
        else if (deferred)
        {
            --stack[k_FrameIndex].m_Next; // retried after the dependency's visit
        }
    }
    return LoadOutcome::Ok;
}

} // namespace Agni::ModulesInternal
