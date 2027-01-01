#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/Engine.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/Places.hpp"
#include "borrow/ReceiverViews.hpp"
#include "borrow/Work.hpp"
#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"

namespace Agni::BorrowInternal
{

auto OptionalMatchArmPossible(const Expr& e, const MatchArm& arm, const Value& value) -> bool
{
    if (e.m_Args[0]->m_Type.Reference())
    {
        return true;
    }
    if (!arm.m_Wildcard)
    {
        return value.Present() && !(arm.m_Guard && arm.m_Guard->m_Constant && !*arm.m_Guard->m_Constant);
    }
    if (value.m_Absences.Contains(0))
    {
        return true;
    }
    if (!value.Present())
    {
        return false;
    }
    // A guarded or field-tested present arm does not exhaust present values,
    // so a later wildcard arm remains reachable.
    bool hasGuardedPresent = false;
    for (const auto& candidate : e.m_Arms)
    {
        if (candidate.Get() == &arm)
        {
            break;
        }
        if (candidate->m_Wildcard)
        {
            continue;
        }
        if (candidate->m_FieldTests.empty() &&
            (!candidate->m_Guard || (candidate->m_Guard->m_Constant && *candidate->m_Guard->m_Constant)))
        {
            return false;
        }
        if (candidate->m_Guard || !candidate->m_FieldTests.empty())
        {
            hasGuardedPresent = true;
        }
    }
    return hasGuardedPresent;
}

auto BorrowChecker::MatchArmPossible(const Expr& e, const MatchArm& arm, const Value& value,
                                     bool hasStructPattern) const -> bool
{
    const Type& scrutType = e.m_Args[0]->m_Type.Reference() ? *e.m_Args[0]->m_Type.m_Element : e.m_Args[0]->m_Type;
    if (scrutType.m_Form == Type::Form::Optional)
    {
        return OptionalMatchArmPossible(e, arm, value);
    }
    if (arm.m_IsStructPattern || hasStructPattern)
    {
        return true;
    }
    auto tags = TagsAt(value, {});
    if (!tags)
    {
        return true;
    }
    if (!arm.m_Wildcard)
    {
        return tags->Contains(arm.m_VariantIndex);
    }
    // Linear in arms + tags (enums have no variant cap, so no arms x tags scan).
    std::unordered_set<size_t> named;
    for (const auto& candidate : e.m_Arms)
    {
        if (!candidate->m_Wildcard && !candidate->m_Guard && candidate->m_FieldTests.empty())
        {
            named.insert(candidate->m_VariantIndex);
        }
    }
    return std::any_of(tags->begin(), tags->end(),
                       [&](size_t variant)
                       {
                           return !named.contains(variant);
                       });
}

void BorrowChecker::Discharge(const Value& scrutinee, State& state, Span span)
{
    const LoanSet k_ScrutineeRefs = scrutinee.m_References.Def();
    for (const auto& reference : k_ScrutineeRefs)
    {
        const auto& path = m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Path;
        if (!LocalFind(state, path))
        {
            continue; // a reference parameter's referent: the caller keeps its
                      // obligation
        }
        if (k_ScrutineeRefs.Size() != 1 || ObligationPrefix(path.m_Fields) != path.m_Fields)
        {
            LostResult(span, "match-result");
            return;
        }
        auto& pending = LocalAt(state, path)->m_PendingResults;
        ExpandToward(pending, path.m_Fields, true);
        pending.EraseIf(
            [&](const Projection& at)
            {
                return at == path.m_Fields;
            });
    }
}

auto BorrowChecker::BorrowedReferent(const Expr& e, const Value& scrutinee, const State& state) const
    -> std::optional<Path>
{
    if (!e.m_Args[0]->m_Type.Reference() || scrutinee.m_References.Def().Size() != 1)
    {
        return {};
    }
    const auto& path = m_Loans.at(static_cast<size_t>(scrutinee.m_References.Def().begin()->m_Loan)).m_Path;
    const auto* local = LocalFind(state, path);
    if (!local || local->m_PendingResults.Empty() || ObligationPrefix(path.m_Fields) != path.m_Fields)
    {
        return {};
    }
    return path;
}

void BorrowChecker::Narrow(const Expr& e, const MatchArm& arm, const Path& path, State& state) const
{
    const Type& scrutType = e.m_Args[0]->m_Type.Reference() ? *e.m_Args[0]->m_Type.m_Element : e.m_Args[0]->m_Type;
    if (scrutType.m_Form == Type::Form::Optional || arm.m_IsStructPattern ||
        std::any_of(e.m_Arms.begin(), e.m_Arms.end(),
                    [](const auto& a)
                    {
                        return a->m_IsStructPattern;
                    }))
    {
        return;
    }
    std::unordered_set<size_t> named; // the catch-all holds none of these
    for (const auto& candidate : e.m_Arms)
    {
        if (arm.m_Wildcard && !candidate->m_Wildcard && !candidate->m_Guard && candidate->m_FieldTests.empty())
        {
            named.insert(candidate->m_VariantIndex);
        }
    }
    const size_t k_Depth = path.m_Fields.size();
    auto& pending = LocalAt(state, path)->m_PendingResults;
    ExpandToward(pending, path.m_Fields, true);
    pending.EraseIf(
        [&](const Projection& at)
        {
            if (at.size() <= k_Depth || !Within(at, path.m_Fields))
            {
                return false;
            }
            return arm.m_Wildcard ? named.contains(at[k_Depth]) : at[k_Depth] != arm.m_VariantIndex;
        });
}

auto BorrowChecker::FreshTask(const Type& type, const Expr& init) const -> bool
{
    if (!m_ReceiverViews || m_ReceiverViews->TaskEffect(init) != TaskEffect::Create ||
        !m_GenericResults.MayStoreResult(type) || type.ContainsLinear() || !m_Program.IsLangItem(LangItem::Task, type))
    {
        return false;
    }
    for (const auto& field : m_Program.m_Structures->at(type.m_Name)->m_Fields)
    {
        if (m_GenericResults.MayStoreResult(field.m_Type) &&
            (field.m_Name != "output" || field.m_Type.m_Form != Type::Form::Optional))
        {
            return false;
        }
    }
    return true;
}

void BorrowChecker::Reinstate(const Path& path, const Type& referent, State& state)
{
    // CX-688 anchors a raw reborrow to its pointer for loan conflicts.
    // Its pointee is separate storage. A callee can change that storage
    // without putting a result in the pointer or its enclosing local.
    if (!LocalFind(state, path) || std::ranges::any_of(path.m_Fields, PointeeField))
    {
        return;
    }
    auto* local = LocalAt(state, path);
    local->m_TaskExecutor = Local::k_UnknownExecutor;
    auto prefix = ObligationPrefix(path.m_Fields);
    const Type* type = &referent;
    if (prefix.size() != path.m_Fields.size())
    {
        // Result summaries use type addresses as identities. A flow-state local
        // can be copied or retired at a loop join. Keep one type per binding for
        // the whole body, including when the projection widens to its root.
        const auto& rootType = m_WidenedTypes.try_emplace(path.m_Root.Symbol(), local->m_Type).first->second;
        type = TypeAt(rootType, prefix, 0);
        if (!type)
        {
            prefix.clear();
            type = &rootType;
        }
    }
    const auto k_Fresh = Unknown(*type);
    Embed(local->m_Value, prefix, k_Fresh);
    RefreshPresence(local->m_Value, local->m_Type);
    NoteHolder(local->m_Value.m_References, path.m_Root.Symbol(),
               Agni::Borrow::NoteSite::Reinstate); // a narrower region
    ReplaceResults(local->m_PendingResults, prefix, k_Fresh.m_Results);
    if (!local->m_PendingResults.Empty())
    {
        state.AddPending(path.m_Root.Symbol());
    }
}

auto BorrowChecker::WholeParameter(const Path& path, const Type& type) const -> std::optional<size_t>
{
    const auto k_Found = m_ParameterRoots.find(path.m_Root);
    if (k_Found != m_ParameterRoots.end() && (path.m_Fields.empty() || ReturnedOrigin(path.m_Fields.front())))
    {
        const Type* input = &m_Function.m_Parameters[k_Found->second].m_Type;
        while (input->m_Form == Type::Form::Optional)
        {
            input = input->m_Element.get();
        }
        if (input->Reference())
        {
            return *input->m_Element == type ? std::optional<size_t>{k_Found->second} : std::optional<size_t>{};
        }
        std::vector<std::pair<Projection, Type::Form>> paths;
        BorrowPaths(*input, {}, paths);
        for (const auto& [k_At, k_Kind] : paths)
        {
            // A `ref T` path (DF.3a) has no referent type: it never names `type`.
            const auto& carried = ReferenceType(*input, k_At);
            if (k_Kind == Type::Form::MutableReference && carried.m_Element && *carried.m_Element == type)
            {
                return k_Found->second;
            }
        }
    }
    return {};
}

void BorrowChecker::PathMove(Span span, Span moved, const std::string& message, bool field, bool overwrite) const
{
    auto diagnostic =
        DiagnosticRules::Error(m_Source, field ? DiagnosticRules::k_PathFieldMove : DiagnosticRules::k_PathMove, span,
                               message, overwrite ? "write-field" : "use",
                               overwrite ? "Reinitialize the whole moved field before writing one of its "
                                           "parts."
                                         : "The value must be available on every incoming path. Return from "
                                           "the "
                                           "branch that moves it or move it once after the branches join.");
    if (span.m_Start < span.m_End && span.m_End <= m_Source.m_Text.size())
    {
        const auto k_Place = std::string_view(m_Source.m_Text).substr(span.m_Start, span.m_End - span.m_Start);
        auto part = k_Place;
        while (ValidIdentifier(part.substr(0, part.find('.'))))
        {
            const auto k_Dot = part.find('.');
            if (k_Dot == std::string_view::npos)
            {
                if (diagnostic.m_Facts.has_value())
                {
                    diagnostic.m_Facts->m_Place = k_Place;
                }
                break;
            }
            part.remove_prefix(k_Dot + 1);
        }
    }
    if (moved.m_End > 0)
    {
        const auto& [k_At, k_Note] =
            diagnostic.m_Related.emplace_back(m_Source.Locate(moved), field ? "field moved here" : "moved here");
        if (diagnostic.m_Facts.has_value())
        {
            diagnostic.m_Facts->m_Origin.push_back({"move", k_At, k_Note});
        }
    }
    FailBorrow(m_Source, std::move(diagnostic));
}

void BorrowChecker::FailLocalMoved(const Local& local, const std::string& message, Span span) const
{
    if (local.m_Status != Local::Status::Moved)
    {
        PathMove(span, local.m_MoveSite.m_Span, message, false);
        return;
    }
    Diagnostic diagnostic{"E0201", message, span, m_Source.Locate(span)};
    if (local.m_MoveSite.m_Span.m_End > 0)
    {
        diagnostic.m_Related.push_back(
            {m_Source.Locate(local.m_MoveSite.m_Span),
             local.m_MoveSite.m_InferredCapture ? "moved here (inferred move capture)" : "moved here"});
    }
    FailBorrow(m_Source, std::move(diagnostic));
}

void BorrowChecker::RequireReady(const Local& local, Span span)
{
    if (local.m_Status != Local::Status::Ready)
    {
        FailLocalMoved(local, "noncopyable value was moved on an incoming control-flow path", span);
        return;
    }
    const Type* type = &local.m_Type;
    while (type->m_Form == Type::Form::Optional)
    {
        type = type->m_Element.get();
    }
    if (type->Reference() && local.m_Value.m_Terminal && local.m_Value.m_References.Empty())
    {
        FailBorrowRule(m_Source, DiagnosticRules::k_ReferenceLiveness, span,
                       "reference liveness could not be established", "use-reference",
                       "Borrow the source again at the point of use.", DiagnosticPlace(nullptr, span),
                       {{"expression", span, "this use has no known live loan"}});
    }
}

void BorrowChecker::Retain(State& state, const Value& value)
{
    const SiteScope k_SiteScope(Site::Version);
    if (m_Engine == Agni::Borrow::Engine::Sparse)
    {
        if (value.m_References.Empty())
        {
            return;
        }
        Charge(1);
        Value kept;
        kept.m_References = value.m_References;
        kept.m_Absences = value.m_Absences;
        kept.m_Tags = value.m_Tags;
        kept.m_Terminal = value.m_Terminal;
        NoteHolder(kept.m_References, RefRegions::k_Held, Agni::Borrow::NoteSite::Retain);
        state.Hold({Reference{}, true, std::move(kept)});
        return;
    }
    const LoanSet k_ValueRefs = value.m_References.Def();
    Charge(k_ValueRefs.Size());
    for (const auto& reference : k_ValueRefs)
    {
        state.Hold({reference, CertainReference(value, reference)});
    }
}

} // namespace Agni::BorrowInternal
