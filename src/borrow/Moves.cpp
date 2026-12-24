#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "borrow/Cfg.hpp"
#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/Places.hpp"
#include "borrow/Work.hpp"
#include "DiagnosticRules.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::BorrowInternal
{

void BorrowChecker::CheckMoved(const Path& path, const State& state, bool overwrite, Span span) const
{
    const auto* local = MovedOwner(state, path);
    if (!local || local->m_MovedFields.empty())
    {
        return;
    }
    // Lookups, not a scan (R4a.8 security review: n moved fields x n accesses was
    // quadratic and off the meter): the moved prefixes of `path` are exact
    // entries, one probe per prefix length (shortest first, the order a sorted
    // scan met them); the moved paths below `path` start at its lower bound.
    const auto& movedFields = local->m_MovedFields;
    Projection prefix;
    prefix.reserve(path.m_Fields.size());
    for (size_t length = 0; length <= path.m_Fields.size(); ++length)
    {
        if (length > 0)
        {
            prefix.push_back(path.m_Fields[length - 1]);
        }
        const auto k_Moved = MovedAt(movedFields, prefix);
        if (k_Moved == movedFields.end() || k_Moved->m_Path != prefix || (overwrite && length == path.m_Fields.size()))
        {
            continue;
        }
        const auto k_Message = "field '" + FieldName(local->m_Type, k_Moved->m_Path) + "'" +
                               (k_Moved->m_Certain ? " was moved" : " may have been moved") +
                               (overwrite ? "; reinitialise the field as a whole" : "");
        if (!k_Moved->m_Certain)
        {
            PathMove(span, k_Moved->m_Span, k_Message, true, overwrite);
            return;
        }
        FailMoved("E0201", k_Message, span, k_Moved->m_Span);
        return;
    }
    if (overwrite)
    {
        return;
    }
    const auto k_Below = MovedAt(movedFields, path.m_Fields);
    if (k_Below != movedFields.end() && PrefixOf(path.m_Fields, k_Below->m_Path))
    {
        FailMoved("E0206",
                  std::string(k_Below->m_Certain ? "value is partially moved: field '"
                                                 : "value may be partially moved: field '") +
                      FieldName(local->m_Type, k_Below->m_Path) + "'" +
                      (k_Below->m_Certain ? " was moved" : " may have been moved") +
                      "; reinitialise it before using the whole value",
                  span, k_Below->m_Span);
    }
}

auto BorrowChecker::FieldName(const Type& type, const Projection& path) const -> std::string
{
    std::string out;
    const Type* current = type.Reference() ? &*type.m_Element : &type; // a referent's holes
    for (const size_t k_Index : path)
    {
        const auto k_Found = m_Program.m_Structures->find(current->m_Name);
        if (k_Found == m_Program.m_Structures->end() || k_Index >= k_Found->second->m_Fields.size())
        {
            return out.empty() ? "?" : out;
        }
        const auto& field = k_Found->second->m_Fields[k_Index];
        out += (out.empty() ? "" : ".") + field.m_Name;
        current = &field.m_Type;
    }
    return out;
}

auto BorrowChecker::PlacePaths(const Expr& e, State& state, bool overwrite) -> std::vector<Access>
{
    switch (e.m_Kind)
    {
    case Expr::Kind::Name:
        if (!e.m_LinkName.Empty())
        {
            return {{{GlobalRoot(e.m_LinkName), {}}, {}, false, true}};
        }
        if (e.m_Symbol < 0)
        {
            return {};
        }
        if (const auto* local = state.Local(e.m_Symbol))
        {
            if (!overwrite && local->m_Status != Local::Status::Ready)
            {
                FailLocalMoved(*local, "place was moved", e.m_Span);
                return {};
            }
        }
        state.Touch(e.m_Symbol); // a read can be the holder's last (prune)
        TouchReferents(state, e.m_Symbol);
        return {{{LocalRoot(e.m_Symbol), {}}, {}, e.m_MutablePlace, true}};
    case Expr::Kind::Member:
    {
        auto result = PlacePaths(*e.m_Args[0], state);
        if (BorrowAborted())
        {
            return {};
        }
        if (e.m_UnionMember)
        {
            return result; // H3.1b3: c union members overlap -> the place is the
                           // union
        }
        for (auto& path : result)
        {
            path.m_Path.m_Fields.push_back(e.m_FieldIndices[0]);
        }
        return result;
    }
    case Expr::Kind::Dereference:
    {
        if (e.m_Args[0]->m_Type.m_Form == Type::Form::Owner)
        {
            auto result = PlacePaths(*e.m_Args[0], state);
            if (BorrowAborted())
            {
                return {};
            }
            for (auto& path : result)
            {
                path.m_HandleRead = true;
                CheckAccess(path, false, state, e.m_Span);
                if (BorrowAborted())
                {
                    return {};
                }
                path.m_HandleRead = false;
                path.m_Path.m_Fields.push_back(k_OwnerDeref);
                path.m_Mut = e.m_MutablePlace;
            }
            return result;
        }
        return DerefPlaces(*e.m_Args[0], e.m_Type, e.m_Span, state);
    }
    case Expr::Kind::Index:
    {
        // Element writes and reads conservatively access the whole array or slice
        // referent. The base address is computed before the index, so the base
        // must stay unchanged while the index runs: hold a shared reservation on
        // every base path meanwhile.
        auto result = PlacePaths(*e.m_Args[0], state);
        if (BorrowAborted())
        {
            return {};
        }
        // Pop exactly what was pushed: an outer expression may hold an equal
        // entry.
        const size_t k_Before = state.Held().size();
        for (const auto& path : result)
        {
            const auto k_Reserved = Borrow(e, path, false, state);
            if (BorrowAborted())
            {
                return {};
            }
            state.Hold({k_Reserved, path.m_Certain});
        }
        Expression(*e.m_Args[1], state);
        if (BorrowAborted())
        {
            return {};
        }
        if (state.Reachable())
        {
            state.TruncateHeld(k_Before);
            // PF1.b: the index's prune cleared the root's touch, but a borrowed
            // element read visits the base after the index (borrow_cfg index_last),
            // so this read can be the base's last use: touch it again for the prune
            // at the Index point.
            const int k_Root = BorrowCfg::ChainRoot(*e.m_Args[0]);
            if (k_Root >= 0)
            {
                state.Touch(k_Root);
                TouchReferents(state, k_Root);
            }
        }
        for (auto& path : result)
        {
            path.m_Mut = path.m_Mut && e.m_MutablePlace;
        }
        return result;
    }
    case Expr::Kind::Temporary:
    {
        auto value = Expression(*e.m_Args[0], state);
        if (BorrowAborted())
        {
            return {};
        }
        const Root k_Root = LocalRoot(e.m_Symbol);
        if (m_TemporaryRoots.insert(k_Root).second)
        {
            ++m_ScopeVersion;
        }
        if (e.m_Type.NeedsCleanup() && m_TemporaryResources.insert(k_Root).second)
        {
            ++m_ScopeVersion;
        }
        if (!m_ActiveFullExprs.empty())
        {
            m_TemporaryFullExpr[k_Root] = m_ActiveFullExprs.back();
        }
        Store(state, e.m_Symbol, e.m_Type, std::move(value), m_Scope, e.m_Span, true);
        if (BorrowAborted())
        {
            return {};
        }
        return {{{k_Root, {}}, {}, true, true}};
    }
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Call:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Cast:
    case Expr::Kind::Initializer:
    case Expr::Kind::Null:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::Move:
    case Expr::Kind::MethodCall:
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
        FailBorrowRule(m_Source, DiagnosticRules::k_PlaceOrigin, e.m_Span, "place provenance could not be established",
                       "locate-place", "Bind the owner to a local before borrowing it.", {},
                       {{"expression", e.m_Span, "no tracked storage for this expression"}});
        return {};
    }
}

auto BorrowChecker::DerefPlaces(const Expr& pointerExpr, const Type& referentType, Span span, State& state)
    -> std::vector<Access>
{
    const auto k_Value = Expression(pointerExpr, state, true);
    if (BorrowAborted())
    {
        return {};
    }
    std::vector<Access> result;
    // D1031: `*r` names only the pointer's own loans, not those its referent
    // carries.
    LoanSet valueRefs;
    for (const auto& reference : k_Value.m_References.Def())
    {
        if (reference.m_At.empty() || reference.m_At[0] != k_CarriedLoans)
        {
            valueRefs.Insert(reference);
        }
    }
    for (const auto& reference : valueRefs)
    {
        const auto& loan = m_Loans.at(static_cast<size_t>(reference.m_Loan));
        result.push_back({ReferentPath(loan, reference.m_Loan), reference.m_Permits,
                          pointerExpr.m_Type.m_Form == Type::Form::MutableReference && ReferentMut(loan),
                          valueRefs.Size() == 1});
        AddParent(result.back(), reference.m_Loan);
        if (loan.m_SharedRecord && (referentType.RefStruct() || referentType.m_Form == Type::Form::SharedReference))
        {
            m_DerefCarried.emplace_back(result.back().m_Path, SharedFields(reference, referentType));
        }
    }
    if (!state.Reachable())
    {
        return {};
    }
    if (pointerExpr.m_Type.Pointer())
    {
        // `*p` on a raw pointer (unsafe, H2.1c): an untracked place, no loan path
        // (spec 15 rule 4: validity is the unsafe block's contract; A6 / D585).
        return {};
    }
    if (result.empty())
    {
        FailBorrowRule(m_Source, DiagnosticRules::k_DereferenceOrigin, span,
                       "dereference provenance could not be established", "dereference",
                       "Dereference a reference with one known source.", {},
                       {{"expression", pointerExpr.m_Span, "no tracked referent for this reference"}});
        return {};
    }
    // D1031: the loans a fresh referent carries, for the value read / reborrow of
    // this place (fresh_carried_at).
    std::vector<Reference> carried;
    for (const auto& reference : k_Value.m_References.Def())
    {
        if (!reference.m_At.empty() && reference.m_At[0] == k_CarriedLoans)
        {
            auto inner = reference;
            inner.m_At.erase(inner.m_At.begin());
            carried.push_back(std::move(inner));
        }
    }
    for (const auto& place : result)
    {
        if (!carried.empty() || (!place.m_Path.m_Fields.empty() && FreshField(place.m_Path.m_Fields.back())))
        {
            m_DerefCarried.emplace_back(place.m_Path, carried);
        }
    }
    return result;
}

auto BorrowChecker::BorrowPlaces(const Expr& point, const Type& referentType, const std::vector<Access>& paths,
                                 bool mut, State& state) -> Value
{
    Value value;
    for (auto place : paths)
    {
        std::optional<std::vector<Reference>> carried;
        if (referentType.ContainsBorrow())
        {
            // R4b b7 (D745): `&t` of a ref struct also depends on the loans t carries
            // (its permits + parents), so they stay live while the reference is.
            carried = CarriedReferences(state, place.m_Path, {}, referentType);
            if (!carried)
            {
                LostCarried(point.m_Span, "the loans this ref struct carries could not be identified", "borrow-record");
                return value;
            }
            for (const auto& reference : *carried)
            {
                place.m_Permits.Merge(reference.m_Permits);
                AddParent(place, reference.m_Loan);
            }
            // HX1.2 (D1000): the reference reaches through those loans (reads, and
            // writes for `&mut t`), so a reborrow through a field (`&mut *t.f`) that
            // is still live conflicts.
            CarriedAccess(*carried, mut, state, point.m_Span);
            if (BorrowAborted())
            {
                return value;
            }
        }
        const auto k_Reference = Borrow(point, place, mut, state);
        if (BorrowAborted())
        {
            return value;
        }
        if (carried)
        {
            // t may die right after (its references pruned): the loan remembers them
            // for a `from p.field` result (the union over every pass through here).
            auto& slot = m_BorrowedCarried[k_Reference.m_Loan];
            for (const auto& inner : *carried)
            {
                if (std::find(slot.begin(), slot.end(), inner) == slot.end())
                {
                    slot.push_back(inner);
                }
            }
            // A shared borrow of an exclusive reference also prevents writes through
            // the original handle until the shared borrow's last use.
            if (!mut && referentType.m_Form == Type::Form::MutableReference)
            {
                for (const auto& inner : *carried)
                {
                    if (!inner.m_At.empty())
                    {
                        continue;
                    }
                    const auto& parent = m_Loans.at(static_cast<size_t>(inner.m_Loan));
                    Access target{ReferentPath(parent, inner.m_Loan), inner.m_Permits, false, carried->size() == 1};
                    AddParent(target, inner.m_Loan);
                    auto held = Borrow(point, target, false, state);
                    if (BorrowAborted())
                    {
                        return value;
                    }
                    held.m_At.push_back(k_CarriedLoans);
                    value.m_References.Add(held);
                }
            }
            // D1031: a reborrow of a fresh arena place (`&mut *r`) carries the
            // referent's loans itself, as `r` did: they stay live while it is.
            if (RecordedCarried(place.m_Path.m_Root, place.m_Path.m_Fields) ||
                std::any_of(place.m_Path.m_Fields.begin(), place.m_Path.m_Fields.end(), FreshField))
            {
                for (auto inner : *carried)
                {
                    inner.m_At.insert(inner.m_At.begin(), k_CarriedLoans);
                    value.m_References.Add(inner);
                }
            }
        }
        value.m_References.Add(k_Reference);
    }
    return value;
}

auto BorrowChecker::NarrowsLocal(const Expr& right, int id) -> bool
{
    const Expr* view = &right;
    if (view->m_Kind != Expr::Kind::Subslice || view->m_Type.m_Form != Type::Form::MutableReference)
    {
        return false;
    }
    do
    {
        const auto& base = *view->m_Args[0];
        if (base.m_Kind != Expr::Kind::Dereference)
        {
            return false;
        }
        view = base.m_Args[0].Get();
    } while (view->m_Kind == Expr::Kind::Subslice);
    return view->m_Kind == Expr::Kind::Move && view->m_Args[0]->m_Kind == Expr::Kind::Name &&
           view->m_Args[0]->m_Symbol == id;
}

auto BorrowChecker::Subslice(const Expr& e, State& state) -> Value
{
    const Expr& base = *e.m_Args[0];
    const Expr* view =
        base.m_Kind == Expr::Kind::Dereference && base.m_Args[0]->m_Type.Reference() ? base.m_Args[0].Get() : nullptr;
    // A shared view is freely copyable and a consumed view (`(move m)`, a call
    // result) has no other user: the subview carries the operand's loans instead
    // of a new reborrow.
    const bool k_Inherit = view && (view->m_Type.m_Form == Type::Form::SharedReference || !view->m_IsPlace);
    Value operand;
    std::vector<Access> paths;
    std::vector<Held> reservations;
    if (k_Inherit)
    {
        operand = Expression(*view, state, true);
        if (BorrowAborted())
        {
            return Unknown(e.m_Type);
        }
        const LoanSet k_OperandRefs = operand.m_References.Def();
        for (const auto& reference : k_OperandRefs)
        {
            reservations.push_back({reference, k_OperandRefs.Size() == 1});
        }
    }
    else
    {
        paths = Places(base, state);
        if (BorrowAborted())
        {
            return Unknown(e.m_Type);
        }
        for (const auto& path : paths)
        {
            const auto k_Reserved = Borrow(e, path, false, state);
            if (BorrowAborted())
            {
                return Unknown(e.m_Type);
            }
            reservations.push_back({k_Reserved, path.m_Certain});
        }
    }
    if (!state.Reachable())
    {
        return Unknown(e.m_Type);
    }
    // Pop exactly what was pushed: an outer argument or index may hold an equal
    // entry.
    const size_t k_Before = state.Held().size();
    state.AppendHeld(reservations.begin(), reservations.end());
    Expression(*e.m_Args[1], state);
    if (BorrowAborted())
    {
        return Unknown(e.m_Type);
    }
    if (state.Reachable() && e.m_Args.size() > 2)
    {
        Expression(*e.m_Args[2], state);
        if (BorrowAborted())
        {
            return Unknown(e.m_Type);
        }
    }
    if (!state.Reachable())
    {
        return Unknown(e.m_Type);
    }
    state.TruncateHeld(k_Before);
    if (k_Inherit)
    {
        Value result;
        result.m_References = operand.m_References;
        return result;
    }
    Value result;
    for (const auto& path : paths)
    {
        const auto k_Taken = Borrow(e, path, e.m_Type.m_Form == Type::Form::MutableReference, state);
        if (BorrowAborted())
        {
            return result;
        }
        result.m_References.Add(k_Taken);
    }
    return result;
}

auto BorrowChecker::ScrutineeValue(const Expr& arg, State& state) -> Value
{
    if (arg.m_Kind != Expr::Kind::Name || arg.m_Type.m_Form != Type::Form::MutableReference)
    {
        return Expression(arg, state);
    }
    const size_t k_Held = state.Held().size();
    const auto k_Parent = Expression(arg, state, true);
    if (BorrowAborted())
    {
        return Unknown(arg.m_Type);
    }
    auto result = Unknown(arg.m_Type);
    const LoanSet k_ParentRefs = k_Parent.m_References.Def();
    for (const auto& reference : k_ParentRefs)
    {
        const auto k_Loan = m_Loans.at(static_cast<size_t>(reference.m_Loan));
        Access place{ReferentPath(k_Loan, reference.m_Loan), reference.m_Permits, ReferentMut(k_Loan),
                     k_ParentRefs.Size() == 1};
        AddParent(place, reference.m_Loan);
        place.m_IgnoreLocal = arg.m_Symbol;
        place.m_HeldLimit = k_Held;
        const auto k_Taken = Borrow(arg, place, true, state);
        if (BorrowAborted())
        {
            return result;
        }
        result.m_References.Add(k_Taken);
    }
    Retain(state, result);
    return result;
}

void BorrowChecker::FreezeGuards(const Expr& e, const Value& scrutinee)
{
    if (e.m_Args[0]->m_Type.m_Form != Type::Form::MutableReference)
    {
        return;
    }
    for (const auto& arm : e.m_Arms)
    {
        if (!arm->m_Guard)
        {
            continue;
        }
        auto& paths = m_GuardFrozen[arm.Get()];
        for (const auto& reference : scrutinee.m_References.Def())
        {
            const auto& path = m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Path;
            if (std::find(paths.begin(), paths.end(), path) == paths.end())
            {
                paths.push_back(path);
            }
        }
    }
}

void BorrowChecker::GuardExpression(const MatchArm& arm, State& state)
{
    const size_t k_Held = state.Held().size();
    if (const auto k_Found = m_GuardFrozen.find(&arm); k_Found != m_GuardFrozen.end())
    {
        Value frozen;
        for (const auto& path : k_Found->second)
        {
            const auto k_Taken = Borrow(*arm.m_Guard, Access{path, {}, false, true}, false, state, false);
            if (BorrowAborted())
            {
                return;
            }
            frozen.m_References.Add(k_Taken);
        }
        Retain(state, frozen);
    }
    // E0313 forbids moving even an unrelated local anywhere inside a
    // guard. Preserve the outer context when a guard contains a match.
    struct GuardScope
    {
        bool& m_Active;
        bool m_Previous;
        ~GuardScope()
        {
            m_Active = m_Previous;
        }
    } const k_GuardScope{m_CheckingGuard, std::exchange(m_CheckingGuard, true)};
    const FullExprScope k_FullExpr(*this);
    Expression(*arm.m_Guard, state);
    if (BorrowAborted())
    {
        return;
    }
    if (state.Held().size() > k_Held)
    {
        state.TruncateHeld(k_Held);
    }
}

auto BorrowChecker::MatchPayload(const Expr& e, const MatchArm& arm, size_t index, const Value& scrutinee, State& state)
    -> Value
{
    const Type& scrutType = e.m_Args[0]->m_Type.Reference() ? *e.m_Args[0]->m_Type.m_Element : e.m_Args[0]->m_Type;
    if (scrutType.m_Form == Type::Form::Optional)
    {
        if (!e.m_Args[0]->m_Type.Reference())
        {
            return ProjectValue(scrutinee, {k_OptionalPayload}, arm.m_Types[index]);
        }
        return BorrowedPayload(*e.m_Args[0], scrutinee, {k_OptionalPayload}, arm.m_Types[index], state);
    }
    Projection proj;
    if (!arm.m_IsStructPattern)
    {
        proj.push_back(arm.m_VariantIndex);
    }
    if (index < arm.m_FieldPaths.size())
    {
        // A nested variant step is the variant's projection (an enum payload is [v,
        // i]).
        for (const size_t k_Step : arm.m_FieldPaths[index])
        {
            proj.push_back(k_Step & ~MatchArm::k_MatchVariantStep);
        }
    }
    else
    {
        proj.push_back(arm.m_FieldIndices[index]);
    }
    if (!e.m_Args[0]->m_Type.Reference())
    {
        return ProjectValue(scrutinee, proj, arm.m_Types[index]);
    }
    return BorrowedPayload(*e.m_Args[0], scrutinee, proj, arm.m_Types[index], state);
}

auto BorrowChecker::BorrowedPayload(const Expr& arg, const Value& scrutinee, const Projection& suffix, const Type& type,
                                    State& state) -> Value
{
    auto result = Unknown(type);
    const LoanSet k_ScrutineeRefs = scrutinee.m_References.Def();
    for (const auto& reference : k_ScrutineeRefs)
    {
        const auto k_Loan = m_Loans.at(static_cast<size_t>(reference.m_Loan));
        Access place{ReferentPath(k_Loan, reference.m_Loan), reference.m_Permits, ReferentMut(k_Loan),
                     k_ScrutineeRefs.Size() == 1};
        AddParent(place, reference.m_Loan);
        place.m_Path.m_Fields.insert(place.m_Path.m_Fields.end(), suffix.begin(), suffix.end());
        const auto k_Taken = Borrow(arg, place, type.m_Form == Type::Form::MutableReference, state);
        if (BorrowAborted())
        {
            return result;
        }
        result.m_References.Add(k_Taken);
    }
    return result;
}

void BorrowChecker::MoveField(const Expr& e, const Value& movedValue, State& state)
{
    const SiteScope k_SiteScope(Site::Version);
    Projection path;
    const Expr* at = e.m_Args[0].Get();
    bool through = false;
    size_t hops = 0;
    for (; at->m_Kind == Expr::Kind::Member || at->m_Kind == Expr::Kind::Dereference; at = at->m_Args[0].Get())
    {
        const auto& base = at->m_Args[0]->m_Type;
        if (at->m_Kind == Expr::Kind::Dereference || base.Reference())
        {
            if (!base.Reference())
            {
                break;
            }
            if (base.m_Form != Type::Form::MutableReference)
            {
                FailBorrow(m_Source, "E0206",
                           "cannot move a field out through a shared reference (only a "
                           "`&mut` place restored before every exit may move)",
                           e.m_Span);
                return;
            }
            through = true;
            ++hops;
            if (at->m_Kind == Expr::Kind::Dereference)
            {
                continue;
            }
        }
        const Type& owner = base.Reference() ? *base.m_Element : base;
        const auto k_Found = owner.m_Form == Type::Form::Owner ? m_Program.m_Structures->end()
                                                               : m_Program.m_Structures->find(owner.m_Name);
        if (k_Found == m_Program.m_Structures->end())
        {
            FailBorrow(m_Source, "E0901",
                       "partial moves through references or owned allocations are not "
                       "implemented",
                       e.m_Span);
            return;
        }
        const bool k_Destructuring =
            at->m_Args[0]->m_Kind == Expr::Kind::Name && m_Destructured.contains(at->m_Args[0]->m_Symbol);
        if (k_Found->second->HasDestructor() && !k_Destructuring)
        {
            FailBorrow(m_Source, "E0206",
                       "cannot move a field out of '" + k_Found->second->m_Name +
                           "': it has a custom destructor (move the whole value instead)",
                       e.m_Span);
            return;
        }
        path.push_back(at->m_FieldIndices[0]);
    }
    if (at->m_Kind == Expr::Kind::Name && !at->m_LinkName.Empty())
    {
        FailBorrow(m_Source, "E0205", "a static is never moved out; borrow it with `&`", e.m_Span);
        return;
    }
    if (at->m_Kind != Expr::Kind::Name)
    {
        FailBorrow(m_Source, "E0901", "partial moves of noncopyable places are not implemented", e.m_Span);
        return;
    }
    std::reverse(path.begin(), path.end());
    if (through && m_RestorePlace != nullptr && SamePlace(*e.m_Args[0], *m_RestorePlace))
    {
        MoveRestore(e, *at, movedValue, state);
        return;
    }
    if (through)
    {
        // K16a: the hole is recorded below, in the `&mut` parameter local's moved
        // fields.
        MoveOut(e, *at, hops, path, movedValue, state);
        if (BorrowAborted())
        {
            return;
        }
    }
    else
    {
        for (const auto& place : Places(*e.m_Args[0], state))
        {
            if (BorrowAborted())
            {
                return;
            }
            CheckAccess(place, true, state, e.m_Span);
            if (BorrowAborted())
            {
                return;
            }
        }
        if (BorrowAborted())
        {
            return;
        }
    }
    if (!state.Reachable() || !state.HasLocal(at->m_Symbol))
    {
        return;
    }
    auto& moved = state.LocalMut(at->m_Symbol).m_MovedFields;
    const auto k_Slot = MovedAt(moved, path);
    // The insert shifts every later entry: charged, so moves in reverse field
    // order stay within the work budget (R4a.8 security review). A path already
    // moved is replaced in place (nothing shifts): 1 unit.
    const bool k_Replaces = k_Slot != moved.end() && k_Slot->m_Path == path;
    Charge(1 + (k_Replaces ? 0 : static_cast<uint64_t>(moved.end() - k_Slot)));
    RecordMove(m_Source, e.m_Span, e.m_Args[0]->m_Span); // R3d.5 facts hook (D260)
    if (k_Replaces)
    {
        *k_Slot = {std::move(path), true, e.m_Span};
    }
    else
    {
        moved.insert(k_Slot, {std::move(path), true, e.m_Span});
    }
}

void BorrowChecker::MoveRestore(const Expr& e, const Expr& root, const Value& moved, State& state)
{
    if (m_RestorePlace == nullptr || m_RestoreMoved || !SamePlace(*e.m_Args[0], *m_RestorePlace))
    {
        FailBorrowRule(m_Source, DiagnosticRules::k_MoveRestore, e.m_Span,
                       "a field moves out through a reference only when the same statement "
                       "stores it back (`self.f = (move self.f).slice(1, n)`)",
                       "move-field",
                       "The checker cannot prove the field will be restored. Assign the new "
                       "value back to the same field in this statement.",
                       DiagnosticPlace(&root, root.m_Span),
                       {{"expression", e.m_Args[0]->m_Span, "this field is reached through a reference"}});
        return;
    }
    if (BorrowCfg::MayNeedCleanup(e.m_Type))
    {
        FailBorrow(m_Source, "E0206",
                   "cannot move a field that needs cleanup out through a reference (take "
                   "it with `memory::replace`)",
                   e.m_Span);
        return;
    }
    size_t uses = 0;
    if (!RestorableValue(*m_RestoreValue, root.m_Symbol, uses) || uses != 1)
    {
        FailBorrow(m_Source, "E0201",
                   "the moved place is unreadable until the store restores it: the value "
                   "may name its root only inside the `move`, without `match` or `try` "
                   "(read what you need before the statement)",
                   e.m_Span);
        return;
    }
    // The store's places (evaluated before the value; the root may be dead by
    // now): every loan into the place still live at the move conflicts, also one
    // last used before the store (`let s = &self.f; self.f = (move
    // self.f).g(s.len())`).
    for (const auto& place : *m_RestoreTargets)
    {
        CheckAccess(place, true, state, e.m_Span);
        if (BorrowAborted())
        {
            return;
        }
    }
    // The moved value takes over what the field's references reach: a live
    // reborrow through them (`let s = self.f.slice(0, 1)`, rooted at the carried
    // loan, not below the field) conflicts like a use of `*self.f` (the
    // Dereference place rule).
    const LoanSet k_MovedRefs = moved.m_References.Def();
    for (const auto& reference : k_MovedRefs)
    {
        const auto& loan = m_Loans.at(static_cast<size_t>(reference.m_Loan));
        Access place{ReferentPath(loan, reference.m_Loan), reference.m_Permits, ReferentMut(loan),
                     k_MovedRefs.Size() == 1};
        AddParent(place, reference.m_Loan);
        CheckAccess(place, ReferentMut(loan), state, e.m_Span);
        if (BorrowAborted())
        {
            return;
        }
    }
    m_RestoreMoved = true;
}

void BorrowChecker::MoveOut(const Expr& e, const Expr& root, size_t hops, const Projection& path, const Value& moved,
                            State& state)
{
    const bool k_Parameter = root.m_Kind == Expr::Kind::Name && root.m_LinkName.Empty() &&
                             root.m_Type.m_Form == Type::Form::MutableReference &&
                             std::any_of(m_Function.m_Parameters.begin(), m_Function.m_Parameters.end(),
                                         [&](const auto& p)
                                         {
                                             return p.m_Symbol == root.m_Symbol;
                                         });
    if (!k_Parameter || hops != 1 || path.empty())
    {
        FailBorrowRule(m_Source, DiagnosticRules::k_IndirectMove, e.m_Span,
                       "a field moves out through a reference only from a `&mut` parameter's "
                       "referent (one reference deep), or when the same statement stores it "
                       "back (`self.f = (move self.f).slice(1, n)`)",
                       "move-field",
                       "The checker needs a direct, restorable path. Pass the record as a "
                       "mutable parameter and restore the field before returning.",
                       DiagnosticPlace(&root, root.m_Span),
                       {{"expression", e.m_Args[0]->m_Span, "the moved place uses this indirect path"}});
        return;
    }
    if (BorrowCfg::MayNeedCleanup(e.m_Type))
    {
        FailBorrow(m_Source, "E0206",
                   "cannot move a field that needs cleanup out through a reference (take "
                   "it with `memory::replace`)",
                   e.m_Span);
        return;
    }
    // DF.3c slice 4: liveness prunes a dead local's references, so a present
    // (`terminal`)
    // `&mut` parameter with an empty RefSet is not used after this move: its
    // loans are already dead and the hole can never be restored before the exit
    // (E0206 ahead of the "reference liveness" E0902 that re-reading `self` for
    // the moved place would raise).
    if (const auto* local = state.Local(root.m_Symbol);
        local && local->m_Value.m_Terminal && local->m_Value.m_References.Empty())
    {
        std::string message = "field of '*";
        message += root.m_Text;
        message += "' moves out here but '";
        message += root.m_Text;
        message += "' is not used again, so the field is never restored before the exit "
                   "(store it back first)";
        FailBorrow(m_Source, "E0206", message, e.m_Span);
        return;
    }
    const auto k_Accessed = Places(*e.m_Args[0], state);
    if (BorrowAborted())
    {
        return;
    }
    for (const auto& place : k_Accessed)
    {
        if (place.m_Path.m_Root != Root::Parameter(root.m_Symbol) || place.m_Path.m_Fields != path)
        {
            // The place no longer designates the caller's referent (a reassigned `var
            // a: &mut It`, or any other provenance), whose holes alone check_holes
            // tracks.
            std::string message = "cannot move a field out through '";
            message += root.m_Text;
            message += "': it may not designate the incoming referent (e.g. after a "
                       "reassignment); move out only through the incoming reference, or "
                       "take it with `memory::replace`";
            FailBorrow(m_Source, "E0206", message, e.m_Span);
            return;
        }
        CheckAccess(place, true, state, e.m_Span);
        if (BorrowAborted())
        {
            return;
        }
    }
    // As move_restore: a live reborrow through the field's references conflicts.
    const LoanSet k_MovedRefs = moved.m_References.Def();
    for (const auto& reference : k_MovedRefs)
    {
        const auto& loan = m_Loans.at(static_cast<size_t>(reference.m_Loan));
        Access place{ReferentPath(loan, reference.m_Loan), reference.m_Permits, ReferentMut(loan),
                     k_MovedRefs.Size() == 1};
        AddParent(place, reference.m_Loan);
        CheckAccess(place, ReferentMut(loan), state, e.m_Span);
        if (BorrowAborted())
        {
            return;
        }
    }
}

auto BorrowChecker::MovedOut(const State& state, const Path& target) -> bool
{
    const Local* owner = LocalFind(state, target);
    if (!owner && target.m_Root.IsParameter())
    {
        owner = MovedOwner(state, target);
        if (owner)
        {
            owner = state.Local(target.m_Root.Symbol());
        }
    }
    if (!owner)
    {
        return false;
    }
    const auto k_Found = MovedAt(owner->m_MovedFields, target.m_Fields);
    return k_Found != owner->m_MovedFields.end() && k_Found->m_Path == target.m_Fields && k_Found->m_Certain;
}

void BorrowChecker::RestoreHole(State& state, const Path& target)
{
    if (!target.m_Root.IsParameter() || !MovedOwner(state, target))
    {
        return;
    }
    auto& holes = state.LocalMut(target.m_Root.Symbol()).m_MovedFields;
    const auto k_First = MovedAt(holes, target.m_Fields);
    auto last = k_First;
    while (last != holes.end() && PrefixOf(target.m_Fields, last->m_Path))
    {
        ++last;
    }
    if (k_First != last)
    {
        Charge(static_cast<uint64_t>(holes.end() - k_First));
        holes.erase(k_First, last);
    }
}

void BorrowChecker::LeavingArm(const Stmt& body, State& branch)
{
    const auto k_Outer = branch.HeldResults();
    struct OpenFrame
    {
        int m_Scope = 0;
        std::vector<int> m_Locals;
    };
    std::vector<OpenFrame> openFrames;
    const auto k_CloseFrames = [&](size_t from) -> bool
    {
        for (size_t idx = from; idx < m_PendingLoopExits.size(); ++idx)
        {
            for (auto it = openFrames.rbegin(); it != openFrames.rend(); ++it)
            {
                Close(m_PendingLoopExits[idx].second, it->m_Scope, it->m_Locals.data(), it->m_Locals.size());
                if (BorrowAborted())
                {
                    return false;
                }
            }
            m_PendingLoopExits[idx].second.ClearHeld();
            m_PendingLoopExits[idx].second.SetHeldResults({});
        }
        return true;
    };
    const auto k_WalkBlock = [&](const auto& self, const Stmt& blk, bool isInner) -> void
    {
        if (isInner)
        {
            ++m_Scope;
        }
        openFrames.push_back({m_Scope, {}});
        const auto k_PopFrame = [&]
        {
            openFrames.pop_back();
            if (isInner)
            {
                --m_Scope;
            }
        };
        for (const auto& st : blk.m_Statements)
        {
            if (!st || !branch.Reachable())
            {
                continue;
            }
            if (st->m_Kind == Stmt::Kind::Block)
            {
                self(self, *st, true);
                if (BorrowAborted())
                {
                    k_PopFrame();
                    return;
                }
                continue;
            }
            if (st->m_Kind == Stmt::Kind::Break || st->m_Kind == Stmt::Kind::Continue)
            {
                branch.SetHeldResults(k_Outer);
                if (branch.HeldResults().m_Definite)
                {
                    FailBorrow(m_Source, "E0301", "this exit would discard an earlier unhandled result argument",
                               st->m_Span);
                    k_PopFrame();
                    return;
                }
                for (const int k_Slot : branch.HeldResults().m_Slots)
                {
                    m_GenericResults.Abandon(static_cast<size_t>(k_Slot));
                }
                const size_t k_ExitAt = m_PendingLoopExits.size();
                m_PendingLoopExits.emplace_back(st.Get(), branch);
                if (!k_CloseFrames(k_ExitAt))
                {
                    k_PopFrame();
                    return;
                }
                branch.SetReachable(false);
                continue;
            }
            if (st->m_Kind != Stmt::Kind::Return)
            {
                const size_t k_StmtExitMark = m_PendingLoopExits.size();
                Simple(*st, branch, k_Outer);
                if (BorrowAborted())
                {
                    k_PopFrame();
                    return;
                }
                if (!k_CloseFrames(k_StmtExitMark))
                {
                    k_PopFrame();
                    return;
                }
                if (st->m_Kind == Stmt::Kind::Binding && st->m_Symbol >= 0)
                {
                    openFrames.back().m_Locals.push_back(st->m_Symbol);
                }
                if (st->m_Kind == Stmt::Kind::Expression && st->m_Expr && st->m_Expr->m_Kind == Expr::Kind::Call &&
                    st->m_Expr->m_Terminates)
                {
                    branch.SetReachable(false);
                }
                continue;
            }
            if (st->m_Expr)
            {
                const size_t k_RetExitMark = m_PendingLoopExits.size();
                const auto k_Value = Expression(*st->m_Expr, branch);
                if (BorrowAborted())
                {
                    k_PopFrame();
                    return;
                }
                if (!k_CloseFrames(k_RetExitMark))
                {
                    k_PopFrame();
                    return;
                }
                if (!branch.Reachable())
                {
                    continue;
                }
                CheckHoles(branch, st->m_Span);
                if (BorrowAborted())
                {
                    k_PopFrame();
                    return;
                }
                VerifyReturn(k_Value, st->m_Span);
                if (BorrowAborted())
                {
                    k_PopFrame();
                    return;
                }
            }
            // Return transfers only its own value. Earlier arguments of
            // the enclosing expression have no callee on this exit.
            branch.SetHeldResults(k_Outer);
            CheckResults(branch, st->m_Span,
                         st->m_Expr && st->m_Expr->m_ResultConstructor && st->m_Expr->m_Text == ".err");
            if (BorrowAborted())
            {
                k_PopFrame();
                return;
            }
            branch.SetReachable(false);
        }
        if (isInner)
        {
            Close(branch, m_Scope, openFrames.back().m_Locals.data(), openFrames.back().m_Locals.size());
        }
        k_PopFrame();
    };
    k_WalkBlock(k_WalkBlock, body, false);
    branch.SetReachable(false);
}

void BorrowChecker::CheckHoles(const State& state, Span span)
{
    for (const auto& parameter : m_Function.m_Parameters)
    {
        if (parameter.m_Type.m_Form != Type::Form::MutableReference)
        {
            continue;
        }
        const auto* local = state.Local(parameter.m_Symbol);
        if (!local || local->m_MovedFields.empty())
        {
            continue;
        }
        const auto& hole = local->m_MovedFields.front();
        std::string message = "field '";
        message += FieldName(local->m_Type, hole.m_Path);
        message += "' of '*";
        message += parameter.m_Name;
        message += hole.m_Certain ? "' was" : "' may have been";
        message += " moved out and is not restored before this exit (store it back first)";
        FailMoved("E0206", message, span, hole.m_Span);
        return;
    }
}

auto BorrowChecker::SamePlace(const Expr& a, const Expr& b) -> bool
{
    if (a.m_Kind != b.m_Kind)
    {
        return false;
    }
    switch (a.m_Kind)
    {
    case Expr::Kind::Name:
        return a.m_Symbol >= 0 && a.m_Symbol == b.m_Symbol && a.m_LinkName.Empty() && b.m_LinkName.Empty();
    case Expr::Kind::Member:
        return a.m_FieldIndices == b.m_FieldIndices && SamePlace(*a.m_Args[0], *b.m_Args[0]);
    case Expr::Kind::Dereference:
        return SamePlace(*a.m_Args[0], *b.m_Args[0]);
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Call:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Cast:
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
    case Expr::Kind::Index:
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
    case Expr::Kind::PointerMethod:
        return false;
    }
}

} // namespace Agni::BorrowInternal
