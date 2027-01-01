#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "borrow/Cfg.hpp"
#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/Places.hpp"
#include "borrow/ReceiverViews.hpp"
#include "borrow/Work.hpp"
#include "DiagnosticRules.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/Linear.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"
#include "TypedWalk.hpp"

namespace Agni::BorrowInternal
{

void BorrowChecker::SuggestArgumentMove(const Expr& e, const State& state, const char* message) const
{
    if (!m_CurrentCall || !state.Reachable())
    {
        return;
    }
    const auto& args = m_CurrentCall->m_Args;
    const auto k_Argument = std::ranges::find_if(args,
                                                 [&](const auto& arg)
                                                 {
                                                     return arg.Get() == &e;
                                                 });
    if (k_Argument == args.end())
    {
        return;
    }
    const Expr* root = &e;
    bool derefRoot = false;
    const bool k_DirectField = e.m_Kind == Expr::Kind::Member && e.m_IsPlace && e.m_Args.size() == 1;
    if (k_DirectField)
    {
        root = e.m_Args.front().Get();
        if (root->m_Kind == Expr::Kind::Dereference && root->m_IsPlace && root->m_Args.size() == 1 &&
            (root->m_Args.front()->m_Type.Reference() || root->m_Args.front()->m_Type.m_Form == Type::Form::Owner))
        {
            root = root->m_Args.front().Get();
            derefRoot = true;
        }
    }
    if (root->m_Kind != Expr::Kind::Name || !root->m_LinkName.Empty() || root->m_Symbol < 0 ||
        !ValidIdentifier(root->m_Text) || (k_DirectField && !ValidIdentifier(e.m_Text)))
    {
        return;
    }
    const auto k_Place = k_DirectField ? root->m_Text + "." + e.m_Text : root->m_Text;
    const bool k_ValidSpan = e.m_Span.m_Start < e.m_Span.m_End && e.m_Span.m_End <= m_Source.m_Text.size();
    const std::string_view k_Written =
        k_ValidSpan ? std::string_view(m_Source.m_Text).substr(e.m_Span.m_Start, e.m_Span.m_End - e.m_Span.m_Start)
                    : std::string_view{};
    if (derefRoot && k_Written != k_Place)
    {
        return;
    }
    auto diagnostic = DiagnosticRules::Error(m_Source, DiagnosticRules::k_ConsumeArgument, e.m_Span, message,
                                             "pass-by-value", "Use `move` only if the caller can give up this value.");
    if (!diagnostic.m_Facts.has_value())
    {
        FailBorrow(m_Source, std::move(diagnostic));
        return;
    }
    auto& facts = *diagnostic.m_Facts;
    facts.m_Place = k_Place;
    if (m_ReceiverViews && m_CurrentCall->m_DynSlot == -1)
    {
        const auto [k_Unit, k_Callee] = m_ReceiverViews->Callee(*m_CurrentCall);
        const auto k_Index = static_cast<size_t>(k_Argument - args.begin());
        if (k_Callee && k_Unit < m_Program.m_Units.size() && k_Index < k_Callee->m_Parameters.size())
        {
            const auto* declaration = m_Program.m_Units[k_Unit]->m_Source;
            const auto k_Span = k_Callee->m_Parameters[k_Index].m_Span;
            if (declaration && k_Span.m_Start < k_Span.m_End && k_Span.m_End <= declaration->m_Text.size())
            {
                facts.m_Origin.push_back(
                    {"contract", declaration->Locate(k_Span), "this parameter takes its argument by value"});
            }
        }
    }
    bool canSuggest =
        m_ReceiverViews && !m_CheckingGuard && m_CurrentCall->m_DynSlot == -1 && !m_CurrentCall->m_OperandsFirst &&
        !m_RegisteringDefer && e.m_Span.m_Start > m_CurrentCall->m_Span.m_Start &&
        e.m_Span.m_End <= m_CurrentCall->m_Span.m_End && k_ValidSpan && !e.m_Type.ContainsBorrow() && !derefRoot;
    if (canSuggest && k_DirectField)
    {
        const auto k_Owner = m_Program.m_Structures->find(root->m_Type.m_Name);
        canSuggest = !root->m_Type.Reference() && root->m_Type.m_Form != Type::Form::Owner &&
                     k_Owner != m_Program.m_Structures->end() && !k_Owner->second->HasDestructor();
    }
    if (canSuggest)
    {
        const auto* local = state.Local(root->m_Symbol);
        canSuggest = k_Written == k_Place && local && local->m_Status == Local::Status::Ready &&
                     local->m_MovedFields.empty() && !m_PlaceIndex.Loaned(LocalRoot(root->m_Symbol)) &&
                     IsolatedMove(e, *root, m_CurrentCall->m_Span.m_Start);
    }
    if (canSuggest)
    {
        facts.m_Reviews.push_back(MoveEdit(e));
    }
    FailBorrow(m_Source, std::move(diagnostic));
}

auto BorrowChecker::IsolatedMove(const Expr& e, const Expr& root, size_t start) const -> bool
{
    // Liveness tracks holders of loans, not every owner. A second use in
    // this call, a later use, a loop or a write back to the same binding
    // can make a move invalid even when the argument itself is ready.
    const auto k_Encloses = [&](Span span)
    {
        return span.m_Start <= e.m_Span.m_Start && e.m_Span.m_End <= span.m_End;
    };
    for (const auto& instruction : m_Cfg.m_Instructions)
    {
        const auto* use = instruction.m_Expr;
        // The receiver of a lowered indexing call can be evaluated after
        // its operands, and an indexed store can evaluate its RHS first.
        // In either case an earlier spelling may be a later read.
        if (use && k_Encloses(use->m_Span) &&
            (use->m_OperandsFirst || (use->m_Kind == Expr::Kind::Index && use->m_Type.ContainsBorrow())))
        {
            return false;
        }
        if (use && use != &root && use->m_Kind == Expr::Kind::Name && use->m_Symbol == root.m_Symbol &&
            use->m_Span.m_Start >= start)
        {
            return false;
        }
        const auto* st = instruction.m_Stmt;
        // Lazy defers run in reverse order at exit. The liveness graph omits owner
        // reads, so inspect the deferred body before offering a move at any earlier
        // use.
        if (st && st->m_Kind == Stmt::Kind::Defer && instruction.m_Kind == BorrowCfg::Instruction::Kind::Before)
        {
            bool deferred = false;
            TypedWalk::WalkReachStmtImpl(
                *st,
                [&](const Expr& x)
                {
                    if (x.m_Kind == Expr::Kind::Name && x.m_LinkName.Empty() && x.m_Symbol == root.m_Symbol)
                    {
                        deferred = true;
                    }
                },
                [](const Type&)
                {
                });
            if (deferred)
            {
                return false;
            }
        }
        if (st && k_Encloses(st->m_Span) &&
            (st->m_ValueFirst || st->m_Kind == Stmt::Kind::While || st->m_Kind == Stmt::Kind::For ||
             st->m_Kind == Stmt::Kind::ConstFor ||
             (st->m_Kind == Stmt::Kind::Assign && st->m_Place && BorrowCfg::ChainRoot(*st->m_Place) == root.m_Symbol)))
        {
            return false;
        }
    }
    return true;
}

void BorrowChecker::RejectDiscard(const Expr& e, const Local& local, const char* message) const
{
    if (e.m_Symbol < 0 || !e.m_LinkName.Empty() || !ValidIdentifier(e.m_Text))
    {
        return;
    }
    for (const auto& step : m_Cfg.m_Instructions)
    {
        const auto* st = step.m_Stmt;
        if (!st || st->m_Kind != Stmt::Kind::Discard || st->m_DestructureEnd || st->m_Expr.Get() != &e)
        {
            continue;
        }
        auto diagnostic =
            DiagnosticRules::Error(m_Source, DiagnosticRules::k_DiscardOwner, e.m_Span, message, "discard",
                                   "Discard consumes the owner. Keep the value if it is still needed or "
                                   "borrowed.");
        if (!diagnostic.m_Facts.has_value())
        {
            FailBorrow(m_Source, std::move(diagnostic));
            return;
        }
        auto& facts = *diagnostic.m_Facts;
        BindingOrigin(facts, e.m_Symbol, "owner '");
        const std::string_view k_Text = m_Source.m_Text;
        if (m_ReceiverViews && !m_CheckingGuard && !m_RegisteringDefer && !m_CurrentCall && !facts.m_Origin.empty() &&
            facts.m_Place == e.m_Text && local.m_Status == Local::Status::Ready && local.m_MovedFields.empty() &&
            !e.m_Type.ContainsBorrow() && !m_PlaceIndex.Loaned(LocalRoot(e.m_Symbol)) &&
            st->m_Span.m_Start < e.m_Span.m_Start && e.m_Span.m_Start < e.m_Span.m_End &&
            e.m_Span.m_End <= k_Text.size() && k_Text.substr(st->m_Span.m_Start).starts_with("discard") &&
            k_Text.substr(e.m_Span.m_Start, e.m_Span.m_End - e.m_Span.m_Start) == e.m_Text &&
            IsolatedMove(e, e, st->m_Span.m_Start))
        {
            facts.m_Notes.push_back("Write `discard move " + facts.m_Place + "` only if its lifetime should end here.");
            facts.m_Reviews.push_back(MoveEdit(e));
        }
        FailBorrow(m_Source, std::move(diagnostic));
        return;
    }
}

auto BorrowChecker::EvaluateBorrow(const Expr& e, State& state) -> Value
{
    Value value;
    const bool k_Mut = e.m_Type.m_Form == Type::Form::MutableReference;
    if (const Expr* pointer = RawDerefPointer(*e.m_Args[0]))
    {
        // H2.2c (D662): `&*p` / `&(*p).f` (unsafe) has no loan path of its own:
        // the reference borrows the pointer's place instead (scoped like `&p`,
        // D660), so it never outlives the pointer and the pointer is not
        // reassigned meanwhile. RF1.j (F-017): the pointer place is read once,
        // so `&(*self.ptr).f` (the receiver of `(*self.ptr).f.m()`) does not
        // read `self` after its last use.
        const auto k_PointerPlaces = Places(*pointer, state);
        if (BorrowAborted())
        {
            return value;
        }
        std::vector<const Expr*> indices;
        for (const Expr* at = e.m_Args[0].Get(); at->m_Kind != Expr::Kind::Dereference; at = at->m_Args[0].Get())
        {
            if (at->m_Kind == Expr::Kind::Index)
            {
                indices.push_back(at->m_Args[1].Get());
            }
        }
        for (auto it = indices.rbegin(); it != indices.rend(); ++it)
        {
            Expression(**it, state);
            if (BorrowAborted())
            {
                return value;
            }
        }
        if (state.Reachable())
        {
            // A shared loan on the pointer, even for `&mut *p`: the pointee's
            // exclusivity is the unsafe block's contract, not the pointer
            // binding's. CX-688: the loan anchors the pointee place a deref
            // through the reference reaches (referent_path), exclusive for `&mut
            // *p`.
            for (const auto& place : k_PointerPlaces)
            {
                const auto k_Reference = Borrow(e, place, false, state);
                if (BorrowAborted())
                {
                    return value;
                }
                auto& loan = m_Loans.at(static_cast<size_t>(k_Reference.m_Loan));
                loan.m_Anchor = true;
                loan.m_AnchorMut = k_Mut;
                value.m_References.Add(k_Reference);
            }
        }
        return value;
    }
    m_DerefCarried.clear();
    const auto k_Paths = Places(*e.m_Args[0], state);
    if (BorrowAborted())
    {
        m_DerefCarried.clear();
        return value;
    }
    value = BorrowPlaces(e, e.m_Args[0]->m_Type, k_Paths, k_Mut, state);
    m_DerefCarried.clear();
    return value;
}

auto BorrowChecker::EvaluateMove(const Expr& e, State& state) -> Value
{
    const auto& operand = *e.m_Args[0];
    const bool k_Projected = m_GenericResults.Tracks(e.m_Type) && operand.m_IsPlace &&
                             (operand.m_Kind == Expr::Kind::Dereference || operand.m_Kind == Expr::Kind::Member);
    m_ConsumeNext = k_Projected;
    auto value = Expression(operand, state, true);
    m_ConsumeNext = false;
    if (BorrowAborted())
    {
        return value;
    }
    if (m_GenericResults.Tracks(e.m_Type) && !k_Projected)
    {
        Consume(Places(operand, state), state);
        if (BorrowAborted())
        {
            return value;
        }
    }
    if (!e.m_Type.Copyable())
    {
        if (e.m_Args[0]->m_Kind == Expr::Kind::Member)
        {
            MoveField(e, value, state);
            return value;
        }
        if (e.m_Args[0]->m_Kind == Expr::Kind::Index)
        {
            // DF.1a (D-DF8): an element is borrowed or replaced, never moved out.
            FailBorrow(m_Source, "E0206",
                       "cannot move out of an array or view element; borrow it "
                       "(`&a[i]`) or take it with `memory::replace(&mut a[i], v)` "
                       "(`view.swap(i, j)` exchanges two elements)",
                       e.m_Span);
            return value;
        }
        if (e.m_Args[0]->m_Kind == Expr::Kind::Name && !e.m_Args[0]->m_LinkName.Empty())
        {
            FailBorrow(m_Source, "E0205", "a static is never moved out; borrow it with `&`", e.m_Span);
            return value;
        }
        if (e.m_Args[0]->m_Kind != Expr::Kind::Name)
        {
            FailBorrow(m_Source, "E0901", "partial moves of noncopyable places are not implemented", e.m_Span);
            return value;
        }
        const int k_Id = e.m_Args[0]->m_Symbol;
        // DF.3b slice 6: a move conflicts with every live loan on the place,
        // whatever its type. Gating on `needs_cleanup()` let a generic body
        // move a borrowed `T` (T may be a drop type) and a ref struct carry
        // `&mut` loans past the move.
        for (const auto& place : Places(*e.m_Args[0], state))
        {
            if (BorrowAborted())
            {
                return value;
            }
            CheckAccess(place, true, state, e.m_Span);
            if (BorrowAborted())
            {
                return value;
            }
        }
        if (BorrowAborted())
        {
            return value;
        }
        state.LocalMut(k_Id).m_Status = Local::Status::Moved;
        state.LocalMut(k_Id).m_MoveSite = {e.m_Span, e.m_InferredCapture};
        RecordMove(m_Source, e.m_Span,
                   e.m_Args[0]->m_Span); // R3d.5 facts hook (D260)
        state.LocalMut(k_Id).m_Value.m_References.Clear();
        value.m_Moves.Insert(k_Id);
    }
    return value;
}

auto BorrowChecker::EvaluatePlace(const Expr& e, State& state, bool inspect) -> Value
{
    if (e.m_Kind == Expr::Kind::Index)
    {
        if (!inspect && !e.m_Type.Copyable())
        {
            FailBorrow(m_Source, "E0205",
                       "a noncopyable array or view element cannot be copied out; borrow "
                       "it (`&a[i]`) or take it with `memory::replace(&mut a[i], v)`",
                       e.m_Span);
            return Unknown(e.m_Type);
        }
        if (!e.m_Type.ContainsBorrow())
        {
            for (const auto& place : Places(e, state))
            {
                CheckAccess(place, false, state, e.m_Span);
                if (BorrowAborted())
                {
                    return Unknown(e.m_Type);
                }
            }
            return Unknown(e.m_Type);
        }
        if (!e.m_IsPlace)
        {
            // PF1.b (D1036): an element of an array value holds all of the array's
            // loans.
            const auto k_Base = Expression(*e.m_Args[0], state);
            if (BorrowAborted())
            {
                return Unknown(e.m_Type);
            }
            if (state.Reachable())
            {
                Expression(*e.m_Args[1], state);
                if (BorrowAborted())
                {
                    return Unknown(e.m_Type);
                }
            }
            return ProjectValue(k_Base, {}, e.m_Type);
        }
    }
    if (!inspect && !e.m_Type.Copyable())
    {
        constexpr auto k_Message = "noncopyable field requires explicit `move` (`move x.field`), "
                                   "borrow "
                                   "(`&x.field`), or struct destructuring";
        SuggestArgumentMove(e, state, k_Message);
        if (BorrowAborted())
        {
            return Unknown(e.m_Type);
        }
        if (!e.m_IsPlace)
        {
            FailBorrowRule(m_Source, DiagnosticRules::k_TemporaryField, e.m_Span, k_Message, "consume-field",
                           "The checker needs a named owner to track the move. Bind the "
                           "record first, then explicitly move the field from that binding.",
                           {}, {{"expression", e.m_Args[0]->m_Span, "this field has no stable owner"}});
            return Unknown(e.m_Type);
        }
        FailBorrow(m_Source, "E0205", k_Message, e.m_Span);
        return Unknown(e.m_Type);
    }
    if (e.m_IsPlace)
    {
        // Consumed (a copy, or the operand of `move`): its obligations go with
        // the value. Evaluated once: a second walk would see a pruned reference
        // (R4a.7).
        const bool k_Take = std::exchange(m_ConsumeNext, false) || !inspect;
        m_DerefCarried.clear();
        const auto k_Accessed = Places(e, state);
        if (BorrowAborted())
        {
            return Unknown(e.m_Type);
        }
        if (k_Take && m_GenericResults.Tracks(e.m_Type) && k_Accessed.size() > 1)
        {
            // Which referent the copy came from is unknown, so no obligation can
            // be cleared: the same rule as `discharge` (D148).
            for (const auto& place : k_Accessed)
            {
                const auto* local = LocalFind(state, place.m_Path);
                if (local && !ProjectResults(local->m_PendingResults, place.m_Path.m_Fields).Empty())
                {
                    LostResult(e.m_Span, "read-result");
                    return Unknown(e.m_Type);
                }
            }
        }
        std::optional<Value> result;
        for (const auto& place : k_Accessed)
        {
            if (m_ReborrowHolders)
            {
                Access holder = place;
                holder.m_Mut = true;
                holder.m_HeldLimit = m_ReborrowHolders->m_HeldLimit;
                CheckAccess(holder, true, state, m_ReborrowHolders->m_Span, m_ReborrowHolders->m_Site);
                if (BorrowAborted())
                {
                    return Unknown(e.m_Type);
                }
                m_ReborrowHolders->m_Places.push_back(std::move(holder));
            }
            else
            {
                CheckAccess(place, false, state, e.m_Span);
                if (BorrowAborted())
                {
                    return Unknown(e.m_Type);
                }
            }
            if (m_GenericResults.Tracks(e.m_Type) || e.m_Type.ContainsBorrow())
            {
                // A copy out of a reference parameter's referent starts fresh
                // obligations; the referent's stay with the caller (D148).
                // R4b b6: a borrowed field of a ref struct local copies its loans.
                // D1031: a fresh arena place is no local's storage.
                const bool k_Fresh =
                    RecordedCarried(place.m_Path.m_Root, place.m_Path.m_Fields) ||
                    std::any_of(place.m_Path.m_Fields.begin(), place.m_Path.m_Fields.end(), FreshField);
                const auto* local = k_Fresh ? nullptr : LocalFind(state, place.m_Path);
                // R4b b7: through a `&R` parameter, the field's carried loans
                // (D745).
                std::optional<std::vector<Reference>> carried;
                if (e.m_Type.ContainsBorrow() && !local)
                {
                    if (StaticLifetimeRoot(place.m_Path.m_Root))
                    {
                        std::vector<std::pair<Projection, Type::Form>> paths;
                        BorrowPaths(e.m_Type, {}, paths);
                        if (BorrowAborted())
                        {
                            return Unknown(e.m_Type);
                        }
                        const Access k_Text{{place.m_Path.m_Root, {}}, {}, false, true};
                        std::vector<Reference> staticRefs;
                        for (const auto& [k_At, k_Kind] : paths)
                        {
                            if (k_Kind == Type::Form::MutableReference)
                            {
                                continue;
                            }
                            auto r = Borrow(e, k_Text, false, state);
                            if (BorrowAborted())
                            {
                                return Unknown(e.m_Type);
                            }
                            r.m_At = k_At;
                            staticRefs.push_back(std::move(r));
                        }
                        carried = std::move(staticRefs);
                    }
                    else
                    {
                        carried = CarriedReferences(state, place.m_Path, {}, e.m_Type);
                    }
                }
                if (e.m_Type.ContainsBorrow() && !carried &&
                    (!local || ObligationPrefix(place.m_Path.m_Fields) != place.m_Path.m_Fields))
                {
                    FailBorrowRule(m_Source, DiagnosticRules::k_IndirectField, e.m_Span,
                                   "a borrowed field read through a reference is not supported "
                                   "yet",
                                   "read-field",
                                   "The checker cannot trace the field's loans through this "
                                   "reference. Pass the borrowed field directly instead.",
                                   {}, {{"expression", e.m_Span, "this read needs the field's inner loans"}});
                    return Unknown(e.m_Type);
                }
                auto projected = local && ObligationPrefix(place.m_Path.m_Fields) == place.m_Path.m_Fields
                                     ? ProjectValue(local->m_Value, place.m_Path.m_Fields, e.m_Type)
                                     : Unknown(e.m_Type);
                if (carried)
                {
                    for (const auto& reference : *carried)
                    {
                        projected.m_References.Add(reference);
                    }
                }
                result = result ? Unite(std::move(*result), projected) : std::move(projected);
            }
        }
        if (result)
        {
            if (k_Take && m_GenericResults.Tracks(e.m_Type))
            {
                Consume(k_Accessed, state);
            }
            return std::move(*result);
        }
    }
    else
    {
        auto base = Expression(*e.m_Args[0], state);
        if (BorrowAborted())
        {
            return Unknown(e.m_Type);
        }
        if (e.m_Kind != Expr::Kind::Member)
        {
            return Unknown(e.m_Type);
        }
        const Projection k_Prefix{e.m_FieldIndices[0]};
        ExpandToward(base.m_Results, k_Prefix, false);
        if (BorrowAborted())
        {
            return Unknown(e.m_Type);
        }
        for (const auto& path : base.m_Results)
        {
            if (!Within(path, k_Prefix) && ResultPosition(e.m_Args[0]->m_Type, path))
            {
                FailBorrow(m_Source, "E0301",
                           "field selection would discard an unhandled result in "
                           "another field",
                           e.m_Span);
                return Unknown(e.m_Type);
            }
        }
        for (const auto& path : base.m_Results)
        {
            if (!Within(path, k_Prefix) && AbandonPath(e.m_Args[0]->m_Type, path))
            {
                std::string what = "field selection would drop a linear value in another "
                                   "field or the value itself";
                what += LinearConsumeHint(m_Program, e.m_Args[0]->m_Type);
                FailBorrowRule(m_Source, DiagnosticRules::k_LinearProjection, e.m_Span, std::move(what), "select-field",
                               "Bind the aggregate and consume all its linear values.", {},
                               {{"expression", e.m_Args[0]->m_Span, "this aggregate contains a linear value"}});
                return Unknown(e.m_Type);
            }
        }
        return ProjectValue(base, k_Prefix, e.m_Type);
    }
    return Unknown(e.m_Type);
}

} // namespace Agni::BorrowInternal
