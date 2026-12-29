#include "sema/surface/Dependencies.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Projection.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/Reflection.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

auto ImportedSymbolIdentities(const Program& program, size_t unit, bool reexportedOnly)
    -> std::expected<std::string, std::string>
{
    if (unit >= program.m_Units.size())
    {
        return std::unexpected("imported_symbol_identities: unit index out of range");
    }
    std::string text;
    for (const auto& [k_Alias, k_Symbol] : program.m_Units[unit]->m_ImportedSymbols)
    {
        if (reexportedOnly && !k_Symbol.m_Reexported)
        {
            continue;
        }
        if (k_Symbol.m_Unit >= program.m_Units.size())
        {
            return std::unexpected("imported_symbol_identities: import index out of range");
        }
        const auto& defining = *program.m_Units[k_Symbol.m_Unit];
        text += k_Alias + '=' + std::to_string(static_cast<int>(k_Symbol.m_Kind)) + ':' + defining.m_PackageId + ':' +
                defining.m_Module.m_Name + ':' + k_Symbol.m_Name + '\n';
    }
    return text;
}

auto DeepImportOrder(const Program& program, size_t unit) -> std::expected<std::vector<size_t>, std::string>
{
    if (unit >= program.m_Units.size())
    {
        return std::unexpected("deep_import_order: unit index out of range");
    }
    std::vector<size_t> imports;
    for (const auto& [k_Name, k_Index] : program.m_Units[unit]->m_Imports)
    {
        (void)k_Name;
        if (k_Index >= program.m_Units.size())
        {
            return std::unexpected("deep_import_order: import index out of range");
        }
        imports.push_back(k_Index);
    }
    // Symbol imports key on their defining unit (also through `pub import`
    // re-exports, R5.3d): a facade's other items never enter an importer's key.
    for (const auto& [k_Name, k_Symbol] : program.m_Units[unit]->m_ImportedSymbols)
    {
        (void)k_Name;
        if (k_Symbol.m_Unit >= program.m_Units.size())
        {
            return std::unexpected("deep_import_order: import index out of range");
        }
        if (k_Symbol.m_Unit != unit)
        {
            imports.push_back(k_Symbol.m_Unit);
        }
    }
    std::sort(imports.begin(), imports.end());
    imports.erase(std::unique(imports.begin(), imports.end()), imports.end());
    const auto k_Order = [&](size_t a, size_t b)
    {
        const auto& left = *program.m_Units[a];
        const auto& right = *program.m_Units[b];
        return std::tie(left.m_Module.m_Name, left.m_PackageId, left.m_Source->m_Path) <
               std::tie(right.m_Module.m_Name, right.m_PackageId, right.m_Source->m_Path);
    };
    std::sort(imports.begin(), imports.end(), k_Order);
    return imports;
}

void RecordConsumedSurface(const Program& program, size_t importer, size_t imported, uint8_t mask)
{
    if (importer == imported || importer >= program.m_Units.size() || imported >= program.m_Units.size() ||
        !ValidSurfaceMask(mask))
    {
        return;
    }
    if (program.m_ConsumedSurfaces.size() != program.m_Units.size())
    {
        program.m_ConsumedSurfaces.resize(program.m_Units.size());
    }
    program.m_ConsumedSurfaces[importer][imported] |= mask;
}

auto Surface::CollectDependencies(const Program& program, ReplayedUnit replayed) -> std::expected<void, std::string>
{
    const size_t k_N = program.m_Units.size();
    if (k_N == 0)
    {
        return {};
    }
    if (program.m_ConsumedSurfaces.size() != k_N)
    {
        program.m_ConsumedSurfaces.resize(k_N);
    }

    std::unordered_map<std::string_view, size_t> nominalUnit;
    std::unordered_map<std::string_view, std::pair<size_t, const Function*>> fnByLink;
    std::unordered_map<std::string_view, size_t> constByLink;
    std::unordered_map<const Function*, size_t> unitOfFn;
    std::unordered_map<const Module*, size_t> unitOfMod;
    std::vector<uint8_t> unitHasInlineOrConst(k_N, 0);
    std::vector<std::unordered_set<std::string_view>> unitInlineConstNames(k_N);
    for (size_t u = 0; u < k_N; ++u)
    {
        if (!program.m_Units[u])
        {
            continue;
        }
        const auto& m = program.m_Units[u]->m_Module;
        unitOfMod.emplace(&m, u);
        for (const auto& s : m.m_Structures)
        {
            if (!s.m_Type.m_Name.Empty())
            {
                nominalUnit.emplace(s.m_Type.m_Name.Str(), u);
            }
        }
        for (const auto& e : m.m_Enumerations)
        {
            if (!e.m_Type.m_Name.Empty())
            {
                nominalUnit.emplace(e.m_Type.m_Name.Str(), u);
            }
        }
        for (const auto& c : m.m_Constants)
        {
            if (!c.m_LinkName.empty())
            {
                constByLink.emplace(c.m_LinkName, u);
            }
            if (c.m_PublicSymbol)
            {
                unitHasInlineOrConst[u] = 1;
                unitInlineConstNames[u].insert(c.m_Name);
            }
        }
        for (const auto& f : m.m_Functions)
        {
            unitOfFn.emplace(&f, u);
            if (!f.m_LinkName.empty())
            {
                fnByLink.emplace(f.m_LinkName, std::pair{u, &f});
            }
            if (f.m_ConstFn)
            {
                unitHasInlineOrConst[u] = 1;
                unitInlineConstNames[u].insert(f.m_Name);
            }
        }
        for (const auto& fp : m.m_SynthesizedMethods)
        {
            if (fp)
            {
                unitOfFn.emplace(fp.get(), u);
                if (!fp->m_LinkName.empty())
                {
                    fnByLink.emplace(fp->m_LinkName, std::pair{u, fp.get()});
                }
            }
        }
    }

    const uint8_t k_MDecl = SurfaceFacetMask(SurfaceFacet::Decl);
    const uint8_t k_MLayout = SurfaceFacetMask(SurfaceFacet::Layout);
    const uint8_t k_MBorrow = SurfaceFacetMask(SurfaceFacet::BorrowExport);
    const uint8_t k_MInline = SurfaceFacetMask(SurfaceFacet::Inline);

    struct NominalOwner
    {
        size_t m_Unit = SIZE_MAX;
        const Structure* m_Struct = nullptr;
        const Enumeration* m_Enum = nullptr;
    };
    std::unordered_map<std::string_view, NominalOwner> nominalInfo;
    if (program.m_Structures)
    {
        nominalInfo.reserve(program.m_Structures->size() +
                            (program.m_Enumerations ? program.m_Enumerations->size() : 0));
        for (const auto& [k_Name, k_Ptr] : *program.m_Structures)
        {
            if (!k_Ptr)
            {
                continue;
            }
            const Structure* base = k_Ptr->m_InstanceOf ? k_Ptr->m_InstanceOf : k_Ptr;
            size_t owner = SIZE_MAX;
            if (const auto k_It = nominalUnit.find(k_Name); k_It != nominalUnit.end())
            {
                owner = k_It->second;
            }
            else if (!base->m_Type.m_Name.Empty())
            {
                if (const auto k_It2 = nominalUnit.find(base->m_Type.m_Name.Str()); k_It2 != nominalUnit.end())
                {
                    owner = k_It2->second;
                }
            }
            nominalInfo.emplace(k_Name, NominalOwner{owner, base, nullptr});
        }
    }
    if (program.m_Enumerations)
    {
        for (const auto& [k_Name, k_Ptr] : *program.m_Enumerations)
        {
            if (!k_Ptr)
            {
                continue;
            }
            const Enumeration* base = k_Ptr->m_InstanceOf ? k_Ptr->m_InstanceOf : k_Ptr;
            size_t owner = SIZE_MAX;
            if (const auto k_It = nominalUnit.find(k_Name); k_It != nominalUnit.end())
            {
                owner = k_It->second;
            }
            else if (!base->m_Type.m_Name.Empty())
            {
                if (const auto k_It2 = nominalUnit.find(base->m_Type.m_Name.Str()); k_It2 != nominalUnit.end())
                {
                    owner = k_It2->second;
                }
            }
            auto [it, inserted] = nominalInfo.emplace(k_Name, NominalOwner{owner, nullptr, base});
            if (!inserted)
            {
                it->second.m_Enum = base;
                if (it->second.m_Unit == SIZE_MAX)
                {
                    it->second.m_Unit = owner;
                }
            }
        }
    }
    for (const auto& [k_Name, k_U] : nominalUnit)
    {
        nominalInfo.emplace(k_Name, NominalOwner{k_U, nullptr, nullptr});
    }

    // Precompute DeepImportOrder once per unit (eliminates O(N^3 log N) sorting
    // inside transitive inline propagation).
    std::vector<std::vector<size_t>> unitOrders(k_N);
    for (size_t u = 0; u < k_N; ++u)
    {
        if (!program.m_Units[u])
        {
            continue;
        }
        auto ordRes = DeepImportOrder(program, u);
        if (!ordRes)
        {
            return std::unexpected(ordRes.error());
        }
        unitOrders[u] = std::move(*ordRes);
    }

    auto ownerOfNominal = [&](std::string_view name, const Structure*& stOut, const Enumeration*& enOut) -> size_t
    {
        if (const auto k_It = nominalInfo.find(name); k_It != nominalInfo.end())
        {
            stOut = k_It->second.m_Struct;
            enOut = k_It->second.m_Enum;
            return k_It->second.m_Unit;
        }
        stOut = nullptr;
        enOut = nullptr;
        return SIZE_MAX;
    };

    std::vector<size_t> activeUnits;
    activeUnits.reserve(k_N);
    for (size_t u = 0; u < k_N; ++u)
    {
        if (program.m_Units[u] && !program.m_Units[u]->m_ShippedStd && !program.m_Units[u]->m_SnapshotHydrated &&
            !replayed(program, u))
        {
            activeUnits.push_back(u);
        }
    }
    if (activeUnits.empty())
    {
        return {};
    }

    const auto k_ProcessUnit = [&](size_t u)
    {
        auto& maskMap = program.m_ConsumedSurfaces[u];
        maskMap.clear();

        std::vector<uint32_t> seenStamp;
        uint32_t curStamp = 0;
        std::vector<size_t> queue;
        auto mark = [&](size_t target, uint8_t bits)
        {
            if (target == u || target >= k_N || bits == 0)
            {
                return;
            }
            uint8_t& slot = maskMap[target];
            const bool k_NewInline = ((bits & k_MInline) != 0) && ((slot & k_MInline) == 0);
            slot = static_cast<uint8_t>(slot | bits);
            if (k_NewInline)
            {
                if (seenStamp.empty())
                {
                    seenStamp.assign(k_N, 0);
                }
                if (++curStamp == 0)
                {
                    std::fill(seenStamp.begin(), seenStamp.end(), 0);
                    curStamp = 1;
                }
                queue.clear();
                queue.push_back(target);
                seenStamp[target] = curStamp;
                for (size_t qi = 0; qi < queue.size(); ++qi)
                {
                    for (const size_t k_Dep : unitOrders[queue[qi]])
                    {
                        if (k_Dep < k_N && k_Dep != u && !program.m_Units[k_Dep]->m_ShippedStd &&
                            seenStamp[k_Dep] != curStamp)
                        {
                            seenStamp[k_Dep] = curStamp;
                            uint8_t& depSlot = maskMap[k_Dep];
                            const bool k_NeedExpand =
                                (static_cast<unsigned>(depSlot) & static_cast<unsigned>(k_MInline)) == 0U;
                            depSlot =
                                static_cast<uint8_t>(static_cast<unsigned>(depSlot) | static_cast<unsigned>(k_MDecl) |
                                                     static_cast<unsigned>(k_MInline));
                            if (k_NeedExpand)
                            {
                                queue.push_back(k_Dep);
                            }
                        }
                    }
                }
            }
        };

        for (const size_t k_Dep : unitOrders[u])
        {
            mark(k_Dep, k_MDecl);
        }
        // Only other units can contribute. Preserve the import index checks above.
        if (k_N == 1)
        {
            return;
        }
        for (const auto& [k_SymName, k_Sym] : program.m_Units[u]->m_ImportedSymbols)
        {
            (void)k_SymName;
            if (k_Sym.m_Unit < k_N && unitInlineConstNames[k_Sym.m_Unit].contains(k_Sym.m_Name))
            {
                mark(k_Sym.m_Unit, k_MDecl | k_MInline);
            }
        }
        for (const Module* cm : program.m_Units[u]->m_ConsumedConstModules)
        {
            if (const auto k_Mit = unitOfMod.find(cm); k_Mit != unitOfMod.end())
            {
                mark(k_Mit->second, k_MDecl | k_MInline);
            }
        }
        bool sawFoldedConst = false;

        std::unordered_set<std::string_view> visitedLayoutNominals;
        std::function<void(const Type&, bool)> markType = [&](const Type& t, bool byValue)
        {
            if (t.m_Form == Type::Form::Array)
            {
                sawFoldedConst = true;
            }
            if (t.m_Form == Type::Form::Named)
            {
                const Structure* st = nullptr;
                const Enumeration* en = nullptr;
                const size_t k_Owner = ownerOfNominal(t.m_Name.Str(), st, en);
                if (k_Owner != SIZE_MAX)
                {
                    uint8_t bits = k_MDecl;
                    if (byValue)
                    {
                        bits |= k_MLayout;
                        if (t.ContainsBorrow() || (st && (st->m_Linear || st->m_RefStruct)) ||
                            (en && (en->m_Linear || en->m_RefEnum)))
                        {
                            bits |= k_MBorrow;
                        }
                    }
                    if ((st && !st->m_Generics.empty()) || (en && !en->m_Generics.empty()) ||
                        (t.m_Args && !t.m_Args->empty()))
                    {
                        bits |= k_MInline;
                    }
                    mark(k_Owner, bits);
                    if (byValue && visitedLayoutNominals.insert(t.m_Name.Str()).second)
                    {
                        if (st)
                        {
                            for (const auto& f : st->m_Fields)
                            {
                                markType(f.m_Type, !f.m_Type.Reference() && !f.m_Type.Pointer());
                            }
                        }
                        else if (en)
                        {
                            for (const auto& v : en->m_Variants)
                            {
                                for (const auto& f : v.m_Fields)
                                {
                                    markType(f.m_Type, !f.m_Type.Reference() && !f.m_Type.Pointer());
                                }
                            }
                        }
                    }
                }
            }
            if (t.m_Form == Type::Form::SharedReference || t.m_Form == Type::Form::MutableReference ||
                t.m_Form == Type::Form::Pointer || t.m_Form == Type::Form::ConstPointer)
            {
                if (t.m_Element)
                {
                    markType(*t.m_Element, false);
                }
            }
            else
            {
                if (t.m_Element)
                {
                    markType(*t.m_Element, byValue);
                }
                if (t.m_Error)
                {
                    markType(*t.m_Error, byValue);
                }
            }
            if (t.m_Args)
            {
                for (const auto& a : *t.m_Args)
                {
                    markType(a.m_Type, false);
                }
            }
            if (t.m_Params)
            {
                for (const auto& p : *t.m_Params)
                {
                    markType(p, false);
                }
            }
        };

        std::function<void(const Expr&)> walkExpr;
        std::function<void(const Stmt&)> walkStmt = [&](const Stmt& st)
        {
            if (st.m_Kind == Stmt::Kind::Binding)
            {
                markType(st.m_Type, !st.m_Type.Reference() && !st.m_Type.Pointer());
            }
            if (st.m_Expr)
            {
                walkExpr(*st.m_Expr);
            }
            if (st.m_Condition)
            {
                walkExpr(*st.m_Condition);
            }
            if (st.m_Place)
            {
                walkExpr(*st.m_Place);
            }
            if (st.m_Init)
            {
                walkStmt(*st.m_Init);
            }
            if (st.m_Increment)
            {
                walkStmt(*st.m_Increment);
            }
            for (const auto& child : st.m_Statements)
            {
                if (child)
                {
                    walkStmt(*child);
                }
            }
            if (st.m_Body)
            {
                walkStmt(*st.m_Body);
            }
            if (st.m_Otherwise)
            {
                walkStmt(*st.m_Otherwise);
            }
        };
        walkExpr = [&](const Expr& e)
        {
            if ((e.m_Kind != Expr::Kind::Integer && e.m_Kind != Expr::Kind::Boolean &&
                 (e.m_Constant || e.m_FloatingConstant)) ||
                e.m_Kind == Expr::Kind::ArrayRepeat ||
                (e.m_Kind == Expr::Kind::Integer && e.m_Literal == Expr::Literal::Text && e.m_Type.StringView() &&
                 e.m_LinkName.Empty()) ||
                (e.m_Kind == Expr::Kind::Call && e.m_Text == "static_assert") ||
                e.m_LinkName == k_DeferredStaticAssertMark)
            {
                sawFoldedConst = true;
            }
            if (!e.m_LinkName.Empty())
            {
                if (const auto k_Cit = constByLink.find(e.m_LinkName); k_Cit != constByLink.end())
                {
                    mark(k_Cit->second, k_MDecl | k_MInline);
                }
            }
            const bool k_ReadsLayout = e.m_Kind == Expr::Kind::Initializer || e.m_Kind == Expr::Kind::Variant ||
                                       e.m_Kind == Expr::Kind::Match || e.m_Kind == Expr::Kind::Member ||
                                       e.m_Kind == Expr::Kind::New || e.m_Kind == Expr::Kind::Temporary ||
                                       e.m_Kind == Expr::Kind::PlaceValue || e.m_Kind == Expr::Kind::ArrayLiteral ||
                                       e.m_Kind == Expr::Kind::ArrayRepeat;
            markType(e.m_Type, k_ReadsLayout || (!e.m_Type.Reference() && !e.m_Type.Pointer()));
            if (e.m_Kind == Expr::Kind::Cast)
            {
                markType(e.m_CastType, true);
            }
            if (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall)
            {
                size_t calleeUnit = SIZE_MAX;
                const Function* callee = nullptr;
                if (e.m_InstanceCall && e.m_InstanceCall->m_Generic)
                {
                    callee = e.m_InstanceCall->m_Generic;
                    if (const auto k_Fit = unitOfFn.find(callee); k_Fit != unitOfFn.end())
                    {
                        calleeUnit = k_Fit->second;
                    }
                    for (const auto& ga : e.m_InstanceCall->m_Args)
                    {
                        markType(ga, true);
                    }
                }
                else if (!e.m_LinkName.Empty())
                {
                    if (const auto k_Lit = fnByLink.find(e.m_LinkName); k_Lit != fnByLink.end())
                    {
                        calleeUnit = k_Lit->second.first;
                        callee = k_Lit->second.second;
                    }
                }
                if (callee && calleeUnit != SIZE_MAX)
                {
                    uint8_t bits = k_MDecl;
                    if (callee->m_InlineHint == "inline" || callee->m_InlineHint == "always" ||
                        InlineProjection(*callee) != nullptr || callee->m_ConstFn || !callee->m_Generics.empty() ||
                        callee->m_OwnerGenerics != 0 || e.m_InstanceCall != nullptr)
                    {
                        bits |= k_MInline;
                    }
                    const bool k_MutOrBorrowParam = std::ranges::any_of(
                        callee->m_Parameters,
                        [](const Parameter& p)
                        {
                            return p.m_Type.m_Form == Type::Form::MutableReference ||
                                   (p.m_Type.Reference() && p.m_Type.m_Element && p.m_Type.m_Element->ContainsBorrow());
                        });
                    if (callee->m_Receiver || callee->m_ExportedReceiverView.m_Active || callee->m_BorrowSource ||
                        callee->m_BorrowCarried || callee->m_StoreInto || k_MutOrBorrowParam ||
                        callee->m_Result.ContainsBorrow() ||
                        std::ranges::any_of(callee->m_ReplacesParameters,
                                            [](bool b)
                                            {
                                                return b;
                                            }))
                    {
                        bits |= k_MBorrow;
                    }
                    mark(calleeUnit, bits);
                }
            }
            if (e.m_Count)
            {
                walkExpr(*e.m_Count);
            }
            if (e.m_UpdateBase)
            {
                walkExpr(*e.m_UpdateBase);
            }
            for (const auto& arg : e.m_Args)
            {
                if (arg)
                {
                    walkExpr(*arg);
                }
            }
            for (const auto& arm : e.m_Arms)
            {
                if (arm)
                {
                    if (arm->m_Guard)
                    {
                        walkExpr(*arm->m_Guard);
                    }
                    if (arm->m_Expr)
                    {
                        walkExpr(*arm->m_Expr);
                    }
                    if (arm->m_Body)
                    {
                        walkStmt(*arm->m_Body);
                    }
                }
            }
        };

        const auto& mod = program.m_Units[u]->m_Module;
        for (const auto& st : mod.m_Structures)
        {
            for (const auto& fld : st.m_Fields)
            {
                markType(fld.m_Type, !fld.m_Type.Reference() && !fld.m_Type.Pointer());
            }
        }
        for (const auto& en : mod.m_Enumerations)
        {
            for (const auto& v : en.m_Variants)
            {
                for (const auto& fld : v.m_Fields)
                {
                    markType(fld.m_Type, !fld.m_Type.Reference() && !fld.m_Type.Pointer());
                }
            }
        }
        for (const auto& f : mod.m_Functions)
        {
            for (const auto& p : f.m_Parameters)
            {
                markType(p.m_Type, false);
                if (p.m_HasDefault && p.m_DefaultExpr)
                {
                    walkExpr(*p.m_DefaultExpr);
                }
            }
            markType(f.m_Result, false);
            if (f.m_Body)
            {
                walkStmt(*f.m_Body);
            }
        }
        for (const auto& fp : mod.m_SynthesizedMethods)
        {
            if (fp)
            {
                for (const auto& p : fp->m_Parameters)
                {
                    markType(p.m_Type, false);
                    if (p.m_HasDefault && p.m_DefaultExpr)
                    {
                        walkExpr(*p.m_DefaultExpr);
                    }
                }
                markType(fp->m_Result, false);
                if (fp->m_Body)
                {
                    walkStmt(*fp->m_Body);
                }
            }
        }
        for (const auto& c : mod.m_Constants)
        {
            markType(c.m_Type, !c.m_Type.Reference() && !c.m_Type.Pointer());
            if (c.m_Expr)
            {
                // Checker::constant replaces a const fn's composite result with a
                // literal tree, erasing the callee link. Source literals and aliases
                // take the late path instead, so they need no additional inline
                // dependency here.
                if (!c.m_Late && CompositeConstant(c))
                {
                    sawFoldedConst = true;
                }
                walkExpr(*c.m_Expr);
            }
        }
        for (const auto& g : mod.m_Globals)
        {
            markType(g.m_Type, !g.m_Type.Reference() && !g.m_Type.Pointer());
            if (g.m_Initializer)
            {
                walkExpr(*g.m_Initializer);
            }
        }
        if (sawFoldedConst)
        {
            for (const size_t k_Dep : unitOrders[u])
            {
                if (unitHasInlineOrConst[k_Dep])
                {
                    mark(k_Dep, k_MDecl | k_MInline);
                }
                for (const auto& [k_SymName, k_Sym] : program.m_Units[k_Dep]->m_ImportedSymbols)
                {
                    (void)k_SymName;
                    if (k_Sym.m_Reexported && k_Sym.m_Unit < k_N && unitHasInlineOrConst[k_Sym.m_Unit])
                    {
                        mark(k_Sym.m_Unit, k_MDecl | k_MInline);
                    }
                }
            }
        }
    };

    const size_t k_Workers = FrontendWorkers(activeUnits.size());
    if (k_Workers <= 1 || activeUnits.size() < 4)
    {
        for (const size_t k_U : activeUnits)
        {
            k_ProcessUnit(k_U);
        }
    }
    else
    {
        (void)RunPool(k_Workers, activeUnits.size(),
                      [&](size_t idx)
                      {
                          k_ProcessUnit(activeUnits[idx]);
                          return true;
                      });
    }
    return {};
}

} // namespace Agni
