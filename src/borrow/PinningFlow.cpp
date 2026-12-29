#include "borrow/PinningInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/Cfg.hpp"
#include "DiagnosticRules.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::Pinning::Detail
{

FunctionPinChecker::FunctionPinChecker(const Program& program, const FixedIndex& fixed, const FnLookup& lookup,
                                       const PinParamOverride* overrides, Source& source, const Function& fn)
    : m_Program(program), m_Fixed(fixed), m_Lookup(lookup), m_Overrides(overrides), m_Source(source), m_Fn(fn)
{
    for (const auto& p : fn.m_Parameters)
    {
        if (p.m_Symbol >= 0)
        {
            m_SymbolTypes[p.m_Symbol] = p.m_Type;
            m_SymbolNames[p.m_Symbol] = p.m_Name;
        }
    }
    for (size_t i = 0; i < fn.m_Parameters.size(); ++i)
    {
        if (fn.m_Parameters[i].m_Symbol >= 0 && IsPinParameter(program, lookup, overrides, &fn, i) &&
            fn.m_Parameters[i].m_Type.m_Form == Type::Form::MutableReference && fn.m_Parameters[i].m_Type.m_Element)
        {
            m_EntryMustPinRefs.insert(fn.m_Parameters[i].m_Symbol);
            if (IsPinKindUnsafeForMove(ClassifyType(program, fixed, *fn.m_Parameters[i].m_Type.m_Element, &fn)))
            {
                m_EntryPinRefs.emplace(fn.m_Parameters[i].m_Symbol, PinRefInfo{fn.m_Parameters[i].m_Span});
            }
        }
    }
}

void FunctionPinChecker::Run()
{
    if (!m_Fn.m_Body)
    {
        return;
    }
    BorrowCfg::Forward cfg = BorrowCfg::BuildForward(*m_Fn.m_Body);
    const auto k_Ranks = BorrowCfg::ForwardRank(cfg);
    std::vector<uint32_t> order;
    order.reserve(cfg.m_Blocks.size());
    for (uint32_t b = 0; b < cfg.m_Blocks.size(); ++b)
    {
        if (k_Ranks[b] != UINT32_MAX)
        {
            order.push_back(b);
        }
    }
    std::sort(order.begin(), order.end(),
              [&](uint32_t a, uint32_t b)
              {
                  return k_Ranks[a] < k_Ranks[b];
              });

    std::vector<FlowState> blockIn(cfg.m_Blocks.size());
    std::vector<FlowState> blockOut(cfg.m_Blocks.size());
    std::vector<uint8_t> hasOut(cfg.m_Blocks.size(), 0);
    if (!cfg.m_Blocks.empty())
    {
        blockIn[0].m_PinRefs = m_EntryPinRefs;
        blockIn[0].m_MustPinRefs = m_EntryMustPinRefs;
        blockIn[0].m_UnsafeDepth = (m_Fn.m_Body && m_Fn.m_Body->m_UnsafeBlock) ? 1 : 0;
    }

    // Per-block outgoing match/if-let binding state propagated along outgoing
    // edges.
    std::vector<bool> blkMatchPin(cfg.m_Blocks.size(), false);
    std::vector<bool> blkMatchMustPin(cfg.m_Blocks.size(), false);
    std::vector<std::vector<TrackedPlace>> blkMatchPlaces(cfg.m_Blocks.size());

    // Fixed-point forward CFG pass (check only on final pass once state
    // stabilizes).
    bool changed = true;
    size_t iter = 0;
    const size_t k_MaxIters = cfg.m_Blocks.size() * 4 + 8;
    while (changed && iter < k_MaxIters)
    {
        changed = false;
        ++iter;
        for (const uint32_t k_B : order)
        {
            FlowState inState;
            if (k_B == 0)
            {
                inState.m_PinRefs = m_EntryPinRefs;
                inState.m_MustPinRefs = m_EntryMustPinRefs;
                inState.m_UnsafeDepth = (m_Fn.m_Body && m_Fn.m_Body->m_UnsafeBlock) ? 1 : 0;
            }
            else
            {
                bool havePred = false;
                for (const auto& edge : cfg.BlockPredecessors(k_B))
                {
                    if (edge.m_From >= blockOut.size() || !hasOut[edge.m_From])
                    {
                        continue;
                    }
                    FlowState edgeState = blockOut[edge.m_From];
                    const auto& pred = cfg.m_Blocks[edge.m_From];
                    if (pred.m_Branch == BorrowCfg::ForwardBlock::Branch::If && pred.m_Stmt &&
                        pred.m_Stmt->m_Kind == Stmt::Kind::IfLet && edge.m_Index == 0)
                    {
                        ApplyIfLetBinding(*pred.m_Stmt, blkMatchPin[edge.m_From], blkMatchMustPin[edge.m_From],
                                          blkMatchPlaces[edge.m_From], edgeState);
                    }
                    else if (pred.m_Branch == BorrowCfg::ForwardBlock::Branch::Match && pred.m_Stmt &&
                             pred.m_Stmt->m_Expr && edge.m_Index < pred.m_Stmt->m_Expr->m_Arms.size() &&
                             pred.m_Stmt->m_Expr->m_Arms[edge.m_Index])
                    {
                        BindArmPatterns(*pred.m_Stmt->m_Expr->m_Arms[edge.m_Index], blkMatchPin[edge.m_From],
                                        blkMatchMustPin[edge.m_From], blkMatchPlaces[edge.m_From], edgeState);
                    }
                    if (!havePred)
                    {
                        inState = std::move(edgeState);
                        havePred = true;
                    }
                    else
                    {
                        inState.JoinFrom(edgeState);
                    }
                }
            }
            FlowState cur = inState;
            m_LastMatchScrutineePin = false;
            m_LastMatchScrutineeMustPin = false;
            m_LastMatchScrutineePlaces.clear();
            RunBlock(cfg, cfg.m_Blocks[k_B], cur, false);
            if (!hasOut[k_B] || !(cur == blockOut[k_B]) || !(inState == blockIn[k_B]) ||
                blkMatchPin[k_B] != m_LastMatchScrutineePin || blkMatchMustPin[k_B] != m_LastMatchScrutineeMustPin ||
                !FlowState::OriginListEq(blkMatchPlaces[k_B], m_LastMatchScrutineePlaces))
            {
                blockIn[k_B] = std::move(inState);
                blockOut[k_B] = std::move(cur);
                blkMatchPin[k_B] = m_LastMatchScrutineePin;
                blkMatchMustPin[k_B] = m_LastMatchScrutineeMustPin;
                blkMatchPlaces[k_B] = m_LastMatchScrutineePlaces;
                hasOut[k_B] = 1;
                changed = true;
            }
        }
    }

    // Final deterministic pass emitting diagnostics along reachable blocks in
    // rank order.
    for (const uint32_t k_B : order)
    {
        FlowState cur = blockIn[k_B];
        RunBlock(cfg, cfg.m_Blocks[k_B], cur, true);
    }
}

void FunctionPinChecker::Emit(const DiagnosticRules::Rule& rule, Span span, std::string msg, std::string op,
                              std::string note, std::string place, Span originSpan, std::string originMsg)
{
    const uint64_t k_Key = (static_cast<uint64_t>(span.m_Start) << 32u) ^ static_cast<uint64_t>(span.m_End) ^
                           std::hash<std::string_view>{}(rule.m_Name);
    if (!m_EmittedKeys.insert(k_Key).second)
    {
        return;
    }
    auto d = DiagnosticRules::Error(m_Source, rule, span, std::move(msg), std::move(op), std::move(note));
    if (d.m_Facts)
    {
        d.m_Facts->m_Place = std::move(place);
        if (originSpan.m_Start < originSpan.m_End && originSpan.m_End <= m_Source.m_Text.size())
        {
            d.m_Facts->m_Origin.push_back({"pin", m_Source.Locate(originSpan), std::move(originMsg)});
        }
    }
    m_Source.m_Diagnostics.push_back(std::move(d));
}

auto FunctionPinChecker::ResolveCallee(const Expr& e) const -> const Function*
{
    if (e.m_InstanceCall && e.m_InstanceCall->m_Generic)
    {
        return e.m_InstanceCall->m_Generic;
    }
    if (!e.m_LinkName.Empty())
    {
        if (const auto k_It = m_Lookup.m_ByLink.find(e.m_LinkName); k_It != m_Lookup.m_ByLink.end())
        {
            return k_It->second;
        }
    }
    if (!e.m_Text.empty())
    {
        if (const auto k_It = m_Lookup.m_ByName.find(e.m_Text); k_It != m_Lookup.m_ByName.end())
        {
            return k_It->second;
        }
    }
    return nullptr;
}

// Attempts to build a tracked place chain for `e` under P1.
// Returns false if `e` passes through an untracked indirection (index_mut
// call, cell, plain
// `&mut`, raw pointer outside `unsafe`).
auto FunctionPinChecker::ExtractTrackedPlace(const Expr& e, const FlowState& state, TrackedPlace& out,
                                             bool allowUnpinnedRawInUnsafe, bool allowRefOrigin) const -> bool
{
    switch (e.m_Kind)
    {
    case Expr::Kind::Name:
        if (e.m_Symbol >= 0 && e.m_LinkName.Empty())
        {
            out.m_Symbol = e.m_Symbol;
            out.m_Steps.clear();
            out.m_PinnedAt = e.m_Span;
            return true;
        }
        return false;
    case Expr::Kind::Member:
        if (!e.m_Args.empty() && e.m_Args[0])
        {
            if (!ExtractTrackedPlace(*e.m_Args[0], state, out, allowUnpinnedRawInUnsafe, allowRefOrigin))
            {
                return false;
            }
            out.m_Steps.push_back({PlaceStep::Kind::Field, e.m_Text});
            out.m_PinnedAt = e.m_Span;
            return true;
        }
        return false;
    case Expr::Kind::Index:
        // Only fixed-size array indexing (`Type::Form::Array`, non-slice) is
        // structurally tracked.
        if (!e.m_Args.empty() && e.m_Args[0] && e.m_Args[0]->m_Type.m_Form == Type::Form::Array &&
            e.m_Args[0]->m_Type.m_Length != Type::k_Unsized)
        {
            if (!ExtractTrackedPlace(*e.m_Args[0], state, out, allowUnpinnedRawInUnsafe, allowRefOrigin))
            {
                return false;
            }
            out.m_Steps.push_back({PlaceStep::Kind::ArrayElem, ""});
            out.m_PinnedAt = e.m_Span;
            return true;
        }
        return false;
    case Expr::Kind::Dereference:
        if (!e.m_Args.empty() && e.m_Args[0])
        {
            const Expr& ptr = *e.m_Args[0];
            Type ptrType = ptr.m_Type;
            if (ptrType.m_Form == Type::Form::Named && ptrType.m_Name.Empty() && ptr.m_Kind == Expr::Kind::Name &&
                ptr.m_Symbol >= 0)
            {
                if (const auto k_Sit = m_SymbolTypes.find(ptr.m_Symbol); k_Sit != m_SymbolTypes.end())
                {
                    ptrType = k_Sit->second;
                }
            }
            if (ptrType.m_Form == Type::Form::Owner)
            {
                if (!ExtractTrackedPlace(ptr, state, out, allowUnpinnedRawInUnsafe, allowRefOrigin))
                {
                    return false;
                }
                out.m_Steps.push_back({PlaceStep::Kind::DerefOwn, ""});
                out.m_PinnedAt = e.m_Span;
                return true;
            }
            if (ptrType.m_Form == Type::Form::MutableReference && ptr.m_Kind == Expr::Kind::Name && ptr.m_Symbol >= 0 &&
                (allowRefOrigin
                     ? (state.m_MustPinRefs.contains(ptr.m_Symbol) || state.m_RefOrigins.contains(ptr.m_Symbol))
                     : state.m_PinRefs.contains(ptr.m_Symbol)))
            {
                out.m_Symbol = ptr.m_Symbol;
                out.m_Steps = {{PlaceStep::Kind::DerefPinRef, ""}};
                out.m_PinnedAt = e.m_Span;
                return true;
            }
            if (allowUnpinnedRawInUnsafe && state.m_UnsafeDepth > 0 &&
                (ptrType.m_Form == Type::Form::Pointer || ptrType.m_Form == Type::Form::ConstPointer))
            {
                if (ExtractTrackedPlace(ptr, state, out, allowUnpinnedRawInUnsafe, allowRefOrigin))
                {
                    out.m_Steps.push_back({PlaceStep::Kind::DerefPinRef, "raw"});
                    out.m_PinnedAt = e.m_Span;
                    return true;
                }
            }
        }
        return false;
    case Expr::Kind::Cast:
        if (!e.m_Args.empty() && e.m_Args[0] && e.m_Args[0]->m_IsPlace)
        {
            return ExtractTrackedPlace(*e.m_Args[0], state, out, allowUnpinnedRawInUnsafe, allowRefOrigin);
        }
        return false;
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Call:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Initializer:
    case Expr::Kind::Null:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::Move:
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
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
    case Expr::Kind::PointerMethod:
        return false;
    }
}

auto FunctionPinChecker::ProjectOrigins(const std::vector<TrackedPlace>& bases, const std::vector<PlaceStep>& tail)
    -> std::vector<TrackedPlace>
{
    std::vector<TrackedPlace> out;
    out.reserve(bases.size());
    for (const auto& b : bases)
    {
        TrackedPlace p = b;
        p.m_Steps.insert(p.m_Steps.end(), tail.begin(), tail.end());
        out.push_back(std::move(p));
    }
    return out;
}

// Records `place` as pinned, also propagating through all `ref_origins` if
// rooted at `DerefPinRef`.
void FunctionPinChecker::RecordPinningPlace(TrackedPlace place, Span pinnedAt, FlowState& state) const
{
    place.m_PinnedAt = pinnedAt;
    if (!place.m_Steps.empty() && place.m_Steps[0].m_Kind == PlaceStep::Kind::DerefPinRef)
    {
        if (const auto k_It = state.m_RefOrigins.find(place.m_Symbol); k_It != state.m_RefOrigins.end())
        {
            for (const auto& base : k_It->second)
            {
                TrackedPlace resolved = base;
                resolved.m_Steps.insert(resolved.m_Steps.end(), place.m_Steps.begin() + 1, place.m_Steps.end());
                resolved.m_PinnedAt = pinnedAt;
                state.AddPinned(std::move(resolved));
            }
        }
        if (place.m_Symbol >= 0)
        {
            state.m_PinRefs.try_emplace(place.m_Symbol, PinRefInfo{pinnedAt});
            state.m_MustPinRefs.insert(place.m_Symbol);
        }
    }
    state.AddPinned(std::move(place));
}

// Checks whether `p` extracted from `target` conflicts with an active pin or
// `DerefPinRef`.
void FunctionPinChecker::CheckTrackedPlaceMove(const Expr& target, const TrackedPlace& p, Span diagSpan,
                                               const FlowState& state, bool emitDiags)
{
    if (!p.m_Steps.empty() && p.m_Steps[0].m_Kind == PlaceStep::Kind::DerefPinRef &&
        IsPinKindUnsafeForMove(ClassifyType(m_Program, m_Fixed, target.m_Type, &m_Fn)))
    {
        if (emitDiags)
        {
            const auto k_RefIt = state.m_PinRefs.find(p.m_Symbol);
            const Span k_OrigSpan = k_RefIt != state.m_PinRefs.end() ? k_RefIt->second.m_PinnedAt : Span{};
            Emit(DiagnosticRules::k_PinMove, diagSpan, "cannot move pinned value through reference", "pin.move",
                 "Values behind a pinned '&mut' cannot be moved or swapped out.", target.m_Text, k_OrigSpan,
                 k_OrigSpan.m_End > k_OrigSpan.m_Start ? "pinned here" : "");
        }
        return;
    }
    const TrackedPlace* pinned = state.FindOverlap(p);
    if (!pinned && p.m_Symbol >= 0 && !p.m_Steps.empty() && p.m_Steps[0].m_Kind == PlaceStep::Kind::DerefPinRef)
    {
        if (const auto k_It = state.m_RefOrigins.find(p.m_Symbol); k_It != state.m_RefOrigins.end())
        {
            for (const auto& base : k_It->second)
            {
                TrackedPlace resolved = base;
                resolved.m_Steps.insert(resolved.m_Steps.end(), p.m_Steps.begin() + 1, p.m_Steps.end());
                pinned = state.FindOverlap(resolved);
                if (pinned)
                {
                    break;
                }
            }
        }
    }
    if (pinned && emitDiags)
    {
        const auto k_NameIt = m_SymbolNames.find(p.m_Symbol);
        const std::string k_Label = k_NameIt != m_SymbolNames.end() ? k_NameIt->second : target.m_Text;
        Emit(DiagnosticRules::k_PinMove, diagSpan, "cannot move '" + k_Label + "' after it has been pinned", "pin.move",
             "A pinned value must remain at its address until overwritten or "
             "dropped in place.",
             k_Label, pinned->m_PinnedAt, "pinned here");
    }
}

// Detects dereference rooted directly inside an `own T` handle (`*b`,
// `(*b).field`, ...).
auto FunctionPinChecker::RootedInsideOwn(const Expr& e) const -> bool
{
    const Expr* cur = &e;
    while (cur)
    {
        if (cur->m_Kind == Expr::Kind::Dereference && !cur->m_Args.empty() && cur->m_Args[0])
        {
            if (cur->m_Args[0]->m_Type.m_Form == Type::Form::Owner)
            {
                return true;
            }
            cur = cur->m_Args[0].Get();
            continue;
        }
        if ((cur->m_Kind == Expr::Kind::Member || cur->m_Kind == Expr::Kind::Index) && !cur->m_Args.empty())
        {
            cur = cur->m_Args[0].Get();
            continue;
        }
        break;
    }
    return false;
}

auto FunctionPinChecker::EvalExpr(const Expr& e, FlowState& state, bool emitDiags) -> bool
{
    return EvalExprExt(e, state, emitDiags).m_IsPinRef;
}

// Evaluates `e` in forward order and returns pin-ref status and tracked place
// origin.
auto FunctionPinChecker::EvalExprExt(const Expr& e, FlowState& state, bool emitDiags) -> FunctionPinChecker::ExprValue
{
    switch (e.m_Kind)
    {
    case Expr::Kind::Borrow:
    {
        if (e.m_Args.empty() || !e.m_Args[0])
        {
            return {};
        }
        const bool k_IsMut = e.m_Type.m_Form == Type::Form::MutableReference ||
                             (e.m_Type.m_Form == Type::Form::Named && e.m_Type.m_Name.Empty() && e.m_Text == "&mut");
        const Expr& target = *e.m_Args[0];
        if (!k_IsMut)
        {
            EvalExprExt(target, state, emitDiags);
            return {};
        }
        TrackedPlace p;
        bool isPin = false;
        bool mustPin = false;
        std::vector<TrackedPlace> origins;
        if (ExtractTrackedPlace(target, state, p, true, true))
        {
            if (!p.m_Steps.empty() && p.m_Steps[0].m_Kind == PlaceStep::Kind::DerefPinRef)
            {
                isPin = state.m_PinRefs.contains(p.m_Symbol);
                mustPin = state.m_MustPinRefs.contains(p.m_Symbol);
                if (const auto k_It = state.m_RefOrigins.find(p.m_Symbol); k_It != state.m_RefOrigins.end())
                {
                    const std::vector<PlaceStep> k_Tail(p.m_Steps.begin() + 1, p.m_Steps.end());
                    origins = ProjectOrigins(k_It->second, k_Tail);
                    if (!origins.empty() && std::ranges::all_of(origins,
                                                                [&](const TrackedPlace& op)
                                                                {
                                                                    return state.FindOverlap(op) != nullptr;
                                                                }))
                    {
                        isPin = true;
                        mustPin = true;
                    }
                    else if (std::ranges::any_of(origins,
                                                 [&](const TrackedPlace& op)
                                                 {
                                                     return state.FindOverlap(op) != nullptr;
                                                 }))
                    {
                        isPin = true;
                    }
                }
            }
            else
            {
                origins.push_back(p);
                isPin = state.FindOverlap(p) != nullptr;
                mustPin = isPin;
            }
        }
        else
        {
            const Expr* cur = &target;
            while ((cur->m_Kind == Expr::Kind::Member || cur->m_Kind == Expr::Kind::Index) && !cur->m_Args.empty() &&
                   cur->m_Args[0])
            {
                for (size_t k = 1; k < cur->m_Args.size(); ++k)
                {
                    if (cur->m_Args[k])
                    {
                        EvalExprExt(*cur->m_Args[k], state, emitDiags);
                    }
                }
                cur = cur->m_Args[0].Get();
            }
            if (cur->m_Kind == Expr::Kind::Dereference && !cur->m_Args.empty() && cur->m_Args[0] &&
                cur->m_Type.m_Form != Type::Form::Owner)
            {
                const ExprValue k_Base = EvalExprExt(*cur->m_Args[0], state, emitDiags);
                isPin = k_Base.m_IsPinRef;
                mustPin = k_Base.m_MustPinRef;
                origins = k_Base.m_RefOrigins;
            }
            else
            {
                EvalExprExt(target, state, emitDiags);
            }
        }
        std::optional<Type> pointeeOpt;
        if (e.m_Type.m_Element)
        {
            pointeeOpt = *e.m_Type.m_Element;
        }
        else if (k_IsMut && target.m_Kind == Expr::Kind::Dereference && !target.m_Args.empty() && target.m_Args[0] &&
                 target.m_Args[0]->m_Kind == Expr::Kind::Name && target.m_Args[0]->m_Symbol >= 0)
        {
            if (const auto k_Sit = m_SymbolTypes.find(target.m_Args[0]->m_Symbol);
                k_Sit != m_SymbolTypes.end() && k_Sit->second.m_Element)
            {
                pointeeOpt = *k_Sit->second.m_Element;
            }
        }
        else if (k_IsMut && target.m_Kind == Expr::Kind::Name && target.m_Symbol >= 0)
        {
            if (const auto k_Sit = m_SymbolTypes.find(target.m_Symbol); k_Sit != m_SymbolTypes.end())
            {
                pointeeOpt = k_Sit->second;
            }
        }
        if (!pointeeOpt || !IsPinKindUnsafeForMove(ClassifyType(m_Program, m_Fixed, *pointeeOpt, &m_Fn)))
        {
            isPin = false;
            mustPin = false;
        }
        return {isPin, mustPin, std::move(origins)};
    }
    case Expr::Kind::Move:
    {
        if (e.m_Args.empty() || !e.m_Args[0])
        {
            return {};
        }
        const Expr& target = *e.m_Args[0];
        if (target.m_Type.m_Form == Type::Form::MutableReference)
        {
            return EvalExprExt(target, state, emitDiags);
        }
        // P2: Moving a Fixed/MaybeFixed value out of an `own T` box is always
        // illegal.
        if (RootedInsideOwn(target) && IsPinKindUnsafeForMove(ClassifyType(m_Program, m_Fixed, target.m_Type, &m_Fn)))
        {
            if (emitDiags)
            {
                Emit(DiagnosticRules::k_PinOwnUnbox, e.m_Span,
                     "cannot move 'fixed' value out of 'own " + target.m_Type.m_Name.Str() +
                         "'; drop or overwrite in place instead",
                     "pin.move",
                     "An 'own' allocation may hold a self-referential frame whose "
                     "heap "
                     "address must stay fixed until in-place overwrite or drop.",
                     target.m_Text);
            }
            return {};
        }
        TrackedPlace p;
        if (ExtractTrackedPlace(target, state, p, false))
        {
            CheckTrackedPlaceMove(target, p, e.m_Span, state, emitDiags);
            return {};
        }
        // Dereference through pin-ref expression `*get_pin_ref()` or
        // `(*get_pin_ref()).op`.
        const Expr* cur = &target;
        while ((cur->m_Kind == Expr::Kind::Member || cur->m_Kind == Expr::Kind::Index) && !cur->m_Args.empty() &&
               cur->m_Args[0])
        {
            for (size_t k = 1; k < cur->m_Args.size(); ++k)
            {
                if (cur->m_Args[k])
                {
                    EvalExprExt(*cur->m_Args[k], state, emitDiags);
                }
            }
            cur = cur->m_Args[0].Get();
        }
        if (cur->m_Kind == Expr::Kind::Dereference && !cur->m_Args.empty() && cur->m_Args[0])
        {
            const ExprValue k_Base = EvalExprExt(*cur->m_Args[0], state, emitDiags);
            if (k_Base.m_IsPinRef && IsPinKindUnsafeForMove(ClassifyType(m_Program, m_Fixed, target.m_Type, &m_Fn)))
            {
                if (emitDiags)
                {
                    Emit(DiagnosticRules::k_PinMove, e.m_Span, "cannot move pinned value through reference", "pin.move",
                         "Values behind a pinned '&mut' cannot be moved or swapped "
                         "out.",
                         target.m_Text);
                }
            }
            return {};
        }
        EvalExprExt(target, state, emitDiags);
        return {};
    }
    case Expr::Kind::Await:
    {
        if (!e.m_Args.empty() && e.m_Args[0])
        {
            const Expr& op = *e.m_Args[0];
            // P1: Only place operands (`op.is_place`) must resolve to tracked
            // storage; rvalues (`await f()`, `await move x`, `await try g()`)
            // live in frame slots.
            if (op.m_IsPlace)
            {
                TrackedPlace p;
                if (ExtractTrackedPlace(op, state, p, true, true))
                {
                    RecordPinningPlace(std::move(p), e.m_Span, state);
                }
                else
                {
                    if (op.m_Kind == Expr::Kind::Name && op.m_Symbol >= 0 &&
                        (state.m_MustPinRefs.contains(op.m_Symbol) || state.m_RefOrigins.contains(op.m_Symbol)))
                    {
                        // awaiting via deref of a tracked pin-ref is fine
                    }
                    else if (emitDiags)
                    {
                        Emit(DiagnosticRules::k_PinUntracked, op.m_Span,
                             "cannot pin value reached through non-tracked place "
                             "(indexing, "
                             "interior cell, or unpinned '&mut')",
                             "pin.await",
                             "Only stack locals, structural fields/arrays, and 'own' "
                             "dereferences keep a fixed address across awaits.",
                             op.m_Text);
                    }
                    EvalExprExt(op, state, emitDiags);
                }
            }
            else
            {
                EvalExprExt(op, state, emitDiags);
            }
        }
        else
        {
            for (const auto& a : e.m_Args)
            {
                if (a)
                {
                    EvalExprExt(*a, state, emitDiags);
                }
            }
        }
        return {};
    }
    case Expr::Kind::Call:
    case Expr::Kind::MethodCall:
    {
        const Function* callee = ResolveCallee(e);
        const size_t k_N = e.m_Args.size();
        std::vector<ExprValue> argVals(k_N);

        // Evaluate arguments (respecting two-phase `operands_first` evaluation
        // order when set).
        const auto k_EvalArg = [&](size_t i)
        {
            if (i >= k_N || !e.m_Args[i])
            {
                return;
            }
            const Expr& arg = *e.m_Args[i];
            const bool k_ParamPins = IsPinParameter(m_Program, m_Lookup, m_Overrides, callee, i, &e);
            if (k_ParamPins)
            {
                if (arg.m_Kind == Expr::Kind::Borrow && !arg.m_Args.empty() && arg.m_Args[0])
                {
                    const Expr& placeExpr = *arg.m_Args[0];
                    TrackedPlace p;
                    if (ExtractTrackedPlace(placeExpr, state, p, true, true))
                    {
                        std::vector<TrackedPlace> origins;
                        if (!p.m_Steps.empty() && p.m_Steps[0].m_Kind == PlaceStep::Kind::DerefPinRef)
                        {
                            if (const auto k_It = state.m_RefOrigins.find(p.m_Symbol); k_It != state.m_RefOrigins.end())
                            {
                                const std::vector<PlaceStep> k_Tail(p.m_Steps.begin() + 1, p.m_Steps.end());
                                origins = ProjectOrigins(k_It->second, k_Tail);
                            }
                        }
                        else
                        {
                            origins.push_back(p);
                        }
                        if (IsPinKindUnsafeForMove(ClassifyType(m_Program, m_Fixed, placeExpr.m_Type, &m_Fn)))
                        {
                            RecordPinningPlace(std::move(p), arg.m_Span, state);
                        }
                        argVals[i] = {true, true, std::move(origins)};
                        return;
                    }
                    const ExprValue k_Val = EvalExprExt(arg, state, emitDiags);
                    if (k_Val.m_MustPinRef || !k_Val.m_RefOrigins.empty())
                    {
                        if (IsPinKindUnsafeForMove(ClassifyType(m_Program, m_Fixed, placeExpr.m_Type, &m_Fn)))
                        {
                            for (const auto& orig : k_Val.m_RefOrigins)
                            {
                                RecordPinningPlace(orig, arg.m_Span, state);
                            }
                        }
                        argVals[i] = {true, true, k_Val.m_RefOrigins};
                        return;
                    }
                    if (emitDiags)
                    {
                        Emit(DiagnosticRules::k_PinUntracked, arg.m_Span,
                             "cannot pin value reached through non-tracked place "
                             "(indexing, "
                             "interior cell, or unpinned '&mut')",
                             "pin.call",
                             "Pinning requires a tracked local, field, fixed array "
                             "slot, or "
                             "'own' allocation.",
                             placeExpr.m_Text);
                    }
                    return;
                }
                // Passing an existing `&mut T` variable to a `pin` parameter
                // requires a guaranteed pin-ref (`must_pin_refs`) or all-path
                // tracked `ref_origins`.
                const ExprValue k_Val = EvalExprExt(arg, state, emitDiags);
                if (k_Val.m_MustPinRef || !k_Val.m_RefOrigins.empty())
                {
                    if (IsPinKindUnsafeForMove(ClassifyType(
                            m_Program, m_Fixed, arg.m_Type.m_Element ? *arg.m_Type.m_Element : arg.m_Type, &m_Fn)))
                    {
                        for (const auto& orig : k_Val.m_RefOrigins)
                        {
                            RecordPinningPlace(orig, arg.m_Span, state);
                        }
                        if (arg.m_Kind == Expr::Kind::Name && arg.m_Symbol >= 0)
                        {
                            state.m_PinRefs.try_emplace(arg.m_Symbol, PinRefInfo{arg.m_Span});
                            state.m_MustPinRefs.insert(arg.m_Symbol);
                        }
                    }
                    argVals[i] = {true, true, k_Val.m_RefOrigins};
                    return;
                }
                if (emitDiags &&
                    IsPinKindUnsafeForMove(ClassifyType(
                        m_Program, m_Fixed, arg.m_Type.m_Element ? *arg.m_Type.m_Element : arg.m_Type, &m_Fn)))
                {
                    Emit(DiagnosticRules::k_PinUntracked, arg.m_Span,
                         "cannot pin value reached through non-tracked place "
                         "(indexing, "
                         "interior cell, or unpinned '&mut')",
                         "pin.call",
                         "An unpinned '&mut' reference cannot be promoted into a "
                         "'pin' "
                         "parameter.",
                         arg.m_Text);
                }
                return;
            }

            // Non-`pin` parameter:
            const ExprValue k_Val = EvalExprExt(arg, state, emitDiags);
            argVals[i] = k_Val;

            // By-value pass of a pinned place (or `*own_box` of Fixed/MaybeFixed)
            // without explicit `Expr::Kind::Move` wrapper: enforce base no-move and P2.
            if (callee && i < callee->m_Parameters.size() &&
                callee->m_Parameters[i].m_Type.m_Form != Type::Form::SharedReference &&
                callee->m_Parameters[i].m_Type.m_Form != Type::Form::MutableReference && arg.m_Kind != Expr::Kind::Move)
            {
                if (RootedInsideOwn(arg) && IsPinKindUnsafeForMove(ClassifyType(m_Program, m_Fixed, arg.m_Type, &m_Fn)))
                {
                    if (emitDiags)
                    {
                        Emit(DiagnosticRules::k_PinOwnUnbox, arg.m_Span,
                             "cannot move 'fixed' value out of 'own " + arg.m_Type.m_Name.Str() +
                                 "'; drop or overwrite in place instead",
                             "pin.move",
                             "An 'own' allocation may hold a self-referential frame "
                             "whose "
                             "heap address must stay fixed until in-place overwrite or "
                             "drop.",
                             arg.m_Text);
                    }
                    return;
                }
                TrackedPlace moved;
                if (ExtractTrackedPlace(arg, state, moved, false))
                {
                    CheckTrackedPlaceMove(arg, moved, arg.m_Span, state, emitDiags);
                    return;
                }
            }

            // P4: storing `&mut Fixed` pin-ref into a generic value parameter (`T
            // = &mut Op`, e.g. `select_refs(&mut a, &mut b)`) is forbidden.
            if (k_Val.m_IsPinRef && callee && i < callee->m_Parameters.size() &&
                callee->m_Parameters[i].m_Type.m_Form == Type::Form::Parameter)
            {
                if (emitDiags)
                {
                    Emit(DiagnosticRules::k_PinStoreRef, arg.m_Span,
                         "cannot store a pinned reference inside a struct, enum, "
                         "closure, or "
                         "generic value argument",
                         "pin.store-ref",
                         "Generic value parameters may store references out of flow "
                         "tracking.",
                         arg.m_Text);
                }
                return;
            }

            // Base no-move: passing a pin-ref to a non-`pin` `&mut` parameter
            // (`memory::replace`). Inside `unsafe` blocks, library primitives
            // (e.g. `GroupSpawn.poll` moving unpolled `pending`) uphold the
            // pinning invariant explicitly.
            if (k_Val.m_IsPinRef && state.m_UnsafeDepth == 0 && arg.m_Type.m_Form == Type::Form::MutableReference &&
                arg.m_Type.m_Element &&
                IsPinKindUnsafeForMove(ClassifyType(m_Program, m_Fixed, *arg.m_Type.m_Element, &m_Fn)))
            {
                if (emitDiags)
                {
                    const std::string k_ParamName =
                        callee && i < callee->m_Parameters.size() ? callee->m_Parameters[i].m_Name : std::to_string(i);
                    Emit(DiagnosticRules::k_PinNonPinMut, arg.m_Span,
                         "cannot pass pinned '&mut " + arg.m_Type.m_Element->m_Name.Str() + "' to non-pin parameter '" +
                             k_ParamName + "'; callee could replace or swap the value",
                         "pin.non-pin-mut",
                         "Non-pin '&mut' parameters allow swapping or replacing the "
                         "referent.",
                         arg.m_Text);
                }
            }
        };

        if (e.m_OperandsFirst && k_N > 1)
        {
            for (size_t i = 1; i < k_N; ++i)
            {
                k_EvalArg(i);
            }
            k_EvalArg(0);
        }
        else
        {
            for (size_t i = 0; i < k_N; ++i)
            {
                k_EvalArg(i);
            }
        }

        // P3: propagate pin-ref status through `from` returned `&mut R` (never
        // promote opaque call returns like `list.get_mut` / `cell.get_mut` to
        // `ref_origins` past P1).
        const Type* retMut = &e.m_Type;
        if ((retMut->m_Form == Type::Form::Optional || retMut->m_Form == Type::Form::Result) && retMut->m_Element)
        {
            retMut = retMut->m_Element.get();
        }
        if (retMut->m_Form == Type::Form::MutableReference && retMut->m_Element &&
            IsPinKindUnsafeForMove(ClassifyType(m_Program, m_Fixed, *retMut->m_Element, &m_Fn)))
        {
            const auto k_SrcPinned = [&](size_t idx)
            {
                return idx < argVals.size() && argVals[idx].m_IsPinRef;
            };
            const auto k_SrcMustPinned = [&](size_t idx)
            {
                return idx < argVals.size() && argVals[idx].m_MustPinRef;
            };
            bool anyPin = e.m_BorrowSource && k_SrcPinned(*e.m_BorrowSource);
            if (!anyPin && e.m_BorrowSourcesMore)
            {
                anyPin = std::ranges::any_of(*e.m_BorrowSourcesMore, k_SrcPinned);
            }
            bool mustPin = e.m_BorrowSource && k_SrcMustPinned(*e.m_BorrowSource);
            if (mustPin && e.m_BorrowSourcesMore)
            {
                mustPin = std::ranges::all_of(*e.m_BorrowSourcesMore, k_SrcMustPinned);
            }
            return {anyPin, anyPin && mustPin, {}};
        }
        return {};
    }
    case Expr::Kind::Name:
    {
        if (e.m_Symbol < 0)
        {
            return {};
        }
        const bool k_IsPin = state.m_PinRefs.contains(e.m_Symbol);
        const bool k_MustPin = state.m_MustPinRefs.contains(e.m_Symbol);
        const auto k_OrigIt = state.m_RefOrigins.find(e.m_Symbol);
        return {k_IsPin, k_MustPin,
                k_OrigIt != state.m_RefOrigins.end() ? k_OrigIt->second : std::vector<TrackedPlace>{}};
    }
    case Expr::Kind::Initializer:
    case Expr::Kind::Variant:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    {
        const auto k_CheckElem = [&](const Expr& a)
        {
            if (EvalExpr(a, state, emitDiags))
            {
                // P4: pin-ref cannot be stored inside struct/enum/tuple/array
                // literal.
                if (emitDiags)
                {
                    Emit(DiagnosticRules::k_PinStoreRef, a.m_Span,
                         "cannot store a pinned reference inside a struct, enum, "
                         "closure, or "
                         "generic value argument",
                         "pin.store-ref",
                         "Pinned references are scoped to flow-tracked bindings and "
                         "calls.",
                         a.m_Text);
                }
            }
        };
        for (const auto& a : e.m_Args)
        {
            if (a)
            {
                k_CheckElem(*a);
            }
        }
        if (e.m_Kind == Expr::Kind::Initializer && e.m_UpdateBase)
        {
            k_CheckElem(*e.m_UpdateBase);
        }
        return {};
    }
    case Expr::Kind::New:
    {
        // Check closure captures: closures lifting &mut pin-ref violate P4;
        // `[move p]` on pinned `p` violates base no-move.
        for (const auto& a : e.m_Args)
        {
            if (a && EvalExpr(*a, state, emitDiags))
            {
                if (emitDiags)
                {
                    Emit(DiagnosticRules::k_PinStoreRef, a->m_Span,
                         "cannot store a pinned reference inside a struct, enum, "
                         "closure, or "
                         "generic value argument",
                         "pin.store-ref", "Closures cannot capture pinned '&mut' references.", a->m_Text);
                }
            }
        }
        return {};
    }
    case Expr::Kind::Match:
    {
        bool scrutineePin = false;
        bool scrutineeMustPin = false;
        std::vector<TrackedPlace> scrutineePlaces;
        if (!e.m_Args.empty() && e.m_Args[0])
        {
            const ExprValue k_ScrutVal = EvalExprExt(*e.m_Args[0], state, emitDiags);
            ResolveMatchScrutinee(*e.m_Args[0], state, k_ScrutVal, scrutineePin, scrutineeMustPin, scrutineePlaces);
        }
        FlowState joined = state;
        bool haveArm = false;
        for (const auto& arm : e.m_Arms)
        {
            if (!arm)
            {
                continue;
            }
            FlowState armState = state;
            BindArmPatterns(*arm, scrutineePin, scrutineeMustPin, scrutineePlaces, armState);
            if (arm->m_Guard)
            {
                EvalExprExt(*arm->m_Guard, armState, emitDiags);
            }
            if (arm->m_Expr)
            {
                EvalExprExt(*arm->m_Expr, armState, emitDiags);
            }
            if (arm->m_Body)
            {
                WalkStmt(*arm->m_Body, armState, emitDiags);
            }
            if (!haveArm)
            {
                joined = std::move(armState);
                haveArm = true;
            }
            else
            {
                joined.JoinFrom(armState);
            }
        }
        state = std::move(joined);
        return {};
    }
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Cast:
    case Expr::Kind::Member:
    case Expr::Kind::Null:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Dereference:
    case Expr::Kind::Temporary:
    case Expr::Kind::PlaceValue:
    case Expr::Kind::Try:
    case Expr::Kind::Index:
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
    case Expr::Kind::PointerMethod:
        for (const auto& a : e.m_Args)
        {
            if (a)
            {
                EvalExprExt(*a, state, emitDiags);
            }
        }
        return {};
    }
}

void FunctionPinChecker::ResolveMatchScrutinee(const Expr& scrutinee, const FlowState& state, const ExprValue& scrutVal,
                                               bool& scrutPin, bool& scrutMustPin,
                                               std::vector<TrackedPlace>& scrutPlaces) const
{
    scrutPin = scrutVal.m_IsPinRef;
    scrutMustPin = scrutVal.m_MustPinRef;
    const Expr* target = (scrutinee.m_Kind == Expr::Kind::Borrow && !scrutinee.m_Args.empty() && scrutinee.m_Args[0])
                             ? scrutinee.m_Args[0].Get()
                             : &scrutinee;
    TrackedPlace scrutPlace;
    const bool k_HasScrut = ExtractTrackedPlace(*target, state, scrutPlace, true);
    if (k_HasScrut && target->m_Type.m_Form != Type::Form::MutableReference)
    {
        scrutPlaces.push_back(scrutPlace);
    }
    else if (!scrutVal.m_RefOrigins.empty())
    {
        scrutPlaces = scrutVal.m_RefOrigins;
    }
    if (!scrutPlaces.empty())
    {
        if (std::ranges::any_of(scrutPlaces,
                                [&](const TrackedPlace& p)
                                {
                                    return state.FindOverlap(p) != nullptr;
                                }))
        {
            scrutPin = true;
        }
        if (std::ranges::all_of(scrutPlaces,
                                [&](const TrackedPlace& p)
                                {
                                    return state.FindOverlap(p) != nullptr;
                                }))
        {
            scrutMustPin = true;
        }
    }
}

void FunctionPinChecker::ApplyIfLetBinding(const Stmt& st, bool scrutineePin, bool scrutineeMustPin,
                                           const std::vector<TrackedPlace>& scrutineePlaces, FlowState& state)
{
    if (st.m_Symbol < 0)
    {
        return;
    }
    m_SymbolTypes[st.m_Symbol] = st.m_Type;
    m_SymbolNames[st.m_Symbol] = st.m_Name.Str();
    if (st.m_Type.m_Form == Type::Form::MutableReference && st.m_Type.m_Element &&
        IsPinKindUnsafeForMove(ClassifyType(m_Program, m_Fixed, *st.m_Type.m_Element, &m_Fn)))
    {
        if (scrutineePin)
        {
            state.m_PinRefs.try_emplace(st.m_Symbol, PinRefInfo{st.m_Span});
        }
        if (scrutineeMustPin)
        {
            state.m_MustPinRefs.insert(st.m_Symbol);
        }
        if (!scrutineePlaces.empty())
        {
            state.SetOrigins(st.m_Symbol, scrutineePlaces);
        }
    }
}

void FunctionPinChecker::BindArmPatterns(const MatchArm& arm, bool scrutineePin, bool scrutineeMustPin,
                                         const std::vector<TrackedPlace>& scrutineePlaces, FlowState& armState)
{
    const size_t k_N = std::min(arm.m_Symbols.size(), arm.m_Types.size());
    for (size_t i = 0; i < k_N; ++i)
    {
        const int k_Sym = arm.m_Symbols[i];
        if (k_Sym < 0)
        {
            continue;
        }
        m_SymbolTypes[k_Sym] = arm.m_Types[i];
        if (i < arm.m_Bindings.size())
        {
            m_SymbolNames[k_Sym] = arm.m_Bindings[i];
        }
        if (arm.m_Types[i].m_Form == Type::Form::MutableReference && arm.m_Types[i].m_Element &&
            IsPinKindUnsafeForMove(ClassifyType(m_Program, m_Fixed, *arm.m_Types[i].m_Element, &m_Fn)))
        {
            if (scrutineePin)
            {
                armState.m_PinRefs.try_emplace(k_Sym, PinRefInfo{arm.m_Span});
            }
            if (scrutineeMustPin)
            {
                armState.m_MustPinRefs.insert(k_Sym);
            }
            if (!scrutineePlaces.empty())
            {
                armState.SetOrigins(k_Sym, scrutineePlaces);
            }
        }
    }
}

void FunctionPinChecker::WalkStmt(const Stmt& st, FlowState& state, bool emitDiags)
{
    const bool k_PrevUnsafe = m_InUnsafeBlock;
    if (st.m_Kind == Stmt::Kind::Block && st.m_UnsafeBlock)
    {
        m_InUnsafeBlock = true;
    }
    switch (st.m_Kind)
    {
    case Stmt::Kind::Block:
        for (const auto& sub : st.m_Statements)
        {
            if (sub)
            {
                WalkStmt(*sub, state, emitDiags);
            }
        }
        break;
    case Stmt::Kind::Binding:
        if (st.m_Symbol >= 0)
        {
            m_SymbolTypes[st.m_Symbol] = st.m_Type;
            m_SymbolNames[st.m_Symbol] = st.m_Name.Str();
        }
        if (st.m_Expr)
        {
            const ExprValue k_InitVal = EvalExprExt(*st.m_Expr, state, emitDiags);
            if (st.m_Symbol >= 0 && st.m_Type.m_Form == Type::Form::MutableReference)
            {
                if (k_InitVal.m_IsPinRef)
                {
                    state.m_PinRefs.try_emplace(st.m_Symbol, PinRefInfo{st.m_Span});
                }
                if (k_InitVal.m_MustPinRef)
                {
                    state.m_MustPinRefs.insert(st.m_Symbol);
                }
                if (!k_InitVal.m_RefOrigins.empty())
                {
                    state.SetOrigins(st.m_Symbol, k_InitVal.m_RefOrigins);
                }
            }
        }
        break;
    case Stmt::Kind::Assign:
    {
        const auto k_FinishAssign = [&](bool hasLhs, const TrackedPlace& lhs, const ExprValue& rhsVal)
        {
            const bool k_LocalMutRef = st.m_Place && st.m_Place->m_Kind == Expr::Kind::Name &&
                                       st.m_Place->m_Symbol >= 0 &&
                                       st.m_Place->m_Type.m_Form == Type::Form::MutableReference;
            if (k_LocalMutRef)
            {
                const int k_Sym = st.m_Place->m_Symbol;
                if (rhsVal.m_IsPinRef)
                {
                    state.m_PinRefs.insert_or_assign(k_Sym, PinRefInfo{st.m_Span});
                }
                else
                {
                    state.m_PinRefs.erase(k_Sym);
                }
                if (rhsVal.m_MustPinRef)
                {
                    state.m_MustPinRefs.insert(k_Sym);
                }
                else
                {
                    state.m_MustPinRefs.erase(k_Sym);
                }
                state.SetOrigins(k_Sym, rhsVal.m_RefOrigins);
            }
            else if (rhsVal.m_IsPinRef && emitDiags)
            {
                Emit(DiagnosticRules::k_PinStoreRef, st.m_Expr ? st.m_Expr->m_Span : st.m_Span,
                     "cannot store a pinned reference inside a struct, enum, "
                     "closure, or "
                     "generic value argument",
                     "pin.store-ref",
                     "Pinned references are scoped to flow-tracked bindings and "
                     "calls.",
                     st.m_Expr ? st.m_Expr->m_Text : (st.m_Place ? st.m_Place->m_Text : st.m_Name.Str()));
            }
            if (hasLhs)
            {
                // Overwriting `p = expr` drops old `p` in place before writing
                // `expr`, clearing pin!
                state.ClearPlace(lhs);
            }
        };
        if (st.m_ValueFirst)
        {
            const ExprValue k_RhsVal = st.m_Expr ? EvalExprExt(*st.m_Expr, state, emitDiags) : ExprValue{};
            TrackedPlace lhs;
            const bool k_HasLhs = st.m_Place && ExtractTrackedPlace(*st.m_Place, state, lhs, true);
            if (!k_HasLhs && st.m_Place)
            {
                EvalExprExt(*st.m_Place, state, emitDiags);
            }
            k_FinishAssign(k_HasLhs, lhs, k_RhsVal);
        }
        else
        {
            TrackedPlace lhs;
            const bool k_HasLhs = st.m_Place && ExtractTrackedPlace(*st.m_Place, state, lhs, true);
            if (!k_HasLhs && st.m_Place)
            {
                EvalExprExt(*st.m_Place, state, emitDiags);
            }
            const ExprValue k_RhsVal = st.m_Expr ? EvalExprExt(*st.m_Expr, state, emitDiags) : ExprValue{};
            k_FinishAssign(k_HasLhs, lhs, k_RhsVal);
        }
        break;
    }
    case Stmt::Kind::Expression:
    case Stmt::Kind::Discard:
    case Stmt::Kind::Return:
        if (st.m_Expr)
        {
            EvalExpr(*st.m_Expr, state, emitDiags);
        }
        break;
    case Stmt::Kind::If:
    case Stmt::Kind::IfLet:
    case Stmt::Kind::While:
    case Stmt::Kind::For:
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
    case Stmt::Kind::Defer:
    case Stmt::Kind::Match:
    case Stmt::Kind::ConstFor:
        if (st.m_Condition)
        {
            EvalExpr(*st.m_Condition, state, emitDiags);
        }
        if (st.m_Expr)
        {
            EvalExpr(*st.m_Expr, state, emitDiags);
        }
        break;
    }
    m_InUnsafeBlock = k_PrevUnsafe;
}

void FunctionPinChecker::RunBlock(const BorrowCfg::Forward& cfg, const BorrowCfg::ForwardBlock& blk, FlowState& state,
                                  bool emitDiags)
{
    const bool k_PrevUnsafe = m_InUnsafeBlock;
    if (blk.m_Stmt && blk.m_Stmt->m_Kind == Stmt::Kind::Block && blk.m_Stmt->m_UnsafeBlock)
    {
        m_InUnsafeBlock = true;
    }
    for (const auto& step : cfg.BlockSteps(static_cast<uint32_t>(&blk - cfg.m_Blocks.data())))
    {
        switch (step.m_Kind)
        {
        case BorrowCfg::Step::Kind::Simple:
            if (step.m_Stmt)
            {
                const bool k_PrevU = m_InUnsafeBlock;
                m_InUnsafeBlock = state.m_UnsafeDepth > 0;
                WalkStmt(*step.m_Stmt, state, emitDiags);
                m_InUnsafeBlock = k_PrevU;
            }
            break;
        case BorrowCfg::Step::Kind::Enter:
            if (step.m_Stmt)
            {
                if (step.m_Stmt->m_Kind == Stmt::Kind::Block && step.m_Stmt->m_UnsafeBlock)
                {
                    ++state.m_UnsafeDepth;
                }
                m_InUnsafeBlock = state.m_UnsafeDepth > 0;
                const Expr* scrutinee = nullptr;
                if (step.m_Stmt->m_Kind == Stmt::Kind::Match && step.m_Stmt->m_Expr &&
                    step.m_Stmt->m_Expr->m_Kind == Expr::Kind::Match && !step.m_Stmt->m_Expr->m_Args.empty())
                {
                    scrutinee = step.m_Stmt->m_Expr->m_Args[0].Get();
                }
                else if (step.m_Stmt->m_Condition)
                {
                    scrutinee = step.m_Stmt->m_Condition.Get();
                }
                else
                {
                    scrutinee = step.m_Stmt->m_Expr.Get();
                }
                if (scrutinee)
                {
                    const ExprValue k_ScrutVal = EvalExprExt(*scrutinee, state, emitDiags);
                    if (step.m_Stmt->m_Kind == Stmt::Kind::Match || step.m_Stmt->m_Kind == Stmt::Kind::IfLet)
                    {
                        bool scrutPin = false;
                        bool scrutMustPin = false;
                        std::vector<TrackedPlace> scrutPlaces;
                        ResolveMatchScrutinee(*scrutinee, state, k_ScrutVal, scrutPin, scrutMustPin, scrutPlaces);
                        m_LastMatchScrutineePin = scrutPin;
                        m_LastMatchScrutineeMustPin = scrutMustPin;
                        m_LastMatchScrutineePlaces = std::move(scrutPlaces);
                    }
                }
            }
            break;
        case BorrowCfg::Step::Kind::ArmGuard:
            if (step.m_Arm)
            {
                m_InUnsafeBlock = state.m_UnsafeDepth > 0;
                BindArmPatterns(*step.m_Arm, m_LastMatchScrutineePin, m_LastMatchScrutineeMustPin,
                                m_LastMatchScrutineePlaces, state);
                if (step.m_Arm->m_Guard)
                {
                    EvalExpr(*step.m_Arm->m_Guard, state, emitDiags);
                }
            }
            break;
        case BorrowCfg::Step::Kind::ArmExpr:
            if (step.m_Arm)
            {
                m_InUnsafeBlock = state.m_UnsafeDepth > 0;
                BindArmPatterns(*step.m_Arm, m_LastMatchScrutineePin, m_LastMatchScrutineeMustPin,
                                m_LastMatchScrutineePlaces, state);
                if (step.m_Arm->m_Expr)
                {
                    EvalExpr(*step.m_Arm->m_Expr, state, emitDiags);
                }
            }
            break;
        case BorrowCfg::Step::Kind::Close:
            if (step.m_Scope < cfg.m_ScopeCounts.size())
            {
                const auto k_Syms = cfg.ScopeSymbols(step.m_Scope);
                const size_t k_Limit = std::min(static_cast<size_t>(step.m_Count), k_Syms.size());
                for (size_t i = 0; i < k_Limit; ++i)
                {
                    state.EraseSymbol(k_Syms[i]);
                }
            }
            break;
        case BorrowCfg::Step::Kind::Return:
        case BorrowCfg::Step::Kind::ReturnEval:
            if (step.m_Stmt && step.m_Stmt->m_Expr)
            {
                m_InUnsafeBlock = state.m_UnsafeDepth > 0;
                EvalExpr(*step.m_Stmt->m_Expr, state, emitDiags);
            }
            break;
        case BorrowCfg::Step::Kind::Prune:
            if (step.m_Stmt && step.m_Stmt->m_Kind == Stmt::Kind::Block && step.m_Stmt->m_UnsafeBlock &&
                state.m_UnsafeDepth > 0)
            {
                --state.m_UnsafeDepth;
            }
            m_InUnsafeBlock = state.m_UnsafeDepth > 0;
            break;
        case BorrowCfg::Step::Kind::ReturnFinish:
        case BorrowCfg::Step::Kind::ClearHeld:
        case BorrowCfg::Step::Kind::LoopExit:
        case BorrowCfg::Step::Kind::End:
            break;
        }
    }
    m_InUnsafeBlock = k_PrevUnsafe;
}

} // namespace Agni::Pinning::Detail
