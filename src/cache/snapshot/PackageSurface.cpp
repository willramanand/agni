#include "cache/snapshot/PackageSurface.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cache/snapshot/PackageSurfaceInternal.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/ModelWriter.hpp"
#include "cache/snapshot/PointerLookup.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Unit.hpp"

namespace Agni
{

using SnapshotInternal::AstWriter;
using SnapshotInternal::BinWriter;
using SnapshotInternal::FnContributesInlineBody;
using SnapshotInternal::IsPkgExportedFn;
using SnapshotInternal::IsPkgExportedName;
using SnapshotInternal::PkgReachState;
using SnapshotInternal::PtrLookup;
using SnapshotInternal::WriteEnumLayoutSurface;
using SnapshotInternal::WriteFnBorrowSurface;
using SnapshotInternal::WriteFnDeclSignature;
using SnapshotInternal::WriteStructLayoutSurface;

auto ComputePackageSplitSurface(const Program& program, std::string_view packageId) -> SplitSurfaceHash
{
    std::unordered_set<size_t> ownedSet;
    std::vector<size_t> ownedIndices;
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        const auto& u = *program.m_Units[i];
        if (!u.m_ShippedStd && u.m_PackageId == packageId)
        {
            ownedSet.insert(i);
            ownedIndices.push_back(i);
        }
    }
    std::sort(ownedIndices.begin(), ownedIndices.end(),
              [&](size_t a, size_t b)
              {
                  return program.m_Units[a]->m_Module.m_Name < program.m_Units[b]->m_Module.m_Name;
              });

    const PtrLookup k_Ptrs = PtrLookup::BuildFiltered(program, ownedSet, true);

    BinWriter dw;
    dw.m_SkipSpans = true;
    AstWriter daw{dw, k_Ptrs, true};

    BinWriter lw;
    lw.m_SkipSpans = true;
    AstWriter law{lw, k_Ptrs, true};

    BinWriter bw;
    bw.m_SkipSpans = true;
    AstWriter baw{bw, k_Ptrs, true};

    BinWriter iw;
    iw.m_SkipSpans = true;
    iw.m_NormalizeLocals = true;
    AstWriter iaw{iw, k_Ptrs, true};

    PkgReachState reach;
    std::unordered_map<std::string, const Constant*> pkgDefaultConsts;
    for (const size_t k_Idx : ownedIndices)
    {
        const auto& u = *program.m_Units[k_Idx];
        for (const auto& s : u.m_Module.m_Structures)
        {
            if (!s.m_Type.m_Name.Empty())
            {
                reach.m_StructsByName.emplace(s.m_Type.m_Name.Str(), std::pair{&s, &u.m_Module});
            }
        }
        for (const auto& e : u.m_Module.m_Enumerations)
        {
            if (!e.m_Type.m_Name.Empty())
            {
                reach.m_EnumsByName.emplace(e.m_Type.m_Name.Str(), std::pair{&e, &u.m_Module});
            }
        }
        for (const auto& f : u.m_Module.m_Functions)
        {
            reach.m_OwnedFnModules.emplace(&f, &u.m_Module);
            if (!f.m_LinkName.empty())
            {
                reach.m_FnsByLink.emplace(f.m_LinkName, std::pair{&f, &u.m_Module});
            }
        }
        for (const auto& c : u.m_Module.m_Constants)
        {
            if (!c.m_LinkName.empty())
            {
                reach.m_ConstsByLink.emplace(c.m_LinkName, std::pair{&c, &u.m_Module});
            }
            if (c.m_Name.starts_with("$default$"))
            {
                pkgDefaultConsts.emplace(u.m_Module.m_Name + "::" + c.m_Name, &c);
            }
        }
    }

    for (const size_t k_Idx : ownedIndices)
    {
        const auto& u = *program.m_Units[k_Idx];
        const auto& m = u.m_Module;
        dw.WriteString(m.m_Name);

        std::vector<const Import*> pubImports;
        for (const auto& imp : m.m_Imports)
        {
            if (imp.m_PublicSymbol)
            {
                pubImports.push_back(&imp);
            }
        }
        dw.WriteVarUint(pubImports.size());
        for (const Import* imp : pubImports)
        {
            dw.WriteString(imp->m_Path);
            dw.WriteString(imp->m_Alias);
            daw.WriteTargetPreds(imp->m_TargetConditions);
        }

        // 1. Structures (plus field defaults `$default$...`!)
        for (const auto& s : m.m_Structures)
        {
            if (!IsPkgExportedName(m, s.m_PublicSymbol, s.m_Name))
            {
                continue;
            }
            reach.MarkStruct(&s, &m);
            dw.WriteString(s.m_Name);
            dw.WriteString(s.m_ModuleName);
            daw.WriteType(s.m_Type);
            daw.WriteGenericParams(s.m_Generics);
            bool hasPrivateFields = false;
            for (const auto& fld : s.m_Fields)
            {
                if (fld.m_PublicSymbol && !fld.m_PackageOnly)
                {
                    dw.WriteBool(true);
                    dw.WriteString(fld.m_Name);
                    daw.WriteType(fld.m_Type);
                    dw.WriteBool(fld.m_HasDefault);
                    daw.WriteBuiltinAnns(fld.m_Annotations);
                    daw.WriteUserAnns(fld.m_UserAnnotations);
                    if (fld.m_HasDefault)
                    {
                        const auto k_Dkey = m.m_Name + "::" + DefaultConstantName(s.m_Name, fld.m_Name);
                        if (const auto k_Cit = pkgDefaultConsts.find(k_Dkey);
                            k_Cit != pkgDefaultConsts.end() && k_Cit->second)
                        {
                            dw.WriteBool(true);
                            daw.WriteType(k_Cit->second->m_Type);
                            dw.m_NormalizeLocals = true;
                            dw.m_LocalSymMap.clear();
                            daw.WriteOptExpr(k_Cit->second->m_Expr.Get());
                            dw.m_LocalSymMap.clear();
                            dw.m_NormalizeLocals = false;
                            iw.m_LocalSymMap.clear();
                            iaw.WriteOptExpr(k_Cit->second->m_Expr.Get());
                            if (k_Cit->second->m_Expr)
                            {
                                reach.MarkExpr(*k_Cit->second->m_Expr);
                            }
                        }
                        else
                        {
                            dw.WriteBool(false);
                        }
                    }
                }
                else
                {
                    hasPrivateFields = true;
                }
            }
            dw.WriteBool(false);
            dw.WriteBool(hasPrivateFields);
            dw.WriteBool(s.m_CLayout);
            dw.WriteBool(s.m_CUnion);
            dw.WriteBool(s.m_RefStruct);
            dw.WriteBool(s.m_Linear);
            dw.WriteBool(s.m_Distinct);
            dw.WriteBool(s.m_CEnum);
            dw.WriteBool(s.m_COpaque);
            dw.WriteVarUint(s.m_CEnumMembers.size());
            for (const auto& member : s.m_CEnumMembers)
            {
                dw.WriteString(member.m_Name);
                dw.WriteString(member.m_Value);
            }
            daw.WriteBuiltinAnns(s.m_Annotations);
            daw.WriteUserAnns(s.m_UserAnnotations);

            WriteStructLayoutSurface(lw, law, program, s);

            bw.WriteString(s.m_Name);
            uint16_t sb = 0;
            if (s.m_Linear)
            {
                sb |= (1u << 0u);
            }
            if (s.m_UnsafeShare)
            {
                sb |= (1u << 1u);
            }
            if (s.m_UnsafeTransfer)
            {
                sb |= (1u << 2u);
            }
            if (s.m_UnsafeReloadSafe)
            {
                sb |= (1u << 3u);
            }
            if (s.m_NotShare)
            {
                sb |= (1u << 4u);
            }
            if (s.m_NotTransfer)
            {
                sb |= (1u << 5u);
            }
            if (s.m_NotReloadSafe)
            {
                sb |= (1u << 6u);
            }
            if (s.m_NotCopy)
            {
                sb |= (1u << 7u);
            }
            if (s.m_PromisedCopy)
            {
                sb |= (1u << 8u);
            }
            if (s.m_PromisedPlain)
            {
                sb |= (1u << 9u);
            }
            bw.WriteU16(sb);
            baw.WriteFnRef(s.m_Destructor);
            baw.WriteCapFormulas(s.m_CapFormulas);
        }

        // 2. Enumerations
        for (const auto& e : m.m_Enumerations)
        {
            if (!IsPkgExportedName(m, e.m_PublicSymbol, e.m_Name))
            {
                continue;
            }
            reach.MarkEnum(&e, &m);
            dw.WriteString(e.m_Name);
            dw.WriteString(e.m_ModuleName);
            daw.WriteType(e.m_Type);
            daw.WriteOptType(e.m_ReprType);
            daw.WriteGenericParams(e.m_Generics);
            dw.WriteBool(e.m_RefEnum);
            dw.WriteBool(e.m_Linear);
            dw.WriteVarUint(e.m_Variants.size());
            for (const auto& v : e.m_Variants)
            {
                dw.WriteString(v.m_Name);
                dw.WriteBool(v.m_Wraps);
                dw.WriteBool(v.m_Inactive);
                dw.WriteBool(v.m_HasDiscriminant);
                dw.WriteWide(v.m_DiscriminantValue);
                dw.WriteVarUint(v.m_Fields.size());
                for (const auto& f : v.m_Fields)
                {
                    dw.WriteString(f.m_Name);
                    daw.WriteType(f.m_Type);
                }
                daw.WriteUserAnns(v.m_UserAnnotations);
            }
            daw.WriteBuiltinAnns(e.m_Annotations);
            daw.WriteUserAnns(e.m_UserAnnotations);

            WriteEnumLayoutSurface(lw, law, program, e);

            bw.WriteString(e.m_Name);
            uint16_t eb = 0;
            if (e.m_Linear)
            {
                eb |= (1u << 0u);
            }
            if (e.m_UnsafeShare)
            {
                eb |= (1u << 1u);
            }
            if (e.m_UnsafeTransfer)
            {
                eb |= (1u << 2u);
            }
            if (e.m_UnsafeReloadSafe)
            {
                eb |= (1u << 3u);
            }
            if (e.m_NotShare)
            {
                eb |= (1u << 4u);
            }
            if (e.m_NotTransfer)
            {
                eb |= (1u << 5u);
            }
            if (e.m_NotReloadSafe)
            {
                eb |= (1u << 6u);
            }
            if (e.m_NotCopy)
            {
                eb |= (1u << 7u);
            }
            if (e.m_PromisedCopy)
            {
                eb |= (1u << 8u);
            }
            if (e.m_PromisedPlain)
            {
                eb |= (1u << 9u);
            }
            bw.WriteU16(eb);
            baw.WriteFnRef(e.m_Destructor);
            baw.WriteCapFormulas(e.m_CapFormulas);
        }

        // 3. Interfaces
        for (const auto& iface : m.m_Interfaces)
        {
            if (!IsPkgExportedName(m, iface.m_PublicSymbol, iface.m_Name))
            {
                continue;
            }
            dw.WriteString(iface.m_Name);
            dw.WriteString(iface.m_ModuleName);
            dw.WriteBool(iface.m_UnsafeInterface);
            daw.WriteGenericParams(iface.m_Generics);
            daw.WriteBuiltinAnns(iface.m_Annotations);
            dw.WriteVarUint(iface.m_Requirements.size());
            for (const auto& req : iface.m_Requirements)
            {
                WriteFnDeclSignature(dw, daw, req);
                WriteFnBorrowSurface(bw, baw, req);
                reach.MarkType(req.m_Result);
                for (const auto& p : req.m_Parameters)
                {
                    reach.MarkType(p.m_Type);
                    if (p.m_HasDefault && p.m_DefaultExpr)
                    {
                        reach.MarkExpr(*p.m_DefaultExpr);
                    }
                }
                if (req.m_HasDefaultBody && req.m_Body)
                {
                    reach.MarkStmt(*req.m_Body);
                    dw.m_NormalizeLocals = true;
                    dw.m_LocalSymMap.clear();
                    daw.WriteOptStmt(req.m_Body.Get());
                    dw.m_LocalSymMap.clear();
                    dw.m_NormalizeLocals = false;
                    iw.m_LocalSymMap.clear();
                    iw.WriteString(iface.m_Name);
                    iw.WriteString(req.m_Name);
                    iaw.WriteOptStmt(req.m_Body.Get());
                }
            }
            dw.WriteVarUint(iface.m_Types.size());
            for (const auto& at : iface.m_Types)
            {
                dw.WriteString(at.m_Name);
                daw.WriteOptType(at.m_Type);
                dw.WriteBool(at.m_Ref);
                daw.WriteGenericParams(at.m_Bound);
            }
            dw.WriteVarUint(iface.m_Constants.size());
            for (const auto& ac : iface.m_Constants)
            {
                dw.WriteString(ac.m_Name);
                daw.WriteType(ac.m_Type);
            }
            dw.WriteVarUint(iface.m_Parents.size());
            for (const auto& parent : iface.m_Parents)
            {
                reach.MarkType(parent.m_Type);
                daw.WriteType(parent.m_Type);
                dw.WriteBool(parent.m_Resolved != nullptr);
                if (parent.m_Resolved)
                {
                    dw.WriteString(parent.m_Resolved->m_ModuleName);
                    dw.WriteString(parent.m_Resolved->m_Name);
                }
                dw.WriteVarUint(parent.m_Args.size());
                for (const auto& arg : parent.m_Args)
                {
                    reach.MarkType(arg);
                    daw.WriteType(arg);
                }
            }
        }

        // 4. Functions (exported signatures vs borrow contract vs
        // inline/generic/const bodies)
        for (const auto& f : m.m_Functions)
        {
            if (!IsPkgExportedFn(m, f))
            {
                continue;
            }
            WriteFnDeclSignature(dw, daw, f);
            WriteFnBorrowSurface(bw, baw, f);
            reach.MarkType(f.m_Result);
            for (const auto& p : f.m_Parameters)
            {
                reach.MarkType(p.m_Type);
                if (p.m_HasDefault && p.m_DefaultExpr)
                {
                    reach.MarkExpr(*p.m_DefaultExpr);
                }
            }
            if (FnContributesInlineBody(f))
            {
                reach.m_VisitedFns.insert(&f);
                if (f.m_Body)
                {
                    reach.MarkStmt(*f.m_Body);
                }
                if (f.m_AsyncFunction && f.m_AsyncPoll && f.m_AsyncPoll->m_Body)
                {
                    reach.MarkStmt(*f.m_AsyncPoll->m_Body);
                }
                iw.m_LocalSymMap.clear();
                iw.WriteString(f.m_Name);
                iw.WriteString(f.m_InlineHint);
                iw.WriteBool(f.m_ConstFn);
                iaw.WriteGenericParams(f.m_Generics);
                iaw.WriteOptStmt(f.m_Body.Get());
                if (f.m_AsyncFunction && f.m_AsyncPoll && f.m_AsyncPoll->m_Body)
                {
                    iaw.WriteOptStmt(f.m_AsyncPoll->m_Body.Get());
                }
            }
        }

        // 5. Exported constants, aliases, statics
        for (const auto& c : m.m_Constants)
        {
            if (!IsPkgExportedName(m, c.m_PublicSymbol, c.m_Name))
            {
                continue;
            }
            reach.m_VisitedConsts.insert(&c);
            reach.MarkType(c.m_Type);
            if (c.m_Expr)
            {
                reach.MarkExpr(*c.m_Expr);
            }
            dw.WriteString(c.m_Name);
            dw.WriteString(c.m_LinkName);
            daw.WriteType(c.m_Type);
            iw.m_LocalSymMap.clear();
            iw.WriteString(c.m_Name);
            iaw.WriteOptExpr(c.m_Expr.Get());
        }
        for (const auto& al : m.m_Aliases)
        {
            if (!IsPkgExportedName(m, al.m_PublicSymbol, al.m_Name))
            {
                continue;
            }
            reach.MarkType(al.m_Target);
            if (al.m_Resolved)
            {
                reach.MarkType(*al.m_Resolved);
            }
            dw.WriteString(al.m_Name);
            daw.WriteType(al.m_Target);
            daw.WriteGenericParams(al.m_Generics);
            daw.WriteOptType(al.m_Resolved);
        }
        for (const auto& g : m.m_Globals)
        {
            if (g.m_IsStatic && IsPkgExportedName(m, g.m_PublicSymbol, g.m_Name))
            {
                reach.MarkType(g.m_Type);
                dw.WriteString(g.m_Name);
                dw.WriteString(g.m_LinkName);
                daw.WriteType(g.m_Type);
                dw.WriteBool(g.m_MutableBinding);
            }
        }
    }

    // Hash private types & private helpers reachable from exported
    // generics/inlines/constants.
    std::sort(reach.m_ExtraPrivateStructs.begin(), reach.m_ExtraPrivateStructs.end(),
              [](const Structure* a, const Structure* b)
              {
                  return std::tie(a->m_ModuleName, a->m_Name) < std::tie(b->m_ModuleName, b->m_Name);
              });
    for (const Structure* s : reach.m_ExtraPrivateStructs)
    {
        WriteStructLayoutSurface(lw, law, program, *s);
        bw.WriteString(s->m_ModuleName);
        bw.WriteString(s->m_Name);
        baw.WriteCapFormulas(s->m_CapFormulas);
        iw.WriteString(s->m_ModuleName);
        iw.WriteString(s->m_Name);
        iaw.WriteType(s->m_Type);
        iaw.WriteGenericParams(s->m_Generics);
        for (const auto& fld : s->m_Fields)
        {
            iw.WriteString(fld.m_Name);
            iaw.WriteType(fld.m_Type);
        }
        iw.WriteVarUint(s->m_CEnumMembers.size());
        for (const auto& member : s->m_CEnumMembers)
        {
            iw.WriteString(member.m_Name);
            iw.WriteString(member.m_Value);
        }
    }
    std::sort(reach.m_ExtraPrivateEnums.begin(), reach.m_ExtraPrivateEnums.end(),
              [](const Enumeration* a, const Enumeration* b)
              {
                  return std::tie(a->m_ModuleName, a->m_Name) < std::tie(b->m_ModuleName, b->m_Name);
              });
    for (const Enumeration* e : reach.m_ExtraPrivateEnums)
    {
        WriteEnumLayoutSurface(lw, law, program, *e);
        bw.WriteString(e->m_ModuleName);
        bw.WriteString(e->m_Name);
        baw.WriteCapFormulas(e->m_CapFormulas);
        iw.WriteString(e->m_ModuleName);
        iw.WriteString(e->m_Name);
        iaw.WriteType(e->m_Type);
        iaw.WriteGenericParams(e->m_Generics);
    }
    std::sort(reach.m_ExtraPrivateFns.begin(), reach.m_ExtraPrivateFns.end(),
              [](const Function* a, const Function* b)
              {
                  return std::tie(a->m_LinkName, a->m_Name) < std::tie(b->m_LinkName, b->m_Name);
              });
    for (const Function* f : reach.m_ExtraPrivateFns)
    {
        WriteFnDeclSignature(iw, iaw, *f);
        WriteFnBorrowSurface(bw, baw, *f);
        iw.m_LocalSymMap.clear();
        iaw.WriteOptStmt(f->m_Body.Get());
    }
    std::sort(reach.m_ExtraPrivateConsts.begin(), reach.m_ExtraPrivateConsts.end(),
              [](const Constant* a, const Constant* b)
              {
                  return std::tie(a->m_LinkName, a->m_Name) < std::tie(b->m_LinkName, b->m_Name);
              });
    for (const Constant* c : reach.m_ExtraPrivateConsts)
    {
        iw.WriteString(c->m_Name);
        iw.WriteString(c->m_LinkName);
        iaw.WriteType(c->m_Type);
        iw.m_LocalSymMap.clear();
        iaw.WriteOptExpr(c->m_Expr.Get());
    }

    // Include package-owned conformances in decl digest cleanly (sorted by key
    // string).
    std::vector<std::string> confKeys;
    for (const auto& [k_K, k_Home] : program.m_ConformanceHomes)
    {
        const auto& [k_Iface, k_Target, k_ArgsText] = k_K;
        const auto k_Mit = k_Ptrs.m_ModToName.find(k_Home);
        if (k_Mit != k_Ptrs.m_ModToName.end() && k_Ptrs.m_StdModules.contains(k_Mit->second))
        {
            const auto k_Iit = k_Ptrs.m_IfaceToRef.find(k_Iface);
            const std::string_view k_ModName =
                k_Iit != k_Ptrs.m_IfaceToRef.end() ? std::string_view(k_Iit->second.m_ModuleName) : std::string_view();
            const std::string_view k_IfaceName = k_Iface ? std::string_view(k_Iface->m_Name) : std::string_view();
            std::string entryKey;
            entryKey.reserve(k_ModName.size() + k_IfaceName.size() + k_Target.size() + k_ArgsText.size() +
                             k_Mit->second.size() + 5);
            entryKey.append(k_ModName);
            entryKey.push_back('|');
            entryKey.append(k_IfaceName);
            entryKey.push_back('|');
            entryKey.append(k_Target);
            entryKey.push_back('|');
            entryKey.append(k_ArgsText);
            entryKey.append("|@");
            entryKey.append(k_Mit->second);
            confKeys.push_back(std::move(entryKey));
        }
    }
    std::sort(confKeys.begin(), confKeys.end());
    dw.WriteVarUint(confKeys.size());
    for (const auto& k : confKeys)
    {
        dw.WriteString(k);
    }

    std::vector<std::string> delegatedKeys;
    for (const size_t k_Idx : ownedIndices)
    {
        const auto& m = program.m_Units[k_Idx]->m_Module;
        for (const auto& cd : m.m_Conformances)
        {
            if (cd.m_DelegateField.empty())
            {
                continue;
            }
            BinWriter cw;
            cw.m_SkipSpans = true;
            AstWriter caw{cw, k_Ptrs, true};
            cw.WriteString(m.m_Name);
            caw.WriteType(cd.m_Target);
            caw.WriteType(cd.m_InterfaceType);
            cw.WriteString(cd.m_DelegateField);
            delegatedKeys.push_back(cw.FinishWithStrings());
        }
    }
    std::sort(delegatedKeys.begin(), delegatedKeys.end());
    dw.WriteVarUint(delegatedKeys.size());
    for (const auto& k : delegatedKeys)
    {
        dw.WriteRawString(k);
    }

    const std::string k_DeclBytes = dw.FinishWithStrings();
    const std::string k_LayoutBytes = lw.FinishWithStrings();
    const std::string k_BorrowBytes = bw.FinishWithStrings();
    const std::string k_InlineBytes = iw.FinishWithStrings();
    return ComputeSplitSurfaceHash(k_DeclBytes, k_LayoutBytes, k_BorrowBytes, k_InlineBytes);
}

auto PackageHasReplaceBit(const Program& program, std::string_view packageId) -> bool
{
    for (const auto& u : program.m_Units)
    {
        if (!u || u->m_ShippedStd || u->m_PackageId != packageId)
        {
            continue;
        }
        for (const auto& f : u->m_Module.m_Functions)
        {
            if (!IsPkgExportedFn(u->m_Module, f))
            {
                continue;
            }
            if (std::ranges::any_of(f.m_ReplacesParameters,
                                    [](bool b)
                                    {
                                        return b;
                                    }))
            {
                return true;
            }
        }
    }
    return false;
}

} // namespace Agni
