#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/Places.hpp"
#include "borrow/ReceiverViews.hpp"
#include "borrow/Work.hpp"
#include "DiagnosticRules.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/BorrowTraits.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"

namespace Agni::BorrowInternal
{

auto BorrowChecker::EvaluateCall(const Expr& e, State& state) -> Value
{
    struct CallScope
    {
        const Expr*& m_Active;
        const Expr* m_Previous;
        ~CallScope()
        {
            m_Active = m_Previous;
        }
    } const k_CallScope{m_CurrentCall, std::exchange(m_CurrentCall, &e)};
    Value result = Unknown(e.m_Type);
    const bool k_Capture = m_RegisteringDefer && m_RegisteringDefer->m_Expr.Get() == &e;
    const auto k_Effect = m_ReceiverViews && !k_Capture ? m_ReceiverViews->TaskEffect(e) : TaskEffect::None;
    const int k_Receiver = k_Effect == TaskEffect::None ? -1 : BorrowedLocal(*e.m_Args[0]);
    int spawnedTask = -1;
    const auto k_Rv = ResolveCallReceiverView(m_Program, m_ReceiverViews, m_CurrentUnit, e);
    const ReceiverView* arg0View = k_Rv.m_View;
    const bool k_ResultQuery = [&]() -> bool
    {
        if (k_Capture || e.m_Args.size() != 1 || !e.m_Args[0] || !k_Rv.m_Callee ||
            k_Rv.m_CalleeUnit >= m_Program.m_Units.size() || k_Rv.m_Callee->m_Parameters.size() != 1)
        {
            return false;
        }
        const auto& unit = *m_Program.m_Units[k_Rv.m_CalleeUnit];
        if (!unit.m_ShippedStd || unit.m_Module.m_Name != "std.result")
        {
            return false;
        }
        if (k_Rv.m_Callee->m_Name != "Result.is_ok" && k_Rv.m_Callee->m_Name != "Result.is_err")
        {
            return false;
        }
        const auto& argType = e.m_Args[0]->m_Type;
        if (argType.m_Form != Type::Form::SharedReference || !argType.m_Element ||
            argType.m_Element->m_Form != Type::Form::Result)
        {
            return false;
        }
        const auto& resType = *argType.m_Element;
        if (resType.ContainsLinear())
        {
            return false;
        }
        if (resType.m_Element && (resType.m_Element->ContainsResult() || m_GenericResults.Tracks(*resType.m_Element)))
        {
            return false;
        }
        if (resType.m_Error && (resType.m_Error->ContainsResult() || m_GenericResults.Tracks(*resType.m_Error)))
        {
            return false;
        }
        return true;
    }();
    // F4: a `&mut` result `from self` may lie behind any field the view
    // reads, not only its exclusive ones: `&mut *self.ptr.add(i)` reads `ptr`
    // shared. Its view loans are all exclusive, or the result would hold no
    // `&mut` loan at all.
    const bool k_ViewAllExclusive = arg0View && e.m_BorrowSource == 0 && e.m_Type.ContainsMutableBorrow();
    std::vector<Value> arguments;
    std::optional<Value> spawned; // R8.3: a `Scope.start` closure argument
    LoanSet scopedReceiverRefs;
    Value returnedInput;
    LoanSet moreInputRefs;
    LoanSet freshCarried;
    std::unordered_map<int, size_t> loanParamIndex;
    const auto k_RecordInputLoans = [&](size_t paramIndex, const LoanSet& refs)
    {
        for (const auto& ref : refs)
        {
            const auto [k_It, k_Added] = loanParamIndex.try_emplace(ref.m_Loan, paramIndex);
            if (!k_Added && k_It->second != paramIndex)
            {
                k_It->second = SIZE_MAX;
            }
        }
    };
    bool moreAbsences = false;
    bool moreCanBeEmpty = true;
    // `&mut` arguments into result-bearing storage, reinstated once the call
    // runs (D149).
    std::vector<std::pair<Path, const Type*>> replaced;
    Span deferredResultArgument{};
    // SA.12 (D-C314): a `T from d` store-plan result of a borrow-carrying T
    // (the old value of `*d`, as D775's `replace`); per argument its stored /
    // dest loans.
    const bool k_StoreBorrows = e.m_StoreResult && e.m_Type.ContainsBorrow();
    std::vector<LoanSet> storeSources;
    std::vector<LoanSet> storeDests;
    if (e.m_StoreInto)
    {
        storeSources.resize(e.m_Args.size());
        storeDests.resize(e.m_Args.size());
    }
    // D1123 (two-phase reborrow): a `&mut` local or field reborrow argument
    // is reserved while the later arguments run (a shared loan on its places:
    // reads pass, writes and
    // `&mut` borrows of them are E0202) and activated before the call (its
    // exclusive loan checked against everything live then, the later
    // arguments' loans included). Held entries: [start, own) the argument's
    // own temporaries, [own, end) the reservation.
    struct Reserved
    {
        size_t m_Start, m_Own, m_End;
        Value m_Reborrow;
        std::vector<Access> m_Places;
        Span m_Span;
        const Expr* m_Site;
    };
    std::vector<Reserved> reserved;
    for (size_t step = 0; step < e.m_Args.size(); ++step)
    {
        // c7 slice 4: `operands_first` evaluates the arguments after the first,
        // then the first.
        const size_t k_ArgumentIndex = e.m_OperandsFirst && e.m_Args.size() > 1 ? (step + 1) % e.m_Args.size() : step;
        const auto& arg = e.m_Args[k_ArgumentIndex];
        size_t argumentStart = state.Held().size();
        int sourceLocal = -1;
        Value argument;
        // R4b b6 fix: a `&mut` field of a local ref struct (`g(c.p)`) is
        // reborrowed like a
        // `&mut` local, not moved out (a partial move).
        const Expr* reborrowRoot = nullptr;
        bool throughDeref = false;
        if (arg->m_Type.m_Form == Type::Form::MutableReference &&
            !(arg->m_Type.InterfaceReference() && arg->m_Type.m_Element->FnInterfaceOnce()))
        {
            if (arg->m_Kind == Expr::Kind::Name)
            {
                reborrowRoot = arg.Get();
            }
            else if (arg->m_Kind == Expr::Kind::Dereference && arg->m_IsPlace && arg->m_Type.InterfaceReference() &&
                     arg->m_Args[0]->m_Kind == Expr::Kind::Name)
            {
                // R9: `*r` of `r: &mut &mut I` (a receiver through an `if let`
                // binding of an optional interface reference) reborrows like `r`
                // itself.
                if (arg->m_Args[0]->m_LinkName.Empty())
                {
                    reborrowRoot = arg->m_Args[0].Get();
                }
            }
            else if (arg->m_Kind == Expr::Kind::Member && arg->m_IsPlace)
            {
                const Expr* base = arg.Get();
                while ((base->m_Kind == Expr::Kind::Member && base->m_IsPlace) ||
                       (base->m_Kind == Expr::Kind::Dereference && base->m_IsPlace && base->m_MutablePlace &&
                        (base->m_Args[0]->m_Type.m_Form == Type::Form::MutableReference ||
                         base->m_Args[0]->m_Type.m_Form == Type::Form::Owner)))
                {
                    if (base->m_Kind == Expr::Kind::Dereference)
                    {
                        throughDeref = true;
                    }
                    base = base->m_Args[0].Get();
                }
                if (base->m_Kind == Expr::Kind::Name && base->m_LinkName.Empty())
                {
                    reborrowRoot = base;
                }
            }
        }
        const auto k_ReserveReceiver =
            [&](const std::vector<Access>& basePaths, bool twoPhase, const std::vector<Access>& extraPlaces = {})
        {
            static const std::vector<ReceiverViewEntry> k_WholeView{ReceiverViewEntry{{}, {}, true, {}}};
            const auto& entries = (k_ArgumentIndex == 0 && arg0View) ? arg0View->m_Entries : k_WholeView;
            const size_t k_OwnEnd = state.Held().size();
            std::vector<Access> reservePlaces;
            Value reservation;
            for (const auto& basePlace : basePaths)
            {
                for (const auto& entry : entries)
                {
                    Access fp = basePlace;
                    fp.m_Path.m_Fields.insert(fp.m_Path.m_Fields.end(), entry.m_FieldIndices.begin(),
                                              entry.m_FieldIndices.end());
                    fp.m_Mut = entry.m_Exclusive || k_ViewAllExclusive || !(k_ArgumentIndex == 0 && arg0View);
                    const auto k_Taken = Borrow(*arg, fp, fp.m_Mut, state);
                    if (BorrowAborted())
                    {
                        return;
                    }
                    argument.m_References.Add(k_Taken);
                    if (twoPhase && fp.m_Mut)
                    {
                        const auto k_ReservedRef = Borrow(*arg, fp, false, state, false);
                        if (BorrowAborted())
                        {
                            return;
                        }
                        reservation.m_References.Add(k_ReservedRef);
                        fp.m_HeldLimit = argumentStart;
                        reservePlaces.push_back(std::move(fp));
                    }
                    else if (twoPhase)
                    {
                        // F4 verifier: a field the callee only reads stays shared
                        // borrowed while the later arguments run (no `&mut` /
                        // move).
                        reservation.m_References.Add(k_Taken);
                    }
                }
            }
            if (twoPhase)
            {
                for (auto place : extraPlaces)
                {
                    place.m_HeldLimit = argumentStart;
                    reservePlaces.push_back(std::move(place));
                }
            }
            if (!reservePlaces.empty())
            {
                Retain(state, reservation);
                reserved.push_back({argumentStart, k_OwnEnd, state.Held().size(), argument, std::move(reservePlaces),
                                    arg->m_Span, arg.Get()});
            }
            else
            {
                Retain(state, argument);
            }
        };
        if (reborrowRoot && throughDeref)
        {
            // D2.6 (L-OWN.3): canonicalize an implicit `&mut` place reborrow
            // through
            // `&mut` / `own` dereference (`self.conn`, `s.conn.bump()`) to `&mut
            // *place`, evaluating the base once while keeping `arg->span` and
            // receiver sites.
            const bool k_TwoPhase = k_ArgumentIndex + 1 < e.m_Args.size() && !e.m_OperandsFirst && !k_Capture &&
                                    !e.m_StoreInto && !e.m_ScopedSpawn && arg->m_Type.m_Element &&
                                    !arg->m_Type.m_Element->ContainsBorrow() &&
                                    !arg->m_Type.m_Element->ContainsResult();
            ReborrowHolders holders{{}, argumentStart, arg->m_Span, arg.Get()};
            struct HolderScope
            {
                ReborrowHolders*& m_Active;
                ReborrowHolders* m_Previous;
                ~HolderScope()
                {
                    m_Active = m_Previous;
                }
            } const k_HolderScope{m_ReborrowHolders, std::exchange(m_ReborrowHolders, &holders)};
            m_DerefCarried.clear();
            const auto k_BasePaths = DerefPlaces(*arg, *arg->m_Type.m_Element, arg->m_Span, state);
            if (BorrowAborted() || !state.Reachable())
            {
                return result;
            }
            if ((k_ArgumentIndex == 0 && arg0View) || k_TwoPhase)
            {
                k_ReserveReceiver(k_BasePaths, k_TwoPhase, holders.m_Places);
                if (BorrowAborted())
                {
                    return result;
                }
            }
            else
            {
                argument = BorrowPlaces(*arg, *arg->m_Type.m_Element, k_BasePaths, true, state);
                if (BorrowAborted())
                {
                    return result;
                }
                Retain(state, argument);
            }
            if (!k_TwoPhase && step + 1 < e.m_Args.size())
            {
                for (auto place : holders.m_Places)
                {
                    place.m_HeldLimit = argumentStart;
                    const auto k_ReservedRef = Borrow(*arg, place, true, state, false);
                    if (BorrowAborted())
                    {
                        return result;
                    }
                    state.Hold({k_ReservedRef, place.m_Certain});
                }
            }
            m_DerefCarried.clear();
        }
        else if (reborrowRoot)
        {
            const auto k_Value = Expression(*arg, state, true);
            if (BorrowAborted())
            {
                return result;
            }
            const bool k_TwoPhase = k_ArgumentIndex + 1 < e.m_Args.size() && !e.m_OperandsFirst && !k_Capture &&
                                    !e.m_StoreInto && !e.m_ScopedSpawn && arg->m_Kind != Expr::Kind::Dereference;
            const size_t k_OwnEnd = state.Held().size();
            // Review 1 (D1123): the reborrowed reference's own path (`f`, `c.p`)
            // is accessed exclusively too: a loan of the reference or of the ref
            // struct holding it (`&c`, `getn(&c)`) reads through it, so it
            // conflicts with the
            // `&mut` both before the reborrow and, for a reservation, at
            // activation.
            std::optional<Access> holder;
            if (arg->m_Kind != Expr::Kind::Dereference)
            {
                std::vector<const Expr*> chain;
                for (const Expr* at = arg.Get(); at->m_Kind == Expr::Kind::Member; at = at->m_Args[0].Get())
                {
                    chain.push_back(at);
                }
                Path path{LocalRoot(reborrowRoot->m_Symbol), {}};
                for (auto at = chain.rbegin(); at != chain.rend() && !(*at)->m_UnionMember; ++at)
                {
                    path.m_Fields.push_back((*at)->m_FieldIndices[0]);
                }
                holder = Access{std::move(path), {}, true, true};
                holder->m_HeldLimit = argumentStart;
                CheckAccess(*holder, true, state, arg->m_Span, arg.Get());
                if (BorrowAborted())
                {
                    return result;
                }
            }
            std::vector<Access> places;
            Value reservation;
            Value reborrow;
            const LoanSet k_ValueRefs = k_Value.m_References.Def();
            for (const auto& reference : k_ValueRefs)
            {
                if (!reference.m_At.empty() && reference.m_At[0] == k_CarriedLoans)
                {
                    // D1031: the referent's loans ride on the reborrow unchanged.
                    reborrow.m_References.Add(reference);
                    continue;
                }
                const auto& loan = m_Loans.at(static_cast<size_t>(reference.m_Loan));
                if (k_ArgumentIndex == 0 && arg0View)
                {
                    const Path k_BasePath = ReferentPath(loan, reference.m_Loan);
                    const bool k_BaseMut = ReferentMut(loan);
                    for (const auto& entry : arg0View->m_Entries)
                    {
                        const bool k_Exclusive = entry.m_Exclusive || k_ViewAllExclusive;
                        Access place{k_BasePath, reference.m_Permits, k_Exclusive && k_BaseMut,
                                     k_ValueRefs.Size() == 1};
                        place.m_Path.m_Fields.insert(place.m_Path.m_Fields.end(), entry.m_FieldIndices.begin(),
                                                     entry.m_FieldIndices.end());
                        AddParent(place, reference.m_Loan);
                        place.m_IgnoreLocal = reborrowRoot->m_Symbol;
                        place.m_HeldLimit = argumentStart;
                        const auto k_Taken = Borrow(*arg, place, k_Exclusive, state);
                        if (BorrowAborted())
                        {
                            return result;
                        }
                        reborrow.m_References.Add(k_Taken);
                        if (k_TwoPhase && k_Exclusive)
                        {
                            const auto k_ReservedRef = Borrow(*arg, place, false, state, false);
                            if (BorrowAborted())
                            {
                                return result;
                            }
                            reservation.m_References.Add(k_ReservedRef);
                            places.push_back(std::move(place));
                        }
                        else if (k_TwoPhase)
                        {
                            // F4 verifier: a field the callee only reads stays shared
                            // borrowed while the later arguments run (no `&mut` / move).
                            reservation.m_References.Add(k_Taken);
                        }
                    }
                    continue;
                }
                // CX-688: `let s = &mut *p; f(s)` reborrows the anchor's pointee.
                Access place{ReferentPath(loan, reference.m_Loan), reference.m_Permits, ReferentMut(loan),
                             k_ValueRefs.Size() == 1};
                AddParent(place, reference.m_Loan);
                place.m_IgnoreLocal = reborrowRoot->m_Symbol;
                place.m_HeldLimit = argumentStart;
                const auto k_Taken = Borrow(*arg, place, true, state);
                if (BorrowAborted())
                {
                    return result;
                }
                reborrow.m_References.Add(k_Taken);
                if (k_TwoPhase)
                {
                    const auto k_ReservedRef = Borrow(*arg, place, false, state, false);
                    if (BorrowAborted())
                    {
                        return result;
                    }
                    reservation.m_References.Add(k_ReservedRef);
                    places.push_back(std::move(place));
                }
            }
            if (k_TwoPhase && !places.empty())
            {
                Retain(state, reservation);
                if (holder)
                {
                    places.push_back(std::move(*holder));
                }
                reserved.push_back({argumentStart, k_OwnEnd, state.Held().size(), reborrow, std::move(places),
                                    arg->m_Span, arg.Get()});
            }
            else
            {
                Retain(state, reborrow);
            }
            argument = std::move(reborrow);
            sourceLocal = reborrowRoot->m_Symbol;
        }
        else if (k_ArgumentIndex == 0 && arg->m_Kind == Expr::Kind::Borrow && !arg->m_Args.empty() && arg->m_Args[0] &&
                 !RawDerefPointer(*arg->m_Args[0]) &&
                 (arg0View ||
                  (arg->m_Type.m_Form == Type::Form::MutableReference && AutorefTwoPhase(e, *arg, k_Capture))))
        {
            // F4 review: an autoref `&mut p` receiver (`p.at(p.count - 1)`,
            // `p.bump(p.count)`) is reserved while the later arguments run and
            // activated at the call, as a `&mut` local reborrow is (D1123).
            const bool k_TwoPhase =
                arg->m_Type.m_Form == Type::Form::MutableReference && AutorefTwoPhase(e, *arg, k_Capture);
            m_DerefCarried.clear();
            const auto k_BasePaths = Places(*arg->m_Args[0], state);
            if (BorrowAborted())
            {
                return result;
            }
            k_ReserveReceiver(k_BasePaths, k_TwoPhase);
            if (BorrowAborted())
            {
                return result;
            }
            m_DerefCarried.clear();
        }
        else if (k_ArgumentIndex == 0 && arg0View && arg->m_Type.m_Form == Type::Form::SharedReference)
        {
            const auto k_Value = Expression(*arg, state, true);
            if (BorrowAborted())
            {
                return result;
            }
            Value narrowed = Unknown(arg->m_Type);
            const LoanSet k_ValueRefs = k_Value.m_References.Def();
            const int k_IgnoreSym = (arg->m_Kind == Expr::Kind::Name && arg->m_LinkName.Empty()) ? arg->m_Symbol : -1;
            for (const auto& reference : k_ValueRefs)
            {
                if (!reference.m_At.empty() && reference.m_At[0] == k_CarriedLoans)
                {
                    narrowed.m_References.Add(reference);
                    continue;
                }
                const auto& loan = m_Loans.at(static_cast<size_t>(reference.m_Loan));
                const Path k_BasePath = ReferentPath(loan, reference.m_Loan);
                for (const auto& entry : arg0View->m_Entries)
                {
                    Access place{k_BasePath, reference.m_Permits, false, k_ValueRefs.Size() == 1};
                    place.m_Path.m_Fields.insert(place.m_Path.m_Fields.end(), entry.m_FieldIndices.begin(),
                                                 entry.m_FieldIndices.end());
                    AddParent(place, reference.m_Loan);
                    place.m_IgnoreLocal = k_IgnoreSym;
                    place.m_HeldLimit = argumentStart;
                    const auto k_Taken = Borrow(*arg, place, false, state);
                    if (BorrowAborted())
                    {
                        return result;
                    }
                    narrowed.m_References.Add(k_Taken);
                }
            }
            Retain(state, narrowed);
            argument = std::move(narrowed);
            sourceLocal = k_IgnoreSym;
        }
        else if (arg->m_Type.InterfaceReference() && arg->m_Type.m_Element->FnInterfaceOnce() &&
                 arg->m_Kind == Expr::Kind::Name && arg->m_LinkName.Empty())
        {
            // L7.4: passing `&mut FnOnce` moves its single-call right into the
            // callee.
            argument = Expression(*arg, state, true);
            if (BorrowAborted())
            {
                return result;
            }
            if (state.Reachable())
            {
                const int k_Id = arg->m_Symbol;
                for (const auto& place : Places(*arg, state))
                {
                    CheckAccess(place, true, state, arg->m_Span);
                    if (BorrowAborted())
                    {
                        return result;
                    }
                }
                if (BorrowAborted())
                {
                    return result;
                }
                state.LocalMut(k_Id).m_Status = Local::Status::Moved;
                state.LocalMut(k_Id).m_MoveSite = {arg->m_Span, false};
                RecordMove(m_Source, arg->m_Span, arg->m_Span);
                state.LocalMut(k_Id).m_Value.m_References.Clear();
                argument.m_Moves.Insert(k_Id);
            }
        }
        else
        {
            argument = Expression(*arg, state);
        }
        if (BorrowAborted() || !state.Reachable())
        {
            return result;
        }
        // Callees may exercise the entire declared capability. A moved parent
        // reference cannot bypass a still-live reborrow in the caller.
        for (const auto& reference : argument.m_References.Def())
        {
            const auto& loan = m_Loans.at(static_cast<size_t>(reference.m_Loan));
            const auto& argumentType = ReferenceType(arg->m_Type, reference.m_At);
            if (BorrowAborted())
            {
                return result;
            }
            if (argumentType.m_Form == Type::Form::MutableReference)
            {
                if (auto parameter = WholeParameter(loan.m_Path, *argumentType.m_Element))
                {
                    ReplacementCall edge{e.m_LinkName, k_ArgumentIndex, *parameter, arg->m_Span};
                    if (!m_Cancellation && m_ReplacementEdges.insert(edge).second)
                    {
                        m_Function.m_ReplacementCalls.push_back(std::move(edge));
                    }
                }
            }
            Access place{ReferentPath(loan, reference.m_Loan), reference.m_Permits, ReferentMut(loan),
                         CertainReference(argument, reference)};
            AddParent(place, reference.m_Loan);
            // Alternatives of this one argument are mutually exclusive, not
            // simultaneous loans. Earlier arguments and all other holders remain
            // active.
            place.m_IgnoreLocal = sourceLocal;
            place.m_HeldLimit = argumentStart;
            CheckAccess(place, ReferentMut(loan), state, arg->m_Span);
            if (BorrowAborted())
            {
                return result;
            }
            if (argumentType.m_Form == Type::Form::MutableReference && !state.Pending().Empty() &&
                k_Effect != TaskEffect::Spawn && k_Effect != TaskEffect::Run && place.m_Path.m_Root.IsLocal() &&
                m_Program.IsLangItem(LangItem::LocalExecutor, *argumentType.m_Element))
            {
                UpdateRegistrations(state, place.m_Path.m_Root.Symbol(), Local::k_UnknownExecutor);
            }
            if (argumentType.m_Form == Type::Form::MutableReference &&
                m_GenericResults.MayStoreResult(*argumentType.m_Element))
            {
                // The callee may overwrite the referent: a result still pending
                // under it would be lost, as with a direct store through the
                // reference (D149).
                const auto* owner = LocalFind(state, place.m_Path);
                if (owner && owner->m_TaskExecutor == Local::k_Idle && place.m_Certain &&
                    place.m_Path.m_Fields.empty() && reference.m_At.empty() &&
                    BorrowedLocal(*arg) == place.m_Path.m_Root.Symbol())
                {
                    if (k_Effect == TaskEffect::Take && k_ArgumentIndex == 0)
                    {
                        // The sealed method returns the old output, leaving null.
                        // The call result carries its own ordinary obligation.
                        auto& slot = state.LocalMut(place.m_Path.m_Root.Symbol());
                        slot.m_PendingResults.Clear();
                        slot.m_Value.m_Results.Clear();
                        continue;
                    }
                    if (k_Effect == TaskEffect::Spawn && k_ArgumentIndex == 1 && k_Receiver >= 0)
                    {
                        spawnedTask = place.m_Path.m_Root.Symbol();
                    }
                }
                if (owner)
                {
                    const auto k_Pending =
                        ProjectResults(owner->m_PendingResults, ObligationPrefix(place.m_Path.m_Fields));
                    if (AnyResult(*argumentType.m_Element, k_Pending))
                    {
                        FailBorrow(m_Source, "E0301",
                                   "a result may be overwritten by the callee before it is "
                                   "handled or discarded",
                                   arg->m_Span);
                        return result;
                    }
                    AbandonPaths(*argumentType.m_Element, k_Pending);
                }
                if (k_Capture && !argumentType.m_Element->ContainsResult())
                {
                    m_GenericResults.Abandon(*argumentType.m_Element);
                    continue;
                }
                if (k_Capture && replaced.empty())
                {
                    deferredResultArgument = arg->m_Span;
                }
                replaced.emplace_back(place.m_Path, argumentType.m_Element.get());
            }
        }
        result.m_Moves.Insert(argument.m_Moves.begin(), argument.m_Moves.end());
        // FR-226: querying a non-linear temporary Result with std::result::Result.is_ok / is_err
        // consumes its temporary E0301 obligation without affecting named locals.
        if (k_ResultQuery && k_ArgumentIndex == 0)
        {
            const LoanSet k_Refs = argument.m_References.Def();
            if (k_Refs.Size() == 1)
            {
                const auto& path = m_Loans.at(static_cast<size_t>(k_Refs.begin()->m_Loan)).m_Path;
                if (m_TemporaryRoots.contains(path.m_Root) && path.m_Fields.empty() && LocalFind(state, path))
                {
                    auto& pending = LocalAt(state, path)->m_PendingResults;
                    ExpandToward(pending, path.m_Fields, true);
                    pending.EraseIf(
                        [](const Projection& at)
                        {
                            return at.empty();
                        });
                }
            }
        }
        if (e.m_BorrowSource == k_ArgumentIndex)
        {
            returnedInput = argument;
        }
        if (e.m_StoreInto)
        {
            for (const auto& entry : *e.m_StoreInto)
            {
                if (entry.m_Dest == k_ArgumentIndex)
                {
                    storeDests[k_ArgumentIndex] = argument.m_References.Def();
                }
                for (const auto& from : entry.m_Sources)
                {
                    if (from.m_Index == k_ArgumentIndex && e.m_Args[entry.m_Dest]->m_Type.m_Element->ContainsBorrow())
                    {
                        storeSources[k_ArgumentIndex].Merge(StoreSourceLoans(*arg, from.m_Kind, argument, state));
                        if (BorrowAborted())
                        {
                            return result;
                        }
                    }
                }
            }
        }
        // R4-14 (D949): the result also carries every further listed input's
        // loans.
        if (e.m_BorrowSourcesMore && std::find(e.m_BorrowSourcesMore->begin(), e.m_BorrowSourcesMore->end(),
                                               k_ArgumentIndex) != e.m_BorrowSourcesMore->end())
        {
            const LoanSet k_ArgRefs = argument.m_References.Def();
            k_RecordInputLoans(k_ArgumentIndex, k_ArgRefs);
            moreInputRefs.Merge(k_ArgRefs);
            moreAbsences = moreAbsences || !argument.m_Absences.Empty();
            if (argument.m_References.Empty())
            {
                auto input = argument;
                const bool k_Ok = Available(arg->m_Type, input);
                if (BorrowAborted())
                {
                    return result;
                }
                moreCanBeEmpty = moreCanBeEmpty && k_Ok;
            }
        }
        // R8.3: S1 + the S2 hold also cover a deferred `Scope.start` (it runs
        // at the end of its block, and the closure still borrows only what
        // outlives the join). R4-5 slice 3 (D1032): the moved value's loans
        // ride on the fresh result.
        if (e.m_FreshLoan && k_ArgumentIndex == 1)
        {
            freshCarried = argument.m_References.Def();
        }
        // D1034: `list.get(i)` carries every loan the list holds (root
        // placement).
        if (e.m_CarriedView && k_ArgumentIndex == 0)
        {
            for (const auto& reference : argument.m_References.Def())
            {
                const auto k_LoanPath = m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Path;
                // The receiver's borrow remembers what the list held when it was
                // taken (D745); the list local itself may be pruned right after.
                std::optional<std::vector<Reference>> held;
                if (m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_SharedRecord)
                {
                    held = SharedFields(reference, *arg->m_Type.m_Element);
                }
                else if (const auto k_Found = m_BorrowedCarried.find(reference.m_Loan);
                         k_Found != m_BorrowedCarried.end())
                {
                    held = k_Found->second;
                }
                else
                {
                    held = CarriedReferences(state, k_LoanPath, {}, *arg->m_Type.m_Element);
                }
                if (!held)
                {
                    LostCarried(arg->m_Span,
                                "the loans this list holds could not be identified; "
                                "call `get` on a list local",
                                "borrow-element", m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Span);
                    return result;
                }
                for (const auto& inner : *held)
                {
                    freshCarried.Insert(inner);
                }
            }
        }
        if (e.m_ScopedSpawn && k_ArgumentIndex == 0)
        {
            scopedReceiverRefs = argument.m_References.Check();
        }
        if (e.m_ScopedSpawn && k_ArgumentIndex == 1)
        {
            bool spawnOwnScope = false;
            if (m_Function.m_ScopeBody && !m_Function.m_Parameters.empty() && !scopedReceiverRefs.Empty())
            {
                const size_t k_ScopeParam = m_Function.m_Parameters.size() - 1;
                spawnOwnScope = true;
                for (const auto& reference : scopedReceiverRefs)
                {
                    const auto k_Direct = DirectParameter(m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Path);
                    if (!k_Direct || *k_Direct != k_ScopeParam)
                    {
                        spawnOwnScope = false;
                        break;
                    }
                }
            }
            ScopedSpawnScan(argument.m_References.Check(), arg->m_Span, spawnOwnScope);
            if (BorrowAborted())
            {
                return result;
            }
            spawned = argument;
            spawned->m_Moves.Clear();
        }
        if (k_Capture)
        {
            // sp6f2: sparse -> the escape summary's temporary flags decide; a hit
            // replays the per-reference scan (raising nothing = E9000).
            const bool k_Scan = m_RegionChecks && (!HSide() ||
                                                   [&]
                                                   {
                                                       const auto k_Summary = EscapeOf(argument.m_References);
                                                       return k_Summary.m_TempResource || k_Summary.m_TempRoot;
                                                   }());
            if (BorrowAborted())
            {
                return Unknown(e.m_Type);
            }
            if (k_Scan && HSide())
            {
                DeferScan(argument.m_References.Check(), arg->m_Span);
                if (BorrowAborted())
                {
                    return Unknown(e.m_Type);
                }
                FailBorrow(m_Source, "E9000", "internal error: the replay of a defer check raised nothing",
                           arg->m_Span);
                return Unknown(e.m_Type);
            }
            DeferScan(k_Scan ? argument.m_References.Check() : NoLoans(), arg->m_Span);
            if (BorrowAborted())
            {
                return Unknown(e.m_Type);
            }
            argument.m_Moves.Clear();
            arguments.push_back(std::move(argument));
        }
    }
    // D1123: activate the reserved reborrows, the last first (each held range
    // stays put).
    for (auto at = reserved.rbegin(); at != reserved.rend(); ++at)
    {
        const auto& held = state.Held();
        std::vector<Held> own(held.begin() + static_cast<ptrdiff_t>(at->m_Start),
                              held.begin() + static_cast<ptrdiff_t>(at->m_Own));
        std::vector<Held> tail(held.begin() + static_cast<ptrdiff_t>(at->m_End), held.end());
        state.TruncateHeld(at->m_Start);
        state.AppendHeld(tail.begin(), tail.end());
        for (auto& place : at->m_Places)
        { // the referents, then the holder path
            place.m_HeldLimit.reset();
            CheckAccess(place, true, state, at->m_Span, at->m_Site);
            if (BorrowAborted())
            {
                return result;
            }
        }
        state.TruncateHeld(at->m_Start);
        state.AppendHeld(std::make_move_iterator(own.begin()), std::make_move_iterator(own.end()));
        Retain(state, at->m_Reborrow);
        state.AppendHeld(std::make_move_iterator(tail.begin()), std::make_move_iterator(tail.end()));
    }
    // R8.3 (S2): the closure's loans stay live until the scope body ends (the
    // scope joins after it), held like a deferred call's arguments at the
    // body's outermost scope; a later conflicting use of the place in the
    // body is a borrow error.
    if (spawned && !spawned->m_References.Empty())
    {
        auto& site = m_SpawnSites[&e];
        if (!site)
        {
            site = MakeStmt();
        }
        Value held = std::move(*spawned);
        // One hold per call site (a loop re-runs it): unite with the earlier
        // one.
        for (const auto& action : state.Deferred())
        {
            if (action.m_Site == site.Get() && !action.m_Arguments.empty())
            {
                held = Unite(std::move(held), action.m_Arguments[0]);
            }
        }
        state.DropDeferredIf(
            [&](const Deferred& action)
            {
                return action.m_Site == site.Get();
            });
        NoteHolder(held.m_References, RefRegions::k_Deferred, Agni::Borrow::NoteSite::Defer);
        std::vector<Value> holding;
        holding.push_back(std::move(held));
        state.Defer({site.Get(), 0, std::move(holding)});
    }
    if (k_Capture)
    {
        if (!replaced.empty())
        {
            // It would store a result at scope exit, where nothing can handle it.
            FailBorrowRule(m_Source, DiagnosticRules::k_DeferredResult, e.m_Span,
                           "a deferred call cannot take '&mut' to result-bearing storage", "defer-call",
                           "A result written at scope exit cannot be checked. Call the "
                           "function "
                           "now and handle the new result before leaving the block.",
                           {}, {{"expression", deferredResultArgument, "this mutable argument may receive a result"}});
            return result;
        }
        for (const auto& argument : arguments)
        {
            NoteHolder(argument.m_References, RefRegions::k_Deferred, Agni::Borrow::NoteSite::Defer);
        }
        state.Defer({m_RegisteringDefer, m_Scope, std::move(arguments)});
    }
    else
    {
        for (const auto& [k_Path, k_Referent] : replaced)
        {
            Reinstate(k_Path, *k_Referent, state);
        }
        if (spawnedTask >= 0)
        {
            // A failed spawn on an idle slot leaves it idle. Either way
            // no other executor can subsequently publish an output.
            state.LocalMut(spawnedTask).m_TaskExecutor = k_Receiver;
        }
        else if (k_Effect == TaskEffect::Run && k_Receiver >= 0)
        {
            UpdateRegistrations(state, k_Receiver, Local::k_Idle);
        }
    }
    // Position-independent: a deferred replace is checked at registration
    // too, since the scope-exit run checks nothing (a loan on a scope local
    // would dangle).
    LoanSet resultStored;
    if (e.m_StoreInto)
    {
        resultStored = StoreCall(e, storeSources, storeDests, state);
        if (BorrowAborted())
        {
            return result;
        }
    }
    // A generic `from` contract (including a carried Self.Item) may
    // instantiate to a plain value. Only a result with borrow paths needs
    // loans from the argument.
    if (e.m_BorrowSource && !k_Capture && e.m_Type.ContainsBorrow())
    {
        if (!m_ReturnedOrigins.contains(&e) && m_ReturnedOrigins.size() >= k_SplitOriginSpan - 1)
        { // carried_use_origin
            FailBorrow(m_Source, "E0002", "a function exceeds 2^61 returned-borrow origins", e.m_Span);
            return result;
        }
        auto [origin, inserted] = m_ReturnedOrigins.try_emplace(&e, m_ReturnedOrigins.size());
        (void)inserted;
        const size_t k_Projection = k_ReturnedProjection - origin->second;
        // DF.3c slice 4 (K16c): a `from p.field` result through a reference on
        // an exclusive loan of the field takes a split origin (disjoint per
        // call).
        const bool k_SplitCall = (!e.m_BorrowField.empty() || e.m_BorrowCarried || k_StoreBorrows) && !e.m_FreshLoan &&
                                 e.m_Args[*e.m_BorrowSource]->m_Type.Reference();
        std::vector<std::pair<Projection, Type::Form>> paths;
        BorrowPaths(e.m_Type, {}, paths);
        if (BorrowAborted())
        {
            return result;
        }
        LoanSet returnedInputRefs;
        // D770: a carried `Self.X` result is a `from self.field` with an empty
        // field path.
        const bool k_FromField = !e.m_BorrowField.empty() || e.m_BorrowCarried || k_StoreBorrows;
        bool fieldComplete = false;
        if (k_FromField)
        {
            returnedInputRefs = FieldReferences(e, returnedInput, state, fieldComplete);
            if (BorrowAborted())
            {
                return result;
            }
        }
        else
        {
            returnedInputRefs = returnedInput.m_References.Def();
        }
        // The callee may return the value it just stored (`return *d`, safe
        // code), so a `T from d` result also holds the loans stored into `*d`,
        // not only the old ones.
        if (k_StoreBorrows)
        {
            returnedInputRefs.Merge(resultStored);
        }
        k_RecordInputLoans(*e.m_BorrowSource, returnedInputRefs);
        returnedInputRefs.Merge(moreInputRefs);
        std::optional<DefaultUnionOrigin> defaultUnionInfo;
        if (e.m_BorrowSourcesMore && !e.m_BorrowSourcesMore->empty() && m_ReceiverViews)
        {
            const auto [k_CalleeUnit, k_Callee] = m_ReceiverViews->Callee(e);
            if (k_Callee && k_Callee->m_BorrowFrom.empty() && k_Callee->m_Result.ContainsBorrow() &&
                !k_Callee->m_Closure && k_Callee->m_BorrowSourcesMore && !k_Callee->m_BorrowSourcesMore->empty())
            {
                DefaultUnionOrigin info;
                info.m_CalleeName = k_Callee->m_Name;
                info.m_CalleeUnit = k_CalleeUnit;
                info.m_CalleeSpan = k_Callee->m_Span;
                for (size_t i = 0; i < k_Callee->m_Parameters.size(); ++i)
                {
                    if (i == *k_Callee->m_BorrowSource ||
                        std::find(k_Callee->m_BorrowSourcesMore->begin(), k_Callee->m_BorrowSourcesMore->end(), i) !=
                            k_Callee->m_BorrowSourcesMore->end())
                    {
                        if (ValidIdentifier(k_Callee->m_Parameters[i].m_Name))
                        {
                            info.m_BorrowedParams.push_back(k_Callee->m_Parameters[i].m_Name);
                        }
                    }
                }
                if (info.m_BorrowedParams.size() >= 2)
                {
                    defaultUnionInfo = std::move(info);
                }
            }
        }
        // Fn(T, .., T): T can consume whole opaque values (e.g. an
        // iterator reduction). A non-Copy ref parameter has one loan
        // position. Keep every moved loan there, including its split
        // origin, without nesting another reborrow on each iteration.
        // A concrete reference also has only that position. A concrete
        // aggregate may rearrange its fields and needs the full mapping.
        const bool k_MovedInputs = e.m_MovesOpaqueInputs && (e.m_Type.BorrowParameter() || e.m_Type.Reference());
        for (const auto& reference : returnedInputRefs)
        {
            if (k_MovedInputs)
            {
                result.m_References.Add(reference);
                continue;
            }
            // Copy the loan before borrow() can grow and reallocate the loan
            // table.
            const auto k_Loan = m_Loans.at(static_cast<size_t>(reference.m_Loan));
            Access place{ReferentPath(k_Loan, reference.m_Loan), reference.m_Permits, ReferentMut(k_Loan),
                         returnedInputRefs.Size() == 1 && returnedInput.m_Absences.Empty() && !moreAbsences};
            AddParent(place, reference.m_Loan);
            const size_t k_AtOrigin =
                k_SplitCall && ReferentMut(k_Loan) ? k_SplitProjection - origin->second : k_Projection;
            if (std::find(place.m_Path.m_Fields.begin(), place.m_Path.m_Fields.end(), k_AtOrigin) !=
                place.m_Path.m_Fields.end())
            {
                LostLoopOrigin(e.m_Span, k_Loan.m_Span, true);
                return result;
            }
            const size_t k_TailOrigin = e.m_FreshLoan ? k_FreshOrigin + origin->second : k_AtOrigin;
            if (e.m_FreshLoan)
            {
                place.m_Mut = true;
            }
            // R4b b7: a `from p.field` result borrows what the field carries, not
            // the argument's own loan, so the output's conflict check ignores
            // that loan (a
            // `&R` parameter's reborrow `self` overlaps its carried loans'
            // paths); the result's permits stay without it, so it does not keep
            // the argument live.
            Access checked = place;
            if (k_FromField)
            {
                for (const auto& input : returnedInput.m_References.Def())
                {
                    checked.m_Permits.Merge(input.m_Permits);
                }
            }
            const size_t k_BaseFields = place.m_Path.m_Fields.size();
            const size_t k_CheckedBase = checked.m_Path.m_Fields.size();
            for (const auto& [k_At, k_Kind] : paths)
            {
                bool exclusive = k_Kind == Type::Form::MutableReference;
                if (k_Kind == Type::Form::MutableReference && !ReferentMut(k_Loan) && !e.m_FreshLoan)
                {
                    // Opaque ref parameters may hold only a shared view
                    // (including static text). Carry that capability as is.
                    if (!ReferenceType(e.m_Type, k_At).BorrowParameter())
                    {
                        if (BorrowAborted())
                        {
                            return result;
                        }
                        continue;
                    }
                    if (BorrowAborted())
                    {
                        return result;
                    }
                    exclusive = false;
                }
                place.m_Path.m_Fields.resize(k_BaseFields);
                checked.m_Path.m_Fields.resize(k_CheckedBase);
                place.m_Path.m_Fields.push_back(k_TailOrigin);
                checked.m_Path.m_Fields.push_back(k_TailOrigin);
                if (!e.m_FreshLoan && !k_At.empty())
                {
                    place.m_Path.m_Fields.insert(place.m_Path.m_Fields.end(), k_At.begin(), k_At.end());
                    checked.m_Path.m_Fields.insert(checked.m_Path.m_Fields.end(), k_At.begin(), k_At.end());
                }
                if (k_FromField)
                {
                    if (k_SplitCall && !k_StoreBorrows && k_Kind == Type::Form::MutableReference && ReferentMut(k_Loan))
                    {
                        if (const auto k_SiteIt = m_Identities.find(&e); k_SiteIt != m_Identities.end())
                        {
                            if (const auto k_Own = k_SiteIt->second.find({place.m_Path, true});
                                k_Own != k_SiteIt->second.end())
                            {
                                checked.m_Permits.Insert(k_Own->second);
                            }
                        }
                    }
                    CheckAccess(checked, exclusive, state, e.m_Span, &e);
                    if (BorrowAborted())
                    {
                        return result;
                    }
                }
                auto output = Borrow(e, place, exclusive, state, !k_FromField);
                if (BorrowAborted())
                {
                    return Unknown(e.m_Type);
                }
                output.m_At = k_At;
                if (defaultUnionInfo)
                {
                    std::string sourceParam;
                    if (const auto k_SrcIt = loanParamIndex.find(reference.m_Loan);
                        k_SrcIt != loanParamIndex.end() && k_SrcIt->second != SIZE_MAX)
                    {
                        const auto [k_CalleeU, k_CalleeFn] = m_ReceiverViews->Callee(e);
                        (void)k_CalleeU;
                        if (k_CalleeFn && k_SrcIt->second < k_CalleeFn->m_Parameters.size() &&
                            ValidIdentifier(k_CalleeFn->m_Parameters[k_SrcIt->second].m_Name))
                        {
                            sourceParam = k_CalleeFn->m_Parameters[k_SrcIt->second].m_Name;
                        }
                    }
                    auto [unionSlot, unionInserted] = m_DefaultUnionLoans.try_emplace(output.m_Loan, *defaultUnionInfo);
                    if (unionInserted)
                    {
                        unionSlot->second.m_ConflictingParam = std::move(sourceParam);
                    }
                    else if (unionSlot->second.m_ConflictingParam != sourceParam)
                    {
                        unionSlot->second.m_ConflictingParam.clear();
                    }
                }
                if (!e.m_FreshLoan)
                {
                    auto [slot, added] = m_ReturnedInputOf.try_emplace(output.m_Loan, reference.m_Loan);
                    if (!added && slot->second != reference.m_Loan)
                    {
                        slot->second = -1;
                    }
                }
                const bool k_SharedCarrier =
                    e.m_Type.m_Form == Type::Form::SharedReference && !e.m_CarriedView &&
                    ((e.m_Type.m_Element->m_Form == Type::Form::Named && e.m_Type.m_Element->RefStruct() &&
                      !e.m_Type.m_Element->ContainsMutableBorrow()) ||
                     (e.m_Type.m_Element->m_Form == Type::Form::SharedReference &&
                      !e.m_Type.m_Element->ContainsMutableBorrow()));
                if (k_SharedCarrier)
                {
                    m_Loans.at(static_cast<size_t>(output.m_Loan)).m_SharedRecord = true;
                }
                result.m_References.Add(output);
            }
        }
        // R4-5 slice 3 (D1031 / D1032): a sealed create's fresh referent is no
        // tracked place, so the loans the moved value carries sit on the result
        // at the carried position {result position, carried_loans, value
        // position..}: they stay live (and escape-checked) as long as the
        // result, and `*r` reads them back.
        if (e.m_FreshLoan)
        {
            for (const auto& [k_At, k_Kind] : paths)
            {
                if (k_Kind != Type::Form::MutableReference)
                {
                    continue;
                }
                for (auto carried : freshCarried)
                {
                    Projection position = k_At;
                    position.push_back(k_CarriedLoans);
                    position.insert(position.end(), carried.m_At.begin(), carried.m_At.end());
                    carried.m_At = std::move(position);
                    result.m_References.Add(carried);
                }
            }
        }
        // D1034: a `get` result's referent (a list element) carries the list's
        // loans, each at every borrow position of the element (the list is
        // opaque: which element holds which loan is unknown).
        if (e.m_CarriedView)
        {
            for (const auto& [k_At, k_Kind] : paths)
            {
                const auto& refT = ReferenceType(e.m_Type, k_At);
                if (BorrowAborted())
                {
                    return result;
                }
                const Type& element = *refT.m_Element;
                std::vector<std::pair<Projection, Type::Form>> inside;
                BorrowPaths(element, {}, inside);
                if (BorrowAborted())
                {
                    return result;
                }
                for (const auto& [k_Below, k_InnerKind] : inside)
                {
                    (void)k_InnerKind;
                    for (auto carried : freshCarried)
                    {
                        Projection position = k_At;
                        position.push_back(k_CarriedLoans);
                        position.insert(position.end(), k_Below.begin(), k_Below.end());
                        carried.m_At = std::move(position);
                        result.m_References.Add(carried);
                    }
                }
            }
        }
        // D776 also permits static text when a declared source is null or
        // an empty variant. Keep those return paths reachable, but never
        // replace a missing required loan or a loan lost in a projection.
        if (returnedInputRefs.Empty() && moreCanBeEmpty && state.Reachable() &&
            (fieldComplete ||
             (returnedInput.m_References.Empty() && Available(e.m_Args[*e.m_BorrowSource]->m_Type, returnedInput))))
        {
            if (BorrowAborted())
            {
                return result;
            }
            for (const auto& [k_At, k_Kind] : paths)
            {
                const auto& leaf = ReferenceType(e.m_Type, k_At);
                if (BorrowAborted())
                {
                    return result;
                }
                // An opaque ref parameter can instantiate to a plain value
                // or a static view. Neither supplies an exclusive loan.
                if (!leaf.BorrowParameter() && (k_Kind != Type::Form::SharedReference || !StaticTextResult(leaf)))
                {
                    continue;
                }
                const Access k_Text{{GlobalRoot(k_StaticTextName), {}}, {}, false, true};
                auto output = Borrow(e, k_Text, false, state);
                if (BorrowAborted())
                {
                    return result;
                }
                output.m_At = k_At;
                result.m_References.Add(output);
            }
        }
        if (m_Policy.m_Fault == Agni::Borrow::Fault::Lost)
        {
            result.m_References = {}; // test hook: the result's loans are lost
        }
        if (BorrowAborted())
        {
            return result;
        }
        const bool k_WasReachable = state.Reachable();
        unsigned missing = 0;
        const bool k_Exists = Available(e.m_Type, result, {}, &missing);
        if (BorrowAborted())
        {
            return result;
        }
        // F3: a borrowed result with no loan is an impossible value, so the
        // path ends. Reached from a live local (a borrow-carrying one, or
        // `&x`), that means its loans were lost (a missed referent, a wrong
        // prune, a receiver view too narrow for the result, F4): ending the
        // path here would silently stop checking the rest of the body, so it is
        // an internal error instead. F4 review: a variant whose borrowed
        // payload lost its loans (`Optional<&T>`'s some, a ref enum's) is
        // pruned the same way, leaving its branch unchecked. An input with no
        // loan at all (`pass(o)` of a null `o`), or a `&mut` payload with no
        // `&mut` input
        // (`Context.from_waker(&w)`'s `hook`), is the precise case, not a loss.
        const auto k_InputMut = [&]
        {
            const auto k_MutLoan = [&](const Reference& reference)
            {
                return ReferentMut(m_Loans.at(static_cast<size_t>(reference.m_Loan)));
            };
            if (fieldComplete)
            {
                // Use the selected inputs before result construction. A lost
                // mutable result must still fail even after its loans vanish.
                return std::any_of(returnedInputRefs.begin(), returnedInputRefs.end(), k_MutLoan);
            }
            const LoanSet k_InputRefs = returnedInput.m_References.Def();
            return std::any_of(k_InputRefs.begin(), k_InputRefs.end(), k_MutLoan) ||
                   std::any_of(moreInputRefs.begin(), moreInputRefs.end(), k_MutLoan);
        };
        const bool k_LostVariant = (missing & k_MissingShared) != 0 || ((missing & k_MissingMut) != 0 && k_InputMut());
        if ((!k_Exists || k_LostVariant) && k_WasReachable &&
            (!returnedInput.m_References.Empty() || !moreInputRefs.Empty()))
        {
            // The first source can be a null literal while a later one
            // supplies a live loan. Check all listed inputs for a local.
            const Expr* root = BorrowSourceLocal(e, *e.m_BorrowSource);
            if (!root && e.m_BorrowSourcesMore)
            {
                for (const size_t k_Index : *e.m_BorrowSourcesMore)
                {
                    root = BorrowSourceLocal(e, k_Index);
                    if (root)
                    {
                        break;
                    }
                }
            }
            if (root)
            {
                FailBorrow(m_Source, "E9000",
                           "internal error: borrowed result of a call through '" + root->m_Text + "' has no loan" +
                               (k_Exists ? " in one of its variants" : "") + " in '" + m_Function.m_Name +
                               "' (the rest of the body would go unchecked)",
                           e.m_Span);
                return result;
            }
        }
        state.SetReachable(k_Exists);
        RefreshPresence(result, e.m_Type);
        FilterResults(result);
    }
    else if (!e.m_BorrowSource && !k_Capture && !e.m_StoreResult && e.m_Type.ContainsBorrow() && state.Reachable())
    {
        // RF1.c (D1029): a borrowed result with no borrowed input holds only
        // static data (the callee's verify_return, D776): a shared static-text
        // loan, so a bound `Slice<u8>` result is a live reference.
        std::vector<std::pair<Projection, Type::Form>> paths;
        BorrowPaths(e.m_Type, {}, paths);
        if (BorrowAborted())
        {
            return result;
        }
        const Access k_Text{{GlobalRoot(k_StaticTextName), {}}, {}, false, true};
        for (const auto& [k_At, k_Kind] : paths)
        {
            if (k_Kind == Type::Form::MutableReference)
            {
                continue;
            }
            auto output = Borrow(e, k_Text, false, state);
            if (BorrowAborted())
            {
                return result;
            }
            output.m_At = k_At;
            result.m_References.Add(output);
        }
    }
    return result;
}

} // namespace Agni::BorrowInternal
