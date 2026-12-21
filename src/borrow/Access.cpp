#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/PlaceIndex.hpp"
#include "borrow/Places.hpp"
#include "borrow/ReceiverViews.hpp"
#include "borrow/Work.hpp"
#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/ReceiverView.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"

namespace Agni::BorrowInternal
{

void BorrowChecker::AddLoan(Loan loan, bool signature)
{
    // D188 A guard: the sparse engine's stale-reference mask (D186) is sound only
    // while every loan root is in A, so a root outside it reruns the body dense
    // (check_body); CLOSE_CHECK turns it into E9000. Globals carry no local
    // state; signature loans are not `&` sites.
    const Root k_Root = loan.m_Path.m_Root;
    if (m_BodyEngine == Agni::Borrow::Engine::Sparse && !signature && (k_Root.IsLocal() || k_Root.IsParameter()) &&
        m_Liveness && !m_Liveness->Addressed(k_Root.Symbol()))
    {
        if (CloseCheck())
        {
            FailBorrow(m_Source, "E9000",
                       "internal error: loan root outside the addressed set (A) in '" + m_Function.m_Name + "'",
                       loan.m_Span);
            return;
        }
        BorrowAbort() = BorrowAbort::AddressedMiss;
        return;
    }
    m_PlaceIndex.AddLoan(loan.m_Path.m_Root, loan.m_Path.m_Fields, loan.m_Mut);
    if (m_BodyEngine == Agni::Borrow::Engine::Sparse)
    { // the C side's index: the dense oracle pays nothing
        m_LoansByRoot[loan.m_Path.m_Root].push_back(static_cast<int>(m_Loans.size()));
    }
    RecordLoan(m_Source, loan.m_Span, loan.m_Mut); // R3d.5 facts hook (D260)
    m_Loans.push_back(std::move(loan));
}

auto BorrowChecker::Conflicting(const Access& place, bool write, int id) const -> bool
{
    const SiteScope k_SiteScope(Site::Interval);
    const auto& loan = m_Loans.at(static_cast<size_t>(id));
    if (!Overlaps(place.m_Path, loan.m_Path) || (!write && !loan.m_Mut))
    {
        return false;
    }
    if (loan.m_HandleRead && place.m_Path.m_Fields.size() > loan.m_Path.m_Fields.size() &&
        place.m_Path.m_Fields[loan.m_Path.m_Fields.size()] == k_OwnerDeref)
    {
        return false;
    }
    if (place.m_HandleRead && loan.m_Path.m_Fields.size() > place.m_Path.m_Fields.size() &&
        std::equal(place.m_Path.m_Fields.begin(), place.m_Path.m_Fields.end(), loan.m_Path.m_Fields.begin()) &&
        loan.m_Path.m_Fields[place.m_Path.m_Fields.size()] == k_OwnerDeref)
    {
        return false;
    }
    return true;
}

void BorrowChecker::CheckAccess(const Access& place, bool write, const State& state, Span span, const Expr* site,
                                const Expr* destination)
{
    if (BorrowAborted() || !state.Reachable() || !m_RegionChecks)
    {
        return;
    }
    if (m_PlaceIndex.Overlapping(place.m_Path.m_Root, place.m_Path.m_Fields, !write) == 0)
    {
        return;
    }
    if (HSide())
    {
        // H finds whether any live loan conflicts; a hit replays the step's query
        // with the explicit sets on the same state, which raises the exact dense
        // diagnostic (lowest loan id, certain / may wording, E0902). A replay that
        // raises nothing = E9000.
        const auto k_HQuery = [&]
        {
            for (const int k_Id : ActiveH(state, place.m_IgnoreLocal, place.m_HeldLimit).Minus(place.m_Permits))
            {
                if (WorkStopped())
                {
                    return false;
                }
                Charge(1);
                if (WorkStopped())
                {
                    return false;
                }
                if (Conflicting(place, write, k_Id))
                {
                    return true;
                }
            }
            return false;
        };
        // sp6g3b: H and C dovetailed, the first done decides.
        const bool k_Hit = Dovetail(k_HQuery,
                                    [&]
                                    {
                                        return !ActiveC(place, write, state).Empty();
                                    });
        if (BorrowAborted())
        {
            return;
        }
        if (SparseCrosscheck())
        {
            const MeterPause k_Pause;
            const IdSet k_CSide = ActiveC(place, write, state);
            if (k_HQuery() != k_Hit)
            {
                FailBorrow(m_Source, "E9000",
                           "internal error: the dovetail answer differs from the H query "
                           "(access)",
                           span);
                return;
            }
            IdSet expected;
            for (const int k_Id : Active(state, place.m_IgnoreLocal, place.m_HeldLimit).m_All.Minus(place.m_Permits))
            {
                if (Conflicting(place, write, k_Id))
                {
                    expected.Insert(k_Id);
                }
            }
            if (BorrowAborted())
            {
                return;
            }
            if (k_CSide != expected || k_CSide.Empty() == k_Hit)
            {
                FailBorrow(m_Source, "E9000",
                           "internal error: the C query differs from the explicit conflicting "
                           "loans",
                           span);
                return;
            }
        }
        if (!k_Hit)
        {
            return;
        }
        AccessExplicit(place, write, state, span, site, destination);
        if (BorrowAborted())
        {
            return;
        }
        FailBorrow(m_Source, "E9000", "internal error: the replay of an access conflict raised nothing", span);
        return;
    }
    AccessExplicit(place, write, state, span, site, destination);
}

void BorrowChecker::DropCarried(const LoanSet& carried, const State& state, std::optional<Span> span)
{
    if (carried.Empty())
    {
        return;
    }
    struct Note
    {
        bool& m_On;
        ~Note()
        {
            m_On = false;
        }
    } const k_Note{m_DropUseNote = true};
    const Span k_At = span ? *span : m_Loans.at(static_cast<size_t>((*carried.begin()).m_Loan)).m_Span;
    CarriedAccess(carried, true, state, k_At);
}

auto BorrowChecker::DiagnosticPlace(const Expr* named, Span span) const -> std::string
{
    if (named && named->m_Kind == Expr::Kind::Borrow && !named->m_Args.empty())
    {
        named = named->m_Args.front().Get();
    }
    if (named && named->m_Kind == Expr::Kind::Name && ValidIdentifier(named->m_Text))
    {
        return named->m_Text;
    }
    if (span.m_Start < span.m_End && span.m_End <= m_Source.m_Text.size())
    {
        const auto k_Text = std::string_view(m_Source.m_Text).substr(span.m_Start, span.m_End - span.m_Start);
        if (ValidIdentifier(k_Text))
        {
            return std::string(k_Text);
        }
    }
    return {};
}

void BorrowChecker::LostLoopOrigin(Span span, Span loan, bool returned, const Expr* site) const
{
    auto diagnostic = DiagnosticRules::Error(
        m_Source, returned ? DiagnosticRules::k_ReturnedOrigin : DiagnosticRules::k_ReborrowIdentity, span,
        returned ? "loop-carried returned-borrow origin requires a more precise "
                   "analysis"
                 : "loop-carried reborrow identity requires a more precise analysis",
        returned ? "borrow-result" : "reborrow",
        "End the borrow in each iteration and borrow from the owner again in the "
        "next one.");
    if (diagnostic.m_Facts.has_value())
    {
        diagnostic.m_Facts->m_Place = DiagnosticPlace(site, span);
        diagnostic.m_Facts->m_Origin.push_back(
            {"loan", m_Source.Locate(loan), "this borrow site can run in more than one iteration"});
    }
    FailBorrow(m_Source, std::move(diagnostic));
}

void BorrowChecker::AccessExplicit(const Access& place, bool write, const State& state, Span span, const Expr* site,
                                   const Expr* destination)
{
    // Ascending loan ids, as the ordered map this replaced: the first conflict
    // reported is the same loan.
    const auto k_Live = Active(state, place.m_IgnoreLocal, place.m_HeldLimit);
    if (BorrowAborted())
    {
        return;
    }
    for (const int k_Id : k_Live.m_All.Minus(place.m_Permits))
    {
        if (BorrowAborted())
        {
            return;
        }
        Charge(1);
        if (BorrowAborted())
        {
            return;
        }
        const bool k_Certain = k_Live.m_Certain.Contains(k_Id);
        if (!Conflicting(place, write, k_Id))
        {
            continue;
        }
        const auto k_Own = site ? m_Identities.find(site) : m_Identities.end();
        if (k_Own != m_Identities.end() && std::any_of(k_Own->second.begin(), k_Own->second.end(),
                                                       [&](const auto& entry)
                                                       {
                                                           return entry.second == k_Id;
                                                       }))
        {
            LostLoopOrigin(span, m_Loans.at(static_cast<size_t>(k_Id)).m_Span, false, site);
            return;
        }
        Conflict(state, k_Id, k_Certain && place.m_Certain, write, span, site, destination);
        return;
    }
}

auto BorrowChecker::DeferredReceiver(const State& state, int id, const Loan& loan) const -> const Expr*
{
    if (!m_ReceiverViews || loan.m_Anchor || loan.m_HandleRead)
    {
        return nullptr;
    }
    for (const auto& action : state.Deferred())
    {
        if (!action.m_Site || action.m_Site->m_Kind != Stmt::Kind::Defer || !action.m_Site->m_Expr)
        {
            continue;
        }
        const auto& call = *action.m_Site->m_Expr;
        if (call.m_Kind != Expr::Kind::Call || call.m_DynSlot != -1 || call.m_Args.empty())
        {
            continue;
        }
        const auto* receiver = call.m_Args[0].Get();
        const auto k_BySite = m_Identities.find(receiver);
        if (k_BySite == m_Identities.end())
        {
            continue;
        }
        const auto k_Found = k_BySite->second.find({loan.m_Path, loan.m_Mut});
        if (k_Found != k_BySite->second.end() && k_Found->second == id)
        {
            const auto* method = m_ReceiverViews->Callee(call).second;
            if (method && method->m_Receiver)
            {
                return receiver;
            }
        }
    }
    return nullptr;
}

void BorrowChecker::ReceiverContract(Diagnostic& diagnostic, DiagnosticFacts& facts, const Expr* site) const
{
    if (!site || !m_CurrentCall || !m_ReceiverViews || m_CurrentCall->m_DynSlot != -1 ||
        m_CurrentCall->m_Args.empty() || !m_CurrentCall->m_Args.front())
    {
        return;
    }
    const Expr* front = m_CurrentCall->m_Args.front().Get();
    if (site != front && (front->m_Args.empty() || site != front->m_Args.front().Get()))
    {
        return;
    }
    const auto k_Rv = ResolveCallReceiverView(m_Program, m_ReceiverViews, m_CurrentUnit, *m_CurrentCall);
    const Function* method = k_Rv.m_Callee;
    const size_t k_Unit = k_Rv.m_CalleeUnit;
    if (!method || !method->m_Receiver || k_Rv.m_SamePackage || k_Unit >= m_Program.m_Units.size() ||
        method->m_Parameters.empty() || method->m_ExportedReceiverView.m_Active ||
        !method->m_Parameters.front().m_Type.Reference())
    {
        return;
    }
    const auto* declaration = m_Program.m_Units[k_Unit]->m_Source;
    const auto k_Span = method->m_Parameters.front().m_Span;
    const bool k_IsMut = method->m_Parameters.front().m_Type.m_Form == Type::Form::MutableReference;
    const bool k_HasDeclLoc =
        declaration && k_Span.m_Start < k_Span.m_End && k_Span.m_End <= declaration->m_Text.size();
    if (k_HasDeclLoc)
    {
        const std::string k_ContractMsg = k_IsMut ? "this method requires exclusive access to the whole receiver"
                                                  : "this method borrows the whole receiver";
        facts.m_Origin.push_back({"contract", declaration->Locate(k_Span), k_ContractMsg});
        diagnostic.m_Related.emplace_back(declaration->Locate(k_Span), k_ContractMsg);
    }
    if (method->m_InferredReceiverView.m_Active && !method->m_InferredReceiverView.m_Entries.empty())
    {
        const std::string k_Suggested = FormatReceiverView(m_Program, *method, method->m_InferredReceiverView);
        if (!k_Suggested.empty())
        {
            std::string fixit = "receiver view inference is package-scoped; write `" + k_Suggested +
                                "` on `self` of `" + method->m_Name +
                                "` to export its field-scoped borrow across packages";
            facts.m_Notes.push_back(fixit);
            diagnostic.m_Related.emplace_back(
                k_HasDeclLoc ? declaration->Locate(k_Span) : m_Source.Locate(site->m_Span), std::move(fixit));
        }
    }
}

void BorrowChecker::Conflict(const State& state, int id, bool certain, bool write, Span span, const Expr* site,
                             const Expr* destination)
{
    const auto& loan = m_Loans.at(static_cast<size_t>(id));
    const auto [k_Line, k_Column] = m_Source.Position(loan.m_Span.m_Start);
    const std::string k_Kind = loan.m_Mut ? "exclusive" : "shared";
    const std::string k_At = std::to_string(k_Line) + ":" + std::to_string(k_Column);
    const auto k_Rule = !certain     ? DiagnosticRules::k_PossibleConflict
                        : loan.m_Mut ? DiagnosticRules::k_LiveExclusive
                                     : DiagnosticRules::k_LiveShared;
    auto diagnostic =
        DiagnosticRules::Error(m_Source, k_Rule, span,
                               certain ? "access conflicts with " + k_Kind + " loan at " + k_At
                                       : "access may conflict: " + k_Kind + " loan live on a path through " + k_At,
                               write ? "exclusive-access" : "shared-access",
                               certain ? "Finish using the borrowed value before this access."
                                       : "End the loan on every incoming path or keep the access in a "
                                         "separate branch.");
    if (!diagnostic.m_Facts.has_value())
    {
        FailBorrow(m_Source, std::move(diagnostic));
        return;
    }
    auto& facts = *diagnostic.m_Facts;
    const auto k_Related = [&](const char* role, Span atSpan, std::string message)
    {
        diagnostic.m_Related.emplace_back(m_Source.Locate(atSpan), std::move(message));
        const auto& [k_Location, k_Text] = diagnostic.m_Related.back();
        facts.m_Origin.push_back({role, k_Location, k_Text});
    };
    // A destination supplies display information only. Passing it as the borrow
    // site would also change the loop-carried alias test.
    facts.m_Place = DiagnosticPlace(destination ? destination : site, span);
    std::string loanNote = k_Kind + " loan taken here";
    if (const auto* receiver = DeferredReceiver(state, id, loan))
    {
        if (!loan.m_Mut && receiver->m_Type.m_Form == Type::Form::MutableReference)
        {
            loanNote = "defer captures an `&mut` receiver here. The method only reads this "
                       "field, so its shared loan lasts until the block exits";
        }
        else
        {
            loanNote = "defer holds this " + k_Kind + " receiver loan until the block exits";
        }
    }
    k_Related("loan", loan.m_Span, std::move(loanNote));
    ReceiverContract(diagnostic, facts, site);
    if (m_DropUseNote)
    {
        k_Related("drop", span,
                  "the value holding this loan runs a destructor where its scope "
                  "ends or it is "
                  "overwritten, which may "
                  "use the loan; end the other borrow first, or move the value out "
                  "before");
    }
    for (const auto& head : m_ForHeads)
    {
        if (loan.m_Span.m_Start >= head.m_Start && loan.m_Span.m_Start < head.m_End)
        {
            // L1 slice 2: name the live borrow the loop holds and the way out.
            k_Related("loop", head,
                      "the `for` loop borrows this until the loop ends; change the "
                      "sequence "
                      "after the loop, or loop over indices (`for (i in 0..xs.len())`)");
            break;
        }
    }
    if (auto note = IteratorNote(loan.m_Span))
    {
        k_Related("iterator", loan.m_Span, std::move(*note));
    }
    const DefaultUnionOrigin* unionInfo = nullptr;
    bool nonUnionHolder = false;
    const auto k_InspectHolder = [&](const Reference& ref)
    {
        if (!ref.m_Permits.Contains(id))
        {
            return;
        }
        if (const auto k_UnionIt = m_DefaultUnionLoans.find(ref.m_Loan); k_UnionIt != m_DefaultUnionLoans.end())
        {
            if (!unionInfo)
            {
                unionInfo = &k_UnionIt->second;
            }
        }
        else
        {
            nonUnionHolder = true;
        }
    };
    for (const int k_HolderId : state.Borrowers())
    {
        const auto* local = state.Local(k_HolderId);
        if (!local || local->m_Status == Local::Status::Moved)
        {
            continue;
        }
        for (const auto& ref : local->m_Value.m_References.Check())
        {
            k_InspectHolder(ref);
        }
    }
    for (const auto& action : state.Deferred())
    {
        for (const auto& value : action.m_Arguments)
        {
            for (const auto& ref : value.m_References.Check())
            {
                k_InspectHolder(ref);
            }
        }
    }
    for (const auto& held : state.Held())
    {
        if (!held.m_Value)
        {
            k_InspectHolder(held.m_Reference);
            continue;
        }
        for (const auto& ref : held.m_Value->m_References.Check())
        {
            k_InspectHolder(ref);
        }
    }
    if (unionInfo && !nonUnionHolder && unionInfo->m_BorrowedParams.size() >= 2)
    {
        const auto& info = *unionInfo;
        std::string allInputs;
        std::string narrowTargets;
        for (size_t i = 0; i < info.m_BorrowedParams.size(); ++i)
        {
            if (i > 0)
            {
                allInputs += i + 1 == info.m_BorrowedParams.size() ? " and " : ", ";
            }
            allInputs += "'" + info.m_BorrowedParams[i] + "'";
            if (!info.m_ConflictingParam.empty() && info.m_BorrowedParams[i] != info.m_ConflictingParam)
            {
                if (!narrowTargets.empty())
                {
                    narrowTargets += ", ";
                }
                narrowTargets += info.m_BorrowedParams[i];
            }
        }
        std::string note = "result may borrow " + allInputs + " (default: every borrowed input); ";
        if (!narrowTargets.empty())
        {
            note += "write `from " + narrowTargets + "` on `" + info.m_CalleeName + "` to narrow";
        }
        else
        {
            note += "write a `from` clause on `" + info.m_CalleeName + "` to narrow";
        }
        facts.m_Notes.push_back(std::move(note));
        if (info.m_CalleeUnit < m_Program.m_Units.size() && m_Program.m_Units[info.m_CalleeUnit]->m_Source)
        {
            const auto* calleeSrc = m_Program.m_Units[info.m_CalleeUnit]->m_Source;
            if (info.m_CalleeSpan.m_Start < info.m_CalleeSpan.m_End &&
                info.m_CalleeSpan.m_End <= calleeSrc->m_Text.size())
            {
                facts.m_Origin.push_back({"contract", calleeSrc->Locate(info.m_CalleeSpan),
                                          "this function defaults to borrowing every borrowed input"});
            }
        }
    }
    if (write && !loan.m_Mut &&
        m_Function.m_WrittenReceiverMode == Function::WrittenReceiverMode::Shared &&
        m_Function.m_Receiver && !m_Function.m_Parameters.empty() && !m_Function.m_DefaultBodyTemplate)
    {
        if (const auto k_Self = m_ParameterRoots.find(loan.m_Path.m_Root);
            k_Self != m_ParameterRoots.end() && k_Self->second == 0)
        {
            facts.m_Notes.push_back(
                "This method borrows `self` as a shared reference (`&Self`); declare it with `mut fn` "
                "if exclusive access is compatible with its contract.");
        }
    }
    FailBorrow(m_Source, std::move(diagnostic));
}

[[nodiscard]]
auto BorrowChecker::IteratorNote(Span span) const -> std::optional<std::string>
{
    const std::string_view k_Text = m_Source.m_Text;
    if (span.m_End > k_Text.size() || span.m_Start >= span.m_End)
    {
        return std::nullopt;
    }
    const std::string_view k_Loaned = k_Text.substr(span.m_Start, span.m_End - span.m_Start);
    const std::string_view k_After = k_Text.substr(span.m_End);
    std::string_view receiver;
    std::string_view method;
    for (const std::string_view k_M : {"iter_mut", "iter"})
    {
        const std::string k_Call = '.' + std::string(k_M) + "()";
        if (k_After.starts_with(k_Call.substr(0, k_Call.size() - 1)))
        {
            receiver = k_Loaned;
            method = k_M;
            break;
        }
        if (k_Loaned.ends_with(k_Call))
        {
            receiver = k_Loaned.substr(0, k_Loaned.size() - k_Call.size());
            method = k_M;
            break;
        }
    }
    if (method.empty() || receiver.empty() || receiver.find_first_of("\n;{}") != std::string_view::npos)
    {
        return std::nullopt;
    }
    std::string note = "the iterator from `";
    note += receiver;
    note += '.';
    note += method;
    note += "()` borrows `";
    note += receiver;
    note += "` until its last use; finish iterating before changing `";
    note += receiver;
    note += "`, or collect the changes first and apply them after (`retain` / "
            "indices)";
    return note;
}

auto BorrowChecker::Borrow(const Expr& point, const Access& place, bool mut, State& state, bool check) -> Reference
{
    if (BorrowAborted())
    {
        return {0, {}};
    }
    if (mut && !place.m_Mut)
    {
        if (m_Function.m_WrittenReceiverMode == Function::WrittenReceiverMode::Shared &&
            m_Function.m_Receiver && !m_Function.m_Parameters.empty() && !m_Function.m_DefaultBodyTemplate)
        {
            if (const auto k_Self = m_ParameterRoots.find(place.m_Path.m_Root);
                k_Self != m_ParameterRoots.end() && k_Self->second == 0)
            {
                FailBorrowRule(m_Source, DiagnosticRules::k_SharedSource, point.m_Span,
                               "exclusive access cannot be obtained from a shared `self` receiver",
                               "exclusive-access",
                               "Declare this method with `mut fn` if exclusive access to `self` is compatible "
                               "with its contract, or take a shared reference for a read-only access.",
                               DiagnosticPlace(&point, point.m_Span),
                               {{"expression", point.m_Span, "this access needs an exclusive loan on `self`"},
                                {"contract", m_Function.m_Span,
                                 "`fn` borrows `self` as a shared reference (`&Self`) here"}});
                return {0, {}};
            }
        }
        FailBorrowRule(m_Source, DiagnosticRules::k_SharedSource, point.m_Span,
                       "exclusive access cannot be obtained from a shared loan", "exclusive-access",
                       "Take a shared reference for a read-only access.", DiagnosticPlace(&point, point.m_Span),
                       {{"expression", point.m_Span, "this access needs an exclusive loan"}});
        return {0, {}};
    }
    auto& byPath = m_Identities[&point];
    auto key = std::pair{place.m_Path, mut};
    const auto k_Found = byPath.find(key);
    const int k_Id = k_Found == byPath.end() ? NextLoan(point.m_Span) : k_Found->second;
    if (BorrowAborted())
    {
        return {0, {}};
    }
    if (place.m_Permits.Contains(k_Id))
    {
        // A plain shared &*r at this same site and path only reads. Reusing its
        // shared id adds no permission (it is already in r's permits). Keep the
        // normal access check, ancestor permits and liveness below. Exclusive
        // loans and referents carrying other borrows still need distinct origins.
        const bool k_SharedReborrow = !mut && point.m_Kind == Expr::Kind::Borrow &&
                                      point.m_Args[0]->m_Kind == Expr::Kind::Dereference &&
                                      point.m_Args[0]->m_Args[0]->m_Type.m_Form == Type::Form::SharedReference &&
                                      !point.m_Args[0]->m_Type.ContainsBorrow();
        if (!k_SharedReborrow)
        {
            LostLoopOrigin(point.m_Span, point.m_Span, false, &point);
            return {0, {}};
        }
    }
    if (check)
    {
        CheckAccess(place, mut, state, point.m_Span, &point);
        if (BorrowAborted())
        {
            return {0, {}};
        }
    }
    if (k_Found == byPath.end())
    {
        // The sparse addressed check can stop the oracle pass. Publish an id only
        // after its loan exists, since the checking pass reuses this table.
        AddLoan({place.m_Path, mut, point.m_Span, place.m_HandleRead});
        if (BorrowAborted())
        {
            return {0, {}};
        }
        byPath[std::move(key)] = k_Id;
        if (m_OracleLoans != SIZE_MAX)
        {
            m_OracleIndexed.resize(m_Loans.size() - m_OracleLoans, true);
        }
    }
    else if (const auto k_At = static_cast<size_t>(k_Id) - m_OracleLoans;
             static_cast<size_t>(k_Id) >= m_OracleLoans && !m_OracleIndexed[k_At])
    {
        // D410: an oracle-pass loan enters the place index when the sparse pass
        // first takes it, as without the oracle (the index is an access() skip
        // filter: units).
        m_OracleIndexed[k_At] = true;
        m_PlaceIndex.AddLoan(place.m_Path.m_Root, place.m_Path.m_Fields, mut);
    }
    // sp6g2 child-loan edges (C side): direct parents only (the loans of the
    // references dereferenced), so a chain's edges are n; the query closes them
    // by BFS. Recorded in every sparse-body pass (the oracle-first dense pass
    // too: extra edges only widen C's candidates, which the exact permits check
    // filters), one unit per parent.
    for (const int k_Parent : m_BodyEngine == Agni::Borrow::Engine::Sparse ? place.m_Parents : IdSet())
    {
        if (BorrowAborted())
        {
            return {0, {}};
        }
        Charge(1);
        if (BorrowAborted())
        {
            return {0, {}};
        }
        if (k_Parent != k_Id && m_Policy.m_Fault != Agni::Borrow::Fault::Edges &&
            m_ChildEdges
                .insert((static_cast<uint64_t>(static_cast<uint32_t>(k_Parent)) << 32u) | static_cast<uint32_t>(k_Id))
                .second)
        {
            m_LoanChildren[k_Parent].push_back(k_Id);
        }
    }
    Reference result{k_Id, place.m_Permits};
    result.m_Permits.Insert(k_Id);
    if (m_BodyEngine == Agni::Borrow::Engine::Sparse && SparseCrosscheck())
    {
        CheckPermitsClosure(result);
    }
    return result;
}

void BorrowChecker::CheckPermitsClosure(const Reference& reference)
{
    const MeterPause k_Pause;
    for (const int k_Permit : reference.m_Permits)
    {
        if (k_Permit == reference.m_Loan)
        {
            continue;
        }
        std::vector<int> stack{k_Permit};
        std::unordered_set<int> seen{k_Permit};
        bool found = false;
        while (!stack.empty() && !found)
        {
            const int k_Loan = stack.back();
            stack.pop_back();
            const auto k_Children = m_LoanChildren.find(k_Loan);
            if (k_Children == m_LoanChildren.end())
            {
                continue;
            }
            for (const int k_Child : k_Children->second)
            {
                found = found || k_Child == reference.m_Loan;
                if (seen.insert(k_Child).second)
                {
                    stack.push_back(k_Child);
                }
            }
        }
        if (!found)
        {
            FailBorrow(m_Source, "E9000",
                       "internal error: a reference permits a loan that is not "
                       "its own or an ancestor of it (I7 permits)",
                       m_Function.m_Span);
            return;
        }
    }
}

} // namespace Agni::BorrowInternal
