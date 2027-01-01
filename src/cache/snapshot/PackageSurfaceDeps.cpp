#include "cache/snapshot/PackageSurfaceInternal.hpp"
#include "cache/snapshot/PackageSurface.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"

namespace Agni
{

using SnapshotInternal::FnContributesInlineBody;

namespace
{

auto IfaceHasDefaultParam(const Interface& iface) -> bool
{
    return std::any_of(iface.m_Requirements.begin(), iface.m_Requirements.end(),
                       [](const Function& req)
                       {
                           return std::any_of(req.m_Parameters.begin(), req.m_Parameters.end(),
                                              [](const Parameter& p)
                                              {
                                                  return p.m_HasDefault;
                                              });
                       });
}

void ScanAstDeps(const Expr& e, const std::unordered_map<std::string, std::string>& modToPkg,
                 const std::unordered_map<std::string, std::string>& nominalToPkg,
                 const std::unordered_map<std::string, std::pair<std::string, uint8_t>>& linkToPkgMask,
                 std::string_view selfPkg, std::unordered_map<std::string, uint8_t>& masks);

void ScanTypeDeps(const Type& t, const std::unordered_map<std::string, std::string>& nominalToPkg,
                  std::string_view selfPkg, std::unordered_map<std::string, uint8_t>& masks, bool byValue)
{
    const auto k_NotePkg = [&](std::string_view pkg, uint8_t bits)
    {
        if (!pkg.empty() && pkg != selfPkg)
        {
            masks[std::string(pkg)] |= bits;
        }
    };
    if (!t.m_Name.Empty())
    {
        if (const auto k_It = nominalToPkg.find(t.m_Name.Str()); k_It != nominalToPkg.end())
        {
            // Capability markers, destructors, and cap formulas live in BorrowExport.
            uint8_t bits = static_cast<uint8_t>(static_cast<uint32_t>(SurfaceFacetMask(SurfaceFacet::Decl)) |
                                                static_cast<uint32_t>(SurfaceFacetMask(SurfaceFacet::BorrowExport)));
            if (byValue)
            {
                bits = static_cast<uint8_t>(static_cast<uint32_t>(bits) |
                                            static_cast<uint32_t>(SurfaceFacetMask(SurfaceFacet::Layout)));
            }
            if (t.m_Traits && t.m_Traits->m_Parametric)
            {
                bits = static_cast<uint8_t>(static_cast<uint32_t>(bits) |
                                            static_cast<uint32_t>(SurfaceFacetMask(SurfaceFacet::Inline)));
            }
            k_NotePkg(k_It->second, bits);
        }
    }
    const bool k_ElemByValue = byValue && !t.Reference() && t.m_Form != Type::Form::Pointer;
    if (t.m_Element)
    {
        ScanTypeDeps(*t.m_Element, nominalToPkg, selfPkg, masks, k_ElemByValue);
    }
    if (t.m_Error)
    {
        ScanTypeDeps(*t.m_Error, nominalToPkg, selfPkg, masks, k_ElemByValue);
    }
    if (t.m_Args)
    {
        for (const auto& a : *t.m_Args)
        {
            ScanTypeDeps(a.m_Type, nominalToPkg, selfPkg, masks, true);
        }
    }
    if (t.m_Params)
    {
        for (const auto& p : *t.m_Params)
        {
            ScanTypeDeps(p, nominalToPkg, selfPkg, masks, true);
        }
    }
}

void ScanStmtDeps(const Stmt& s, const std::unordered_map<std::string, std::string>& modToPkg,
                  const std::unordered_map<std::string, std::string>& nominalToPkg,
                  const std::unordered_map<std::string, std::pair<std::string, uint8_t>>& linkToPkgMask,
                  std::string_view selfPkg, std::unordered_map<std::string, uint8_t>& masks)
{
    if (s.m_Annotation)
    {
        ScanTypeDeps(*s.m_Annotation, nominalToPkg, selfPkg, masks, true);
    }
    ScanTypeDeps(s.m_Type, nominalToPkg, selfPkg, masks, true);
    if (s.m_Expr)
    {
        ScanAstDeps(*s.m_Expr, modToPkg, nominalToPkg, linkToPkgMask, selfPkg, masks);
    }
    if (s.m_Condition)
    {
        ScanAstDeps(*s.m_Condition, modToPkg, nominalToPkg, linkToPkgMask, selfPkg, masks);
    }
    if (s.m_Place)
    {
        ScanAstDeps(*s.m_Place, modToPkg, nominalToPkg, linkToPkgMask, selfPkg, masks);
    }
    for (const auto& st : s.m_Statements)
    {
        if (st)
        {
            ScanStmtDeps(*st, modToPkg, nominalToPkg, linkToPkgMask, selfPkg, masks);
        }
    }
    if (s.m_Body)
    {
        ScanStmtDeps(*s.m_Body, modToPkg, nominalToPkg, linkToPkgMask, selfPkg, masks);
    }
    if (s.m_Otherwise)
    {
        ScanStmtDeps(*s.m_Otherwise, modToPkg, nominalToPkg, linkToPkgMask, selfPkg, masks);
    }
    if (s.m_Init)
    {
        ScanStmtDeps(*s.m_Init, modToPkg, nominalToPkg, linkToPkgMask, selfPkg, masks);
    }
    if (s.m_Increment)
    {
        ScanStmtDeps(*s.m_Increment, modToPkg, nominalToPkg, linkToPkgMask, selfPkg, masks);
    }
}

void ScanAstDeps(const Expr& e, const std::unordered_map<std::string, std::string>& modToPkg,
                 const std::unordered_map<std::string, std::string>& nominalToPkg,
                 const std::unordered_map<std::string, std::pair<std::string, uint8_t>>& linkToPkgMask,
                 std::string_view selfPkg, std::unordered_map<std::string, uint8_t>& masks)
{
    ScanTypeDeps(e.m_Type, nominalToPkg, selfPkg, masks, e.m_IsPlace || e.m_LayoutQuery);
    if (e.m_CastType.Present())
    {
        ScanTypeDeps(e.m_CastType.Get(), nominalToPkg, selfPkg, masks, true);
    }
    if (e.m_TypeArgs)
    {
        for (const auto& ta : *e.m_TypeArgs)
        {
            ScanTypeDeps(ta.m_Type, nominalToPkg, selfPkg, masks, true);
        }
    }
    if (e.m_LayoutQuery && !e.m_Type.m_Name.Empty())
    {
        if (const auto k_It = nominalToPkg.find(e.m_Type.m_Name.Str());
            k_It != nominalToPkg.end() && k_It->second != selfPkg)
        {
            masks[k_It->second] |= SurfaceFacetMask(SurfaceFacet::Layout);
        }
    }
    // Resolved link names cover qualified constant/static reads and function values, not only calls.
    if (!e.m_LinkName.Empty())
    {
        if (const auto k_Lit = linkToPkgMask.find(e.m_LinkName);
            k_Lit != linkToPkgMask.end() && k_Lit->second.first != selfPkg)
        {
            masks[k_Lit->second.first] |= k_Lit->second.second;
        }
    }
    if (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall)
    {
        if (!e.m_Type.m_Name.Empty())
        {
            if (const auto k_It = nominalToPkg.find(e.m_Type.m_Name.Str());
                k_It != nominalToPkg.end() && k_It->second != selfPkg)
            {
                masks[k_It->second] |= SurfaceFacetMask(SurfaceFacet::BorrowExport);
            }
        }
        if (e.m_InstanceCall && e.m_InstanceCall->m_Generic && !e.m_InstanceCall->m_Generic->m_LinkName.empty())
        {
            if (const auto k_Lit = linkToPkgMask.find(e.m_InstanceCall->m_Generic->m_LinkName);
                k_Lit != linkToPkgMask.end() && k_Lit->second.first != selfPkg)
            {
                masks[k_Lit->second.first] |=
                    static_cast<uint8_t>(static_cast<uint32_t>(SurfaceFacetMask(SurfaceFacet::Decl)) |
                                         static_cast<uint32_t>(SurfaceFacetMask(SurfaceFacet::BorrowExport)) |
                                         static_cast<uint32_t>(SurfaceFacetMask(SurfaceFacet::Inline)));
            }
        }
        if (e.m_BoundInterface && !e.m_BoundInterface->m_ModuleName.empty())
        {
            if (const auto k_Mit = modToPkg.find(e.m_BoundInterface->m_ModuleName);
                k_Mit != modToPkg.end() && k_Mit->second != selfPkg)
            {
                uint8_t ifaceBits =
                    static_cast<uint8_t>(static_cast<uint32_t>(SurfaceFacetMask(SurfaceFacet::Decl)) |
                                         static_cast<uint32_t>(SurfaceFacetMask(SurfaceFacet::BorrowExport)));
                if (IfaceHasDefaultParam(*e.m_BoundInterface))
                {
                    ifaceBits = static_cast<uint8_t>(static_cast<uint32_t>(ifaceBits) |
                                                     static_cast<uint32_t>(SurfaceFacetMask(SurfaceFacet::Inline)));
                }
                masks[k_Mit->second] |= ifaceBits;
            }
        }
        if (e.m_DynInterface && !e.m_DynInterface->m_ModuleName.empty())
        {
            if (const auto k_Mit = modToPkg.find(e.m_DynInterface->m_ModuleName);
                k_Mit != modToPkg.end() && k_Mit->second != selfPkg)
            {
                uint8_t ifaceBits =
                    static_cast<uint8_t>(static_cast<uint32_t>(SurfaceFacetMask(SurfaceFacet::Decl)) |
                                         static_cast<uint32_t>(SurfaceFacetMask(SurfaceFacet::BorrowExport)));
                if (IfaceHasDefaultParam(*e.m_DynInterface))
                {
                    ifaceBits = static_cast<uint8_t>(static_cast<uint32_t>(ifaceBits) |
                                                     static_cast<uint32_t>(SurfaceFacetMask(SurfaceFacet::Inline)));
                }
                masks[k_Mit->second] |= ifaceBits;
            }
        }
    }
    for (const auto& a : e.m_Args)
    {
        if (a)
        {
            ScanAstDeps(*a, modToPkg, nominalToPkg, linkToPkgMask, selfPkg, masks);
        }
    }
    if (e.m_Count)
    {
        ScanAstDeps(*e.m_Count, modToPkg, nominalToPkg, linkToPkgMask, selfPkg, masks);
    }
    if (e.m_UpdateBase)
    {
        ScanAstDeps(*e.m_UpdateBase, modToPkg, nominalToPkg, linkToPkgMask, selfPkg, masks);
    }
    for (const auto& arm : e.m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        for (const auto& t : arm->m_Types)
        {
            ScanTypeDeps(t, nominalToPkg, selfPkg, masks, true);
        }
        for (const auto& vp : arm->m_Values)
        {
            if (vp.m_Low)
            {
                ScanAstDeps(*vp.m_Low, modToPkg, nominalToPkg, linkToPkgMask, selfPkg, masks);
            }
            if (vp.m_High)
            {
                ScanAstDeps(*vp.m_High, modToPkg, nominalToPkg, linkToPkgMask, selfPkg, masks);
            }
        }
        if (arm->m_Guard)
        {
            ScanAstDeps(*arm->m_Guard, modToPkg, nominalToPkg, linkToPkgMask, selfPkg, masks);
        }
        if (arm->m_Expr)
        {
            ScanAstDeps(*arm->m_Expr, modToPkg, nominalToPkg, linkToPkgMask, selfPkg, masks);
        }
        if (arm->m_Body)
        {
            ScanStmtDeps(*arm->m_Body, modToPkg, nominalToPkg, linkToPkgMask, selfPkg, masks);
        }
    }
}

auto FnContributesInlineOrDefault(const Function& f) -> bool
{
    return FnContributesInlineBody(f) || std::any_of(f.m_Parameters.begin(), f.m_Parameters.end(),
                                                     [](const Parameter& p)
                                                     {
                                                         return p.m_HasDefault;
                                                     });
}

} // namespace

auto ComputePackageSnapshotDeps(
    const Program& program, std::string_view packageId,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstreamStates,
    const std::unordered_map<std::string, Digest>& upstreamSurfaceKeys)
    -> std::optional<std::vector<PackageSnapshotDep>>
{
    std::unordered_map<std::string, std::string> modToPkg;
    std::unordered_map<std::string, std::string> nominalToPkg;
    std::unordered_map<std::string, const Function*> exportedFns;
    std::unordered_map<std::string, std::pair<std::string, uint8_t>> linkToPkgMask;
    std::unordered_map<std::string, const Module*> modByName;
    const auto k_RecordLink = [&](const std::string& linkName, const std::string& pkgId, uint8_t mask)
    {
        if (linkName.empty())
        {
            return;
        }
        const auto [k_It, k_Inserted] = linkToPkgMask.emplace(linkName, std::pair{pkgId, mask});
        if (!k_Inserted && k_It->second.first == pkgId)
        {
            k_It->second.second =
                static_cast<uint8_t>(static_cast<uint32_t>(k_It->second.second) | static_cast<uint32_t>(mask));
        }
    };
    const uint8_t k_DeclMask = SurfaceFacetMask(SurfaceFacet::Decl);
    const uint8_t k_DeclBorrowMask = static_cast<uint8_t>(
        static_cast<uint32_t>(k_DeclMask) | static_cast<uint32_t>(SurfaceFacetMask(SurfaceFacet::BorrowExport)));
    const uint8_t k_DeclInlineMask = static_cast<uint8_t>(
        static_cast<uint32_t>(k_DeclMask) | static_cast<uint32_t>(SurfaceFacetMask(SurfaceFacet::Inline)));
    for (const auto& u : program.m_Units)
    {
        if (!u || u->m_ShippedStd || u->m_PackageId.empty())
        {
            continue;
        }
        modToPkg.emplace(u->m_Module.m_Name, u->m_PackageId);
        modByName.emplace(u->m_Module.m_Name, &u->m_Module);
        for (const auto& s : u->m_Module.m_Structures)
        {
            if (!s.m_Type.m_Name.Empty())
            {
                nominalToPkg.emplace(s.m_Type.m_Name.Str(), u->m_PackageId);
            }
        }
        for (const auto& e : u->m_Module.m_Enumerations)
        {
            if (!e.m_Type.m_Name.Empty())
            {
                nominalToPkg.emplace(e.m_Type.m_Name.Str(), u->m_PackageId);
            }
        }
        for (const auto& f : u->m_Module.m_Functions)
        {
            exportedFns.emplace(u->m_Module.m_Name + "::" + f.m_Name, &f);
            uint8_t bits = k_DeclBorrowMask;
            if (FnContributesInlineOrDefault(f))
            {
                bits = static_cast<uint8_t>(static_cast<uint32_t>(bits) |
                                            static_cast<uint32_t>(SurfaceFacetMask(SurfaceFacet::Inline)));
            }
            k_RecordLink(f.m_LinkName, u->m_PackageId, bits);
        }
        for (const auto& c : u->m_Module.m_Constants)
        {
            k_RecordLink(c.m_LinkName, u->m_PackageId, k_DeclInlineMask);
        }
        for (const auto& g : u->m_Module.m_Globals)
        {
            if (g.m_IsStatic)
            {
                k_RecordLink(g.m_LinkName, u->m_PackageId, k_DeclMask);
            }
        }
    }

    std::unordered_map<std::string, uint8_t> depMasks;
    for (const auto& u : program.m_Units)
    {
        if (!u || u->m_ShippedStd || u->m_PackageId != packageId)
        {
            continue;
        }
        for (const auto& [k_Unused, k_DepIdx] : u->m_Imports)
        {
            if (k_DepIdx < program.m_Units.size())
            {
                const auto& du = *program.m_Units[k_DepIdx];
                if (!du.m_ShippedStd && !du.m_PackageId.empty() && du.m_PackageId != packageId)
                {
                    depMasks[du.m_PackageId] |= SurfaceFacetMask(SurfaceFacet::Decl);
                }
            }
        }
        // Folded view/composite constants lose m_LinkName on the AST; their defining
        // modules are recorded in m_ConsumedConstModules.
        for (const Module* cm : u->m_ConsumedConstModules)
        {
            if (!cm || cm->m_Name.empty())
            {
                continue;
            }
            if (const auto k_Mit = modToPkg.find(cm->m_Name); k_Mit != modToPkg.end() && k_Mit->second != packageId)
            {
                depMasks[k_Mit->second] |= k_DeclInlineMask;
            }
        }
        for (const auto& [k_Unused, k_Sym] : u->m_ImportedSymbols)
        {
            if (k_Sym.m_Unit >= program.m_Units.size())
            {
                continue;
            }
            const auto& du = *program.m_Units[k_Sym.m_Unit];
            if (du.m_ShippedStd || du.m_PackageId.empty() || du.m_PackageId == packageId)
            {
                continue;
            }
            uint8_t& mask = depMasks[du.m_PackageId];
            mask |= SurfaceFacetMask(SurfaceFacet::Decl);
            if (k_Sym.m_Kind == Unit::ImportedSymbol::Kind::Function)
            {
                mask |= SurfaceFacetMask(SurfaceFacet::BorrowExport);
                if (const auto k_Fit = exportedFns.find(du.m_Module.m_Name + "::" + k_Sym.m_Name);
                    k_Fit != exportedFns.end() && FnContributesInlineOrDefault(*k_Fit->second))
                {
                    mask |= SurfaceFacetMask(SurfaceFacet::Inline);
                }
            }
            else if (k_Sym.m_Kind == Unit::ImportedSymbol::Kind::Constant)
            {
                mask |= SurfaceFacetMask(SurfaceFacet::Inline);
            }
            else if (k_Sym.m_Kind == Unit::ImportedSymbol::Kind::Structure)
            {
                mask |= SurfaceFacetMask(SurfaceFacet::BorrowExport);
                for (const auto& st : du.m_Module.m_Structures)
                {
                    if (st.m_Name == k_Sym.m_Name && !st.m_Generics.empty())
                    {
                        mask |= SurfaceFacetMask(SurfaceFacet::Inline);
                    }
                }
            }
            else if (k_Sym.m_Kind == Unit::ImportedSymbol::Kind::Enumeration)
            {
                mask |= SurfaceFacetMask(SurfaceFacet::BorrowExport);
                for (const auto& en : du.m_Module.m_Enumerations)
                {
                    if (en.m_Name == k_Sym.m_Name && !en.m_Generics.empty())
                    {
                        mask |= SurfaceFacetMask(SurfaceFacet::Inline);
                    }
                }
            }
        }
        for (const auto& s : u->m_Module.m_Structures)
        {
            for (const auto& fld : s.m_Fields)
            {
                ScanTypeDeps(fld.m_Type, nominalToPkg, packageId, depMasks, true);
            }
        }
        for (const auto& e : u->m_Module.m_Enumerations)
        {
            for (const auto& v : e.m_Variants)
            {
                for (const auto& fld : v.m_Fields)
                {
                    ScanTypeDeps(fld.m_Type, nominalToPkg, packageId, depMasks, true);
                }
            }
        }
        for (const auto& f : u->m_Module.m_Functions)
        {
            for (const auto& p : f.m_Parameters)
            {
                ScanTypeDeps(p.m_Type, nominalToPkg, packageId, depMasks, true);
                if (p.m_HasDefault && p.m_DefaultExpr)
                {
                    ScanAstDeps(*p.m_DefaultExpr, modToPkg, nominalToPkg, linkToPkgMask, packageId, depMasks);
                }
            }
            ScanTypeDeps(f.m_Result, nominalToPkg, packageId, depMasks, true);
            if (f.m_Body)
            {
                ScanStmtDeps(*f.m_Body, modToPkg, nominalToPkg, linkToPkgMask, packageId, depMasks);
            }
        }
        for (const auto& sm : u->m_Module.m_SynthesizedMethods)
        {
            if (!sm)
            {
                continue;
            }
            for (const auto& p : sm->m_Parameters)
            {
                ScanTypeDeps(p.m_Type, nominalToPkg, packageId, depMasks, true);
                if (p.m_HasDefault && p.m_DefaultExpr)
                {
                    ScanAstDeps(*p.m_DefaultExpr, modToPkg, nominalToPkg, linkToPkgMask, packageId, depMasks);
                }
            }
            ScanTypeDeps(sm->m_Result, nominalToPkg, packageId, depMasks, true);
            if (sm->m_Body)
            {
                ScanStmtDeps(*sm->m_Body, modToPkg, nominalToPkg, linkToPkgMask, packageId, depMasks);
            }
        }
        for (const auto& iface : u->m_Module.m_Interfaces)
        {
            for (const auto& req : iface.m_Requirements)
            {
                for (const auto& p : req.m_Parameters)
                {
                    ScanTypeDeps(p.m_Type, nominalToPkg, packageId, depMasks, true);
                    if (p.m_HasDefault && p.m_DefaultExpr)
                    {
                        ScanAstDeps(*p.m_DefaultExpr, modToPkg, nominalToPkg, linkToPkgMask, packageId, depMasks);
                    }
                }
                ScanTypeDeps(req.m_Result, nominalToPkg, packageId, depMasks, true);
                if (req.m_Body)
                {
                    ScanStmtDeps(*req.m_Body, modToPkg, nominalToPkg, linkToPkgMask, packageId, depMasks);
                }
            }
            for (const auto& at : iface.m_Types)
            {
                if (at.m_Type)
                {
                    ScanTypeDeps(*at.m_Type, nominalToPkg, packageId, depMasks, true);
                }
                if (at.m_Resolved)
                {
                    ScanTypeDeps(*at.m_Resolved, nominalToPkg, packageId, depMasks, true);
                }
            }
            for (const auto& ac : iface.m_Constants)
            {
                ScanTypeDeps(ac.m_Type, nominalToPkg, packageId, depMasks, true);
                if (ac.m_Resolved)
                {
                    ScanTypeDeps(*ac.m_Resolved, nominalToPkg, packageId, depMasks, true);
                }
            }
        }
        for (const auto& c : u->m_Module.m_Constants)
        {
            ScanTypeDeps(c.m_Type, nominalToPkg, packageId, depMasks, true);
            if (c.m_Expr)
            {
                ScanAstDeps(*c.m_Expr, modToPkg, nominalToPkg, linkToPkgMask, packageId, depMasks);
            }
        }
        for (const auto& al : u->m_Module.m_Aliases)
        {
            ScanTypeDeps(al.m_Target, nominalToPkg, packageId, depMasks, true);
            if (al.m_Resolved)
            {
                ScanTypeDeps(*al.m_Resolved, nominalToPkg, packageId, depMasks, true);
            }
        }
        for (const auto& g : u->m_Module.m_Globals)
        {
            if (g.m_Annotation)
            {
                ScanTypeDeps(*g.m_Annotation, nominalToPkg, packageId, depMasks, true);
            }
            ScanTypeDeps(g.m_Type, nominalToPkg, packageId, depMasks, true);
            if (g.m_Initializer)
            {
                ScanAstDeps(*g.m_Initializer, modToPkg, nominalToPkg, linkToPkgMask, packageId, depMasks);
            }
        }
    }

    // Note any call expr whose resolved callee in `exported_fns` / unit functions
    // contributes inline.
    std::vector<PackageSnapshotDep> out;
    out.reserve(depMasks.size());
    for (const auto& [k_DepId, k_Mask] : depMasks)
    {
        const auto k_StIt = upstreamStates.find(k_DepId);
        if (k_StIt == upstreamStates.end())
        {
            // A source-only upstream has no surface to validate on the next build.
            // Skipping this edge would leave the downstream snapshot reusable
            // forever.
            return std::nullopt;
        }
        PackageSnapshotDep dep;
        dep.m_PackageId = k_DepId;
        if (const auto k_Kit = upstreamSurfaceKeys.find(k_DepId); k_Kit != upstreamSurfaceKeys.end())
        {
            dep.m_SurfaceKey = k_Kit->second;
        }
        dep.m_ConsumedMask = k_Mask ? k_Mask : SurfaceFacetMask(SurfaceFacet::Decl);
        dep.m_ReplaceBit = k_StIt->second.second;
        dep.m_Surface = k_StIt->second.first;
        out.push_back(std::move(dep));
    }
    std::sort(out.begin(), out.end(),
              [](const PackageSnapshotDep& a, const PackageSnapshotDep& b)
              {
                  return a.m_PackageId < b.m_PackageId;
              });
    return out;
}

} // namespace Agni
