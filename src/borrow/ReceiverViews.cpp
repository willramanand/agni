#include "borrow/ReceiverViews.hpp"
#include "borrow/Work.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerPool.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::BorrowInternal
{

namespace
{
auto SamePackageUnits(const Program& program, size_t unitA, size_t unitB) -> bool
{
    return unitA < program.m_Units.size() && unitB < program.m_Units.size() && program.m_Units[unitA] &&
           program.m_Units[unitB] && SamePackage(*program.m_Units[unitA], *program.m_Units[unitB]);
}

auto RvLookupStruct(const Program& program, const Type& type) -> const Structure*
{
    if (!program.m_Structures || type.m_Form != Type::Form::Named)
    {
        return nullptr;
    }
    const std::string& full = type.m_Name.Str();
    if (const auto k_Found = program.m_Structures->find(full); k_Found != program.m_Structures->end())
    {
        return k_Found->second;
    }
    if (const size_t k_Lt = full.find('<'); k_Lt != std::string::npos)
    {
        if (const auto k_Found = program.m_Structures->find(std::string_view(full).substr(0, k_Lt));
            k_Found != program.m_Structures->end())
        {
            return k_Found->second;
        }
    }
    return nullptr;
}

auto RvEligibleMethod(const Program& program, const Function& f, const Structure*& outStruct) -> bool
{
    outStruct = nullptr;
    if (!f.m_Body || f.m_SummarySkipped || f.m_FnSummarySkipped || f.m_LazyBody.m_End > f.m_LazyBody.m_Start ||
        f.m_Placeholder || f.m_PartialBody || f.m_DefaultBodyTemplate || !f.m_Receiver || f.m_Parameters.empty() ||
        !f.m_Parameters[0].m_Type.Reference() || !f.m_Parameters[0].m_Type.m_Element ||
        f.m_CAbi != Function::CAbi::None || !f.m_DestructorTarget.empty() || f.m_Closure || f.m_AsyncFunction ||
        f.m_FreshLoan || f.m_CarriedView || f.m_ForeignSymbol || f.m_ForeignTable || f.m_StoreInto)
    {
        return false;
    }
    const Structure* st = RvLookupStruct(program, *f.m_Parameters[0].m_Type.m_Element);
    if (!st || st->m_CUnion || st->m_COpaque || st->m_CEnum || st->m_RefStruct)
    {
        return false;
    }
    outStruct = st;
    return true;
}

auto RvMergeEntry(std::vector<ReceiverViewEntry>& entries, const ReceiverViewEntry& entry) -> bool
{
    for (const auto& existing : entries)
    {
        if (existing.m_FieldIndices.size() <= entry.m_FieldIndices.size() &&
            std::equal(existing.m_FieldIndices.begin(), existing.m_FieldIndices.end(), entry.m_FieldIndices.begin()) &&
            (existing.m_Exclusive || !entry.m_Exclusive))
        {
            return false;
        }
    }
    bool merged = false;
    bool changed = false;
    size_t out = 0;
    for (size_t i = 0; i < entries.size(); ++i)
    {
        auto& existing = entries[i];
        if (existing.m_FieldIndices == entry.m_FieldIndices)
        {
            if (entry.m_Exclusive && !existing.m_Exclusive)
            {
                existing.m_Exclusive = true;
                changed = true;
            }
            if (out != i)
            {
                entries[out] = std::move(existing);
            }
            ++out;
            merged = true;
            continue;
        }
        if (entry.m_FieldIndices.size() < existing.m_FieldIndices.size() &&
            std::equal(entry.m_FieldIndices.begin(), entry.m_FieldIndices.end(), existing.m_FieldIndices.begin()) &&
            (entry.m_Exclusive || !existing.m_Exclusive))
        {
            changed = true;
            continue;
        }
        if (out != i)
        {
            entries[out] = std::move(existing);
        }
        ++out;
    }
    entries.resize(out);
    if (!merged)
    {
        entries.push_back(entry);
        changed = true;
    }
    return changed;
}

auto RvCoveredBy(const ReceiverView& written, const ReceiverViewEntry& used) -> bool
{
    for (const auto& allow : written.m_Entries)
    {
        if (allow.m_FieldIndices.size() <= used.m_FieldIndices.size() &&
            std::equal(allow.m_FieldIndices.begin(), allow.m_FieldIndices.end(), used.m_FieldIndices.begin()) &&
            (allow.m_Exclusive || !used.m_Exclusive))
        {
            return true;
        }
    }
    return false;
}

auto RvFormatField(const Structure* root, const std::vector<size_t>& path) -> std::string
{
    std::string out;
    const Structure* cur = root;
    for (const size_t k_Idx : path)
    {
        if (!cur || k_Idx >= cur->m_Fields.size())
        {
            return out.empty() ? "?" : out;
        }
        if (!out.empty())
        {
            out += '.';
        }
        out += cur->m_Fields[k_Idx].m_Name;
        cur = nullptr; // only resolve deeper if needed; field_indices below root
    }
    return out;
}

auto RvFormatEntryNames(const Program& program, const Structure* root, const ReceiverViewEntry& entry) -> std::string
{
    if (!entry.m_FieldNames.empty())
    {
        std::string out;
        for (const auto& n : entry.m_FieldNames)
        {
            if (!out.empty())
            {
                out += '.';
            }
            out += n;
        }
        return out;
    }
    std::string out;
    const Structure* cur = root;
    for (const size_t k_Idx : entry.m_FieldIndices)
    {
        if (!cur || k_Idx >= cur->m_Fields.size())
        {
            return out.empty() ? RvFormatField(root, entry.m_FieldIndices) : out;
        }
        if (!out.empty())
        {
            out += '.';
        }
        out += cur->m_Fields[k_Idx].m_Name;
        cur = RvLookupStruct(program, cur->m_Fields[k_Idx].m_Type);
    }
    return out;
}

struct RvSelfInfo
{
    bool m_Whole = false;
    Span m_WholeSpan{};
    std::vector<ReceiverViewEntry> m_Entries;
    std::vector<std::pair<const Function*, Span>> m_Edges;
};

struct RvMethodWalk
{
    const Program& m_Program;
    const ReceiverViewLookup& m_Lookup;
    const Structure* m_St;
    size_t m_UnitIdx;
    int m_SelfSym;
    RvSelfInfo m_Info;
    std::vector<size_t> m_RevScratch;
    std::vector<size_t> m_ChainScratch;

    auto ExtractMemberChain(const Expr& e, std::vector<size_t>& outIndices) -> bool
    {
        m_RevScratch.clear();
        const Expr* at = &e;
        while (at->m_Kind == Expr::Kind::Member)
        {
            if (!at->m_IsPlace || at->m_UnionMember || at->m_FieldIndices.empty() || at->m_Args.empty() ||
                !at->m_Args[0])
            {
                return false;
            }
            m_RevScratch.push_back(at->m_FieldIndices[0]);
            at = at->m_Args[0].Get();
        }
        if (at->m_Kind != Expr::Kind::Dereference || at->m_Args.size() != 1 || !at->m_Args[0] ||
            at->m_Args[0]->m_Kind != Expr::Kind::Name || at->m_Args[0]->m_Symbol != m_SelfSym ||
            !at->m_Args[0]->m_LinkName.Empty())
        {
            return false;
        }
        outIndices.assign(m_RevScratch.rbegin(), m_RevScratch.rend());
        const Structure* cur = m_St;
        for (size_t k = 0; k < outIndices.size(); ++k)
        {
            if (!cur || cur->m_CUnion || outIndices[k] >= cur->m_Fields.size())
            {
                return false;
            }
            if (k + 1 < outIndices.size())
            {
                cur = RvLookupStruct(m_Program, cur->m_Fields[outIndices[k]].m_Type);
            }
        }
        return !outIndices.empty();
    }

    [[nodiscard]]
    auto IsWholeSelfReceiver(const Expr& arg) const -> bool
    {
        const Expr* p = &arg;
        if (p->m_Kind == Expr::Kind::Borrow || p->m_Kind == Expr::Kind::Move)
        {
            if (p->m_Args.size() != 1 || !p->m_Args[0])
            {
                return false;
            }
            p = p->m_Args[0].Get();
        }
        if (p->m_Kind == Expr::Kind::Dereference && p->m_Args.size() == 1 && p->m_Args[0])
        {
            p = p->m_Args[0].Get();
        }
        return p->m_Kind == Expr::Kind::Name && p->m_Symbol == m_SelfSym && p->m_LinkName.Empty();
    }

    void MarkWhole(Span sp)
    {
        if (!m_Info.m_Whole)
        {
            m_Info.m_Whole = true;
            m_Info.m_WholeSpan = sp;
        }
    }

    void WalkExpr(const Expr& e, bool exclusiveCtx)
    {
        if (e.m_Kind == Expr::Kind::Member)
        {
            m_ChainScratch.clear();
            if (ExtractMemberChain(e, m_ChainScratch))
            {
                ReceiverViewEntry entry;
                entry.m_FieldIndices = m_ChainScratch;
                entry.m_Exclusive = exclusiveCtx;
                entry.m_Span = e.m_Span;
                RvMergeEntry(m_Info.m_Entries, entry);
                return;
            }
        }
        switch (e.m_Kind)
        {
        case Expr::Kind::Name:
            if (e.m_Symbol == m_SelfSym && e.m_LinkName.Empty())
            {
                MarkWhole(e.m_Span);
            }
            return;
        case Expr::Kind::Borrow:
        {
            const bool k_Mut = e.m_Type.m_Form == Type::Form::MutableReference;
            if (!e.m_Args.empty() && e.m_Args[0])
            {
                WalkExpr(*e.m_Args[0], k_Mut);
            }
            return;
        }
        case Expr::Kind::RawAddress:
        {
            const bool k_Mut = e.m_Type.m_Form == Type::Form::Pointer;
            if (!e.m_Args.empty() && e.m_Args[0])
            {
                WalkExpr(*e.m_Args[0], k_Mut);
            }
            return;
        }
        case Expr::Kind::Subslice:
            if (!e.m_Args.empty() && e.m_Args[0])
            {
                WalkExpr(*e.m_Args[0], e.m_Type.m_Form == Type::Form::MutableReference);
            }
            for (size_t ai = 1; ai < e.m_Args.size(); ++ai)
            {
                if (e.m_Args[ai])
                {
                    WalkExpr(*e.m_Args[ai], false);
                }
            }
            return;
        case Expr::Kind::Move:
            if (!e.m_Args.empty() && e.m_Args[0])
            {
                WalkExpr(*e.m_Args[0], true);
            }
            return;
        case Expr::Kind::Index:
            if (!e.m_Args.empty() && e.m_Args[0])
            {
                WalkExpr(*e.m_Args[0], exclusiveCtx);
            }
            for (size_t ai = 1; ai < e.m_Args.size(); ++ai)
            {
                if (e.m_Args[ai])
                {
                    WalkExpr(*e.m_Args[ai], false);
                }
            }
            return;
        case Expr::Kind::Call:
        {
            size_t startArg = 0;
            if (e.m_DynSlot == -1 && !e.m_Args.empty() && e.m_Args[0] && IsWholeSelfReceiver(*e.m_Args[0]))
            {
                const Function* callee = nullptr;
                size_t calleeUnit = SIZE_MAX;
                if (e.m_InstanceCall && e.m_InstanceCall->m_Generic)
                {
                    callee = e.m_InstanceCall->m_Generic;
                    if (const auto k_U = m_Lookup.m_UnitOf.find(callee); k_U != m_Lookup.m_UnitOf.end())
                    {
                        calleeUnit = k_U->second;
                    }
                }
                else if (!e.m_LinkName.Empty())
                {
                    if (const auto k_It = m_Lookup.m_ByLink.find(e.m_LinkName); k_It != m_Lookup.m_ByLink.end())
                    {
                        calleeUnit = k_It->second.first;
                        callee = k_It->second.second;
                    }
                }
                const Structure* calleeSt = nullptr;
                if (callee && callee->m_Receiver && !callee->m_Parameters.empty() &&
                    callee->m_Parameters[0].m_Type.Reference() && callee->m_Parameters[0].m_Type.m_Element)
                {
                    calleeSt = RvLookupStruct(m_Program, *callee->m_Parameters[0].m_Type.m_Element);
                }
                if (callee && calleeSt == m_St)
                {
                    startArg = 1;
                    if (SamePackageUnits(m_Program, calleeUnit, m_UnitIdx))
                    {
                        m_Info.m_Edges.emplace_back(callee, e.m_Span);
                    }
                    else if (callee->m_ExportedReceiverView.m_Active)
                    {
                        for (auto ce : callee->m_ExportedReceiverView.m_Entries)
                        {
                            ce.m_Span = e.m_Span;
                            RvMergeEntry(m_Info.m_Entries, ce);
                        }
                    }
                    else
                    {
                        MarkWhole(e.m_Span);
                    }
                }
            }
            for (size_t ai = startArg; ai < e.m_Args.size(); ++ai)
            {
                if (e.m_Args[ai])
                {
                    WalkExpr(*e.m_Args[ai], e.m_Args[ai]->m_Type.m_Form == Type::Form::MutableReference);
                }
            }
            for (const auto& arm : e.m_Arms)
            {
                if (arm->m_Guard)
                {
                    WalkExpr(*arm->m_Guard, false);
                }
                if (arm->m_Body)
                {
                    WalkStmt(*arm->m_Body);
                }
                if (arm->m_Expr)
                {
                    WalkExpr(*arm->m_Expr, false);
                }
            }
            return;
        }
        case Expr::Kind::Member:
        case Expr::Kind::Dereference:
            if (!e.m_Args.empty() && e.m_Args[0])
            {
                WalkExpr(*e.m_Args[0], exclusiveCtx);
            }
            return;
        case Expr::Kind::Integer:
        case Expr::Kind::Float:
        case Expr::Kind::Boolean:
        case Expr::Kind::Unary:
        case Expr::Kind::Binary:
        case Expr::Kind::Cast:
        case Expr::Kind::Initializer:
        case Expr::Kind::Null:
        case Expr::Kind::Present:
        case Expr::Kind::OptionalTest:
        case Expr::Kind::MethodCall:
        case Expr::Kind::Temporary:
        case Expr::Kind::PlaceValue:
        case Expr::Kind::New:
        case Expr::Kind::Variant:
        case Expr::Kind::Match:
        case Expr::Kind::Try:
        case Expr::Kind::Await:
        case Expr::Kind::ArrayLiteral:
        case Expr::Kind::ArrayRepeat:
        case Expr::Kind::Length:
        case Expr::Kind::PointerMethod:
            for (const auto& a : e.m_Args)
            {
                if (a)
                {
                    WalkExpr(*a, false);
                }
            }
            if (e.m_UpdateBase)
            {
                WalkExpr(*e.m_UpdateBase, false);
            }
            for (const auto& arm : e.m_Arms)
            {
                if (arm->m_Guard)
                {
                    WalkExpr(*arm->m_Guard, false);
                }
                if (arm->m_Body)
                {
                    WalkStmt(*arm->m_Body);
                }
                if (arm->m_Expr)
                {
                    WalkExpr(*arm->m_Expr, false);
                }
            }
            return;
        }
    }

    void WalkStmt(const Stmt& s)
    {
        if (s.m_Kind == Stmt::Kind::Assign)
        {
            if (s.m_Place)
            {
                WalkExpr(*s.m_Place, true);
            }
            if (s.m_Expr)
            {
                WalkExpr(*s.m_Expr, false);
            }
        }
        else
        {
            if (s.m_Condition)
            {
                WalkExpr(*s.m_Condition, false);
            }
            if (s.m_Place)
            {
                WalkExpr(*s.m_Place, false);
            }
            if (s.m_Expr)
            {
                WalkExpr(*s.m_Expr, false);
            }
        }
        for (const auto& child : s.m_Statements)
        {
            if (child)
            {
                WalkStmt(*child);
            }
        }
        if (s.m_Body)
        {
            WalkStmt(*s.m_Body);
        }
        if (s.m_Otherwise)
        {
            WalkStmt(*s.m_Otherwise);
        }
        if (s.m_Init)
        {
            WalkStmt(*s.m_Init);
        }
        if (s.m_Increment)
        {
            WalkStmt(*s.m_Increment);
        }
    }
};

} // namespace
// L-OWN.8: unified call-site receiver-view resolution shared by borrow checking
// and diagnostics. Same-package callers see package-inferred receiver views
// (falling back to explicit `exported_receiver_view` when inactive);
// cross-package callers strictly see `exported_receiver_view`.
auto ResolveCallReceiverView(const Program& program, const ReceiverViewLookup* receiverViews, size_t currentUnit,
                             const Expr& call) -> ResolvedCallReceiverView
{
    ResolvedCallReceiverView out;
    if (!receiverViews || call.m_DynSlot != -1 || call.m_Args.empty() || !call.m_Args[0])
    {
        return out;
    }
    const auto [k_CalleeUnit, k_Callee] = receiverViews->Callee(call);
    out.m_Callee = k_Callee;
    out.m_CalleeUnit = k_CalleeUnit;
    if (!k_Callee || k_CalleeUnit == SIZE_MAX || k_CalleeUnit >= program.m_Units.size() ||
        currentUnit >= program.m_Units.size())
    {
        return out;
    }
    out.m_SamePackage = SamePackageUnits(program, k_CalleeUnit, currentUnit);
    if (!call.m_Args[0]->m_Type.Reference() || !call.m_Args[0]->m_Type.m_Element ||
        call.m_Args[0]->m_Type.m_Element->ContainsBorrow() || call.m_Args[0]->m_Type.m_Element->ContainsResult())
    {
        return out;
    }
    const ReceiverView* candidate = nullptr;
    if (k_Callee->m_ExportedReceiverView.m_Active)
    {
        candidate = &k_Callee->m_ExportedReceiverView;
    }
    else if (out.m_SamePackage && k_Callee->m_InferredReceiverView.m_Active)
    {
        candidate = &k_Callee->m_InferredReceiverView;
    }
    if (candidate && !(call.m_BorrowSource == 0 && call.m_Type.ContainsBorrow() && candidate->m_Entries.empty()))
    {
        out.m_View = candidate;
    }
    return out;
}

void InferReceiverViews(Program& program, const ReceiverViewLookup& lookup, const std::vector<size_t>& order,
                        size_t workers)
{
    struct UnitMethod
    {
        size_t m_UnitIdx;
        Function* m_Fn;
        const Structure* m_St;
        RvSelfInfo m_Info;
    };
    std::vector<std::vector<UnitMethod>> perUnit(order.size());
    const auto k_ScanUnit = [&](size_t oi)
    {
        const size_t k_UnitIdx = order[oi];
        auto& unit = *program.m_Units[k_UnitIdx];
        auto& out = perUnit[oi];
        const auto k_RegisterFn = [&](Function& f)
        {
            if (f.m_SummarySkipped || f.m_FnSummarySkipped)
            {
                return;
            }
            f.m_InferredReceiverView = {};
            const Structure* st = nullptr;
            if (!RvEligibleMethod(program, f, st))
            {
                return;
            }
            const int k_SelfSym = f.m_Parameters[0].m_Symbol;
            if (k_SelfSym < 0)
            {
                return;
            }
            RvMethodWalk walker{program, lookup, st, k_UnitIdx, k_SelfSym, {}, {}, {}};
            walker.WalkStmt(*f.m_Body);
            out.push_back({k_UnitIdx, &f, st, std::move(walker.m_Info)});
        };
        for (auto& f : unit.m_Module.m_Functions)
        {
            k_RegisterFn(f);
        }
        for (const auto& fp : unit.m_Module.m_SynthesizedMethods)
        {
            if (fp)
            {
                k_RegisterFn(*fp);
            }
        }
    };
    if (workers > 1 && order.size() >= 4 && !ThreadScopesBound())
    {
        (void)RunFrontendPool(workers, order.size(),
                              [&](size_t oi)
                              {
                                  k_ScanUnit(oi);
                                  return true;
                              });
    }
    else
    {
        for (size_t oi = 0; oi < order.size(); ++oi)
        {
            k_ScanUnit(oi);
        }
    }
    size_t totalMethods = 0;
    for (const auto& v : perUnit)
    {
        totalMethods += v.size();
    }
    if (totalMethods == 0)
    {
        return;
    }
    std::unordered_map<const Function*, RvSelfInfo> infoMap;
    infoMap.reserve(totalMethods);
    std::vector<std::tuple<size_t, Function*, const Structure*>> methods;
    methods.reserve(totalMethods);
    for (auto& v : perUnit)
    {
        for (auto& m : v)
        {
            infoMap.emplace(m.m_Fn, std::move(m.m_Info));
            methods.emplace_back(m.m_UnitIdx, m.m_Fn, m.m_St);
        }
    }
    // Monotone worklist fixpoint across same-unit call edges.
    bool changed = true;
    while (changed)
    {
        changed = false;
        for (const auto& [k_UnitIdx, k_F, k_St] : methods)
        {
            (void)k_UnitIdx;
            (void)k_St;
            auto& callerInfo = infoMap.at(k_F);
            if (callerInfo.m_Whole)
            {
                continue;
            }
            for (const auto& [k_Callee, k_CallSpan] : callerInfo.m_Edges)
            {
                const auto k_CalleeIt = infoMap.find(k_Callee);
                if (k_CalleeIt != infoMap.end())
                {
                    if (k_CalleeIt->second.m_Whole)
                    {
                        callerInfo.m_Whole = true;
                        callerInfo.m_WholeSpan = k_CallSpan;
                        changed = true;
                        break;
                    }
                    for (auto ce : k_CalleeIt->second.m_Entries)
                    {
                        ce.m_Span = k_CallSpan;
                        if (RvMergeEntry(callerInfo.m_Entries, ce))
                        {
                            changed = true;
                        }
                    }
                }
                else if (k_Callee->m_InferredReceiverView.m_Active)
                {
                    for (auto ce : k_Callee->m_InferredReceiverView.m_Entries)
                    {
                        ce.m_Span = k_CallSpan;
                        if (RvMergeEntry(callerInfo.m_Entries, ce))
                        {
                            changed = true;
                        }
                    }
                }
                else
                {
                    callerInfo.m_Whole = true;
                    callerInfo.m_WholeSpan = k_CallSpan;
                    changed = true;
                    break;
                }
            }
        }
    }
    for (const auto& [k_UnitIdx, k_F, k_St] : methods)
    {
        auto& info = infoMap.at(k_F);
        if (!info.m_Whole)
        {
            k_F->m_InferredReceiverView.m_Active = true;
            k_F->m_InferredReceiverView.m_Entries = info.m_Entries;
        }
        else
        {
            k_F->m_InferredReceiverView = {};
        }
        if (k_F->m_ReceiverViewWritten && k_F->m_ExportedReceiverView.m_Active)
        {
            auto& source = *program.m_Units[k_UnitIdx]->m_Source;
            RecoverBorrow(source,
                          [&]
                          {
                              if (info.m_Whole)
                              {
                                  FailBorrow(source, "E0201",
                                             "method body uses whole `self`, which exceeds its written "
                                             "receiver view",
                                             info.m_WholeSpan);
                                  return;
                              }
                              for (const auto& used : info.m_Entries)
                              {
                                  if (!RvCoveredBy(k_F->m_ExportedReceiverView, used))
                                  {
                                      const std::string k_Field = RvFormatEntryNames(program, k_St, used);
                                      FailBorrow(source, "E0201",
                                                 std::string(used.m_Exclusive ? "method mutably borrows `self."
                                                                              : "method borrows `self.") +
                                                     k_Field + "`, which is not permitted by its receiver view",
                                                 used.m_Span);
                                      return;
                                  }
                              }
                          });
            if (BorrowAborted())
            {
                return;
            }
        }
    }
}

ReceiverViewLookup::ReceiverViewLookup(const Program& program)
{
    size_t totalFns = 0;
    for (const auto& u : program.m_Units)
    {
        totalFns += u->m_Module.m_Functions.size() + u->m_Module.m_SynthesizedMethods.size();
    }
    m_UnitOf.reserve(totalFns);
    m_ByLink.reserve(totalFns);
    for (size_t u = 0; u < program.m_Units.size(); ++u)
    {
        const auto& unit = *program.m_Units[u];
        const auto k_ContainsRole = [&](LangItem role)
        {
            return std::ranges::any_of(unit.m_Module.m_Structures,
                                       [&](const Structure& decl)
                                       {
                                           return program.LangStruct(role) == &decl;
                                       });
        };
        const bool k_LocalTasks = unit.m_ShippedStd && program.LangStruct(LangItem::Task) &&
                                  k_ContainsRole(LangItem::Task) && k_ContainsRole(LangItem::LocalExecutor);
        for (const auto& f : program.m_Units[u]->m_Module.m_Functions)
        {
            // The trusted contract covers only these declarations in the
            // defining unit of both sealed types. Callers use identity.
            if (k_LocalTasks && f.m_PublicSymbol && !f.m_Poisoned)
            {
                if (f.m_Name == "Task.new" && f.m_Parameters.size() == 1)
                {
                    m_TaskNew = &f;
                }
                else if (f.m_Name == "Task.take" && f.m_Parameters.size() == 1)
                {
                    m_TaskTake = &f;
                }
                else if (f.m_Name == "LocalExecutor.spawn_in" && f.m_Parameters.size() == 2)
                {
                    m_TaskSpawn = &f;
                }
                else if (f.m_Name == "LocalExecutor.run" && f.m_Parameters.size() == 1)
                {
                    m_TaskRun = &f;
                }
            }
            m_UnitOf.emplace(&f, u);
            if (!f.m_LinkName.empty())
            {
                m_ByLink.emplace(f.m_LinkName, std::pair{u, &f});
            }
        }
        for (const auto& fp : program.m_Units[u]->m_Module.m_SynthesizedMethods)
        {
            if (fp)
            {
                m_UnitOf.emplace(fp.get(), u);
                if (!fp->m_LinkName.empty())
                {
                    m_ByLink.emplace(fp->m_LinkName, std::pair{u, fp.get()});
                }
            }
        }
    }
}

} // namespace Agni::BorrowInternal
