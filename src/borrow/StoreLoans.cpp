#include <algorithm>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include "borrow/Engine.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/Places.hpp"
#include "DiagnosticRules.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni::BorrowInternal
{

auto BorrowChecker::RecordedCarried(const Root& root, const Projection& fields) const
    -> std::optional<std::vector<Reference>>
{
    for (const auto& [k_Key, k_References] : m_DerefCarried)
    {
        if (k_Key.m_Root != root || !Within(fields, k_Key.m_Fields))
        {
            continue;
        }
        const Projection k_Below(fields.begin() + static_cast<std::ptrdiff_t>(k_Key.m_Fields.size()), fields.end());
        std::vector<Reference> result;
        for (const auto& reference : k_References)
        {
            if (Within(reference.m_At, k_Below))
            {
                auto inner = reference;
                inner.m_At.erase(inner.m_At.begin(), inner.m_At.begin() + static_cast<std::ptrdiff_t>(k_Below.size()));
                result.push_back(std::move(inner));
            }
        }
        return result;
    }
    return std::nullopt;
}

auto BorrowChecker::CarriedReferences(const State& state, const Path& path, const Projection& extra,
                                      const Type& type) const -> std::optional<std::vector<Reference>>
{
    Projection fields = path.m_Fields;
    fields.insert(fields.end(), extra.begin(), extra.end());
    const auto k_Special = [](size_t field)
    {
        return field == k_CarriedLoans || field == k_OwnerDeref || ReturnedOrigin(field);
    };
    std::vector<Reference> result;
    if (auto recorded = RecordedCarried(path.m_Root, fields))
    {
        return recorded;
    }
    if (!fields.empty() && fields[0] == k_CarriedLoans && path.m_Root.IsParameter() &&
        std::none_of(fields.begin() + 1, fields.end(), k_Special))
    {
        // DF.3b slice 5 (D767): inside a `&R` parameter's referent, below a
        // reference field (`(*$env).f` of `f: &F`): that field's referent's loans
        // (second level).
        const auto k_Found = m_CarriedNested.find(path.m_Root.Symbol());
        if (k_Found == m_CarriedNested.end())
        {
            return std::nullopt;
        }
        const Projection k_Rest(fields.begin() + 1, fields.end());
        bool matched = false;
        for (const auto& [k_First, k_Reference] : k_Found->second)
        {
            if (!Within(k_Rest, k_First))
            {
                continue;
            }
            matched = true;
            const Projection k_Below(k_Rest.begin() + static_cast<std::ptrdiff_t>(k_First.size()), k_Rest.end());
            if (Within(k_Reference.m_At, k_Below))
            {
                auto inner = k_Reference;
                inner.m_At.erase(inner.m_At.begin(), inner.m_At.begin() + static_cast<std::ptrdiff_t>(k_Below.size()));
                result.push_back(std::move(inner));
            }
        }
        if (!matched)
        {
            return std::nullopt;
        }
        return result;
    }
    if (std::any_of(fields.begin(), fields.end(), k_Special))
    {
        return std::nullopt;
    }
    if (std::any_of(fields.begin(), fields.end(), FreshField))
    {
        return std::nullopt; // D1031: no recorded dereference reached it
    }
    if (const auto* local = LocalFind(state, path))
    {
        for (const auto& reference : ProjectValue(local->m_Value, fields, type).m_References.Def())
        {
            result.push_back(reference);
        }
        return result;
    }
    if (!path.m_Root.IsParameter())
    {
        return std::nullopt;
    }
    const auto k_Found = m_CarriedParameters.find(path.m_Root.Symbol());
    if (k_Found == m_CarriedParameters.end())
    {
        return std::nullopt;
    }
    for (auto reference : k_Found->second)
    {
        if (Within(reference.m_At, fields))
        {
            reference.m_At.erase(reference.m_At.begin(),
                                 reference.m_At.begin() + static_cast<std::ptrdiff_t>(fields.size()));
            result.push_back(std::move(reference));
        }
    }
    return result;
}

void BorrowChecker::SameLoanStore(const Expr& place, const std::vector<Access>& targets, const Value& value,
                                  const State& state, Span span) const
{
    if (!m_RegionChecks || !place.m_Type.ContainsBorrow())
    {
        return;
    }
    // The field path below the innermost reference to borrow-carrying storage.
    Projection extra;
    bool through = false;
    bool indexed = false;
    for (const Expr* at = &place;
         at->m_Kind == Expr::Kind::Member || at->m_Kind == Expr::Kind::Index || at->m_Kind == Expr::Kind::Dereference;
         at = at->m_Args[0].Get())
    {
        if (at->m_Kind == Expr::Kind::Member)
        {
            extra.insert(extra.begin(), at->m_FieldIndices[0]);
        }
        else if (at->m_Kind == Expr::Kind::Index)
        {
            indexed = true;
        }
        const auto& base = at->m_Args[0]->m_Type;
        if (base.Reference() && base.m_Element->ContainsBorrow())
        {
            through = true;
            break;
        }
    }
    if (!through)
    {
        return;
    }
    constexpr const char* k_Rule = "a borrow stored through a reference may carry only the loans that field "
                                   "already "
                                   "holds (same-loan store: `self.v = self.v.slice(i, j)`; move an "
                                   "exclusive view out "
                                   "first)";
    if (indexed)
    {
        FailBorrowRule(m_Source, DiagnosticRules::k_BorrowIndexedStore, span, k_Rule, "store-through-reference",
                       "Update the owning collection directly instead of retaining a "
                       "new borrow through an index.");
        return;
    }
    const LoanSet k_Stored = value.m_References.Check();
    for (const auto& target : targets)
    {
        // The reference the place was reached through: the permit whose loan path
        // the target extends by exactly `extra`.
        if (target.m_Path.m_Fields.size() < extra.size())
        {
            FailBorrowRule(m_Source, DiagnosticRules::k_BorrowSameLoanStore, span, k_Rule, "store-through-reference",
                           "Keep the original borrow in this field or update "
                           "the owner directly.");
            return;
        }
        const Projection k_Base(target.m_Path.m_Fields.begin(),
                                target.m_Path.m_Fields.end() - static_cast<std::ptrdiff_t>(extra.size()));
        std::optional<std::vector<Reference>> carried;
        std::optional<Span> destinationLoan;
        for (const int k_Id : target.m_Permits)
        {
            const auto& loan = m_Loans.at(static_cast<size_t>(k_Id));
            if (loan.m_Path.m_Root != target.m_Path.m_Root || loan.m_Path.m_Fields != k_Base)
            {
                continue;
            }
            destinationLoan = loan.m_Span;
            if (const auto k_Found = m_BorrowedCarried.find(k_Id); k_Found != m_BorrowedCarried.end())
            {
                carried.emplace();
                for (auto inner : k_Found->second)
                {
                    if (Within(inner.m_At, extra))
                    {
                        inner.m_At.erase(inner.m_At.begin(),
                                         inner.m_At.begin() + static_cast<std::ptrdiff_t>(extra.size()));
                        carried->push_back(std::move(inner));
                    }
                }
            }
            else if (loan.m_Path.m_Root.IsParameter())
            {
                carried = CarriedReferences(state, loan.m_Path, extra, place.m_Type);
            }
            break;
        }
        // R4-5 (D1025): a container store's own by-value sources may go anywhere in
        // `*self`.
        const auto k_Parameter = DirectParameter(target.m_Path);
        const auto k_Relaxed = [&](const Reference& reference)
        {
            return k_Parameter && RelaxedStore(*k_Parameter, reference.m_Loan);
        };
        if (!carried && std::all_of(k_Stored.begin(), k_Stored.end(), k_Relaxed))
        {
            continue;
        }
        if (!carried)
        {
            if (destinationLoan)
            {
                FailBorrowRule(m_Source, DiagnosticRules::k_BorrowSameLoanStore, span, k_Rule,
                               "store-through-reference",
                               "Keep the original borrow in this field or update the owner "
                               "directly.",
                               {}, {{"loan", *destinationLoan, "the destination is borrowed here"}});
                return;
            }
            FailBorrowRule(m_Source, DiagnosticRules::k_BorrowSameLoanStore, span, k_Rule, "store-through-reference",
                           "Keep the original borrow in this field or update "
                           "the owner directly.");
            return;
        }
        for (const auto& reference : k_Stored)
        {
            const bool k_Held =
                k_Relaxed(reference) ||
                std::any_of(carried->begin(), carried->end(),
                            [&](const Reference& inner)
                            {
                                return inner.m_At == reference.m_At && (inner.m_Loan == reference.m_Loan ||
                                                                        ReturnedBelow(reference.m_Loan, inner.m_Loan));
                            });
            if (!k_Held)
            {
                FailBorrowRule(m_Source, DiagnosticRules::k_BorrowSameLoanStore, span, k_Rule,
                               "store-through-reference",
                               "Keep the original borrow in this field or update the owner "
                               "directly.",
                               {},
                               {{"loan", m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Span,
                                 "the borrowed value originates here"}});
                return;
            }
        }
    }
}

void BorrowChecker::SameLoanCallStore(const Expr& e, const Reference& target, const Type& referent,
                                      const LoanSet& stored, Span span, const State& state) const
{
    if (!m_RegionChecks || stored.Empty())
    {
        return;
    }
    constexpr const char* k_Rule = "a call that may store into `*dest` (a `&mut T` parameter) may store "
                                   "only the loans "
                                   "`*dest` already holds (same-loan store); pass a local's `&mut` (or "
                                   "assign it "
                                   "directly) to give it new loans";
    const auto& loan = m_Loans.at(static_cast<size_t>(target.m_Loan));
    std::optional<std::vector<Reference>> carried;
    if (const auto k_Found = m_BorrowedCarried.find(target.m_Loan); k_Found != m_BorrowedCarried.end())
    {
        carried = k_Found->second;
    }
    else if (loan.m_Path.m_Root.IsParameter())
    {
        carried = CarriedReferences(state, loan.m_Path, {}, referent);
    }
    if (!carried)
    {
        FailBorrowRule(m_Source, DiagnosticRules::k_BorrowSameLoanCall, e.m_Span, k_Rule, "pass-destination",
                       "Pass a mutable reference to a whole local when the call needs "
                       "to store a new borrow.",
                       {}, {{"loan", loan.m_Span, "the destination is borrowed here"}});
        return;
    }
    for (const auto& reference : stored)
    {
        const bool k_Held =
            std::any_of(carried->begin(), carried->end(),
                        [&](const Reference& inner)
                        {
                            return inner.m_At == reference.m_At &&
                                   (inner.m_Loan == reference.m_Loan || ReturnedBelow(reference.m_Loan, inner.m_Loan));
                        });
        if (!k_Held)
        {
            FailBorrowRule(m_Source, DiagnosticRules::k_BorrowSameLoanCall, span, k_Rule, "pass-destination",
                           "Pass a mutable reference to a whole local when the call "
                           "needs to store a new borrow.",
                           {},
                           {{"loan", m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Span,
                             "the borrowed value originates here"}});
            return;
        }
    }
}

void BorrowChecker::StoreIntoLocal(const Path& path, const LoanSet& stored, State& state)
{
    auto* local = LocalAt(state, path);
    for (auto reference : stored)
    {
        reference.m_At.insert(reference.m_At.begin(), path.m_Fields.begin(), path.m_Fields.end());
        local->m_Value.m_References.Add(reference);
    }
    for (auto& entry : m_BorrowedCarried)
    {
        const auto& loan = m_Loans.at(static_cast<size_t>(entry.first));
        if (loan.m_Path.m_Root != path.m_Root || !Within(path.m_Fields, loan.m_Path.m_Fields))
        {
            continue;
        }
        const size_t k_Prefix = loan.m_Path.m_Fields.size();
        for (auto reference : stored)
        {
            reference.m_At.insert(reference.m_At.begin(), path.m_Fields.begin() + static_cast<std::ptrdiff_t>(k_Prefix),
                                  path.m_Fields.end());
            if (std::find(entry.second.begin(), entry.second.end(), reference) == entry.second.end())
            {
                entry.second.push_back(std::move(reference));
            }
        }
    }
    std::erase_if(local->m_Value.m_Tags,
                  [&](const auto& fact)
                  {
                      return Within(fact.first, path.m_Fields);
                  });
    RefreshPresence(local->m_Value, local->m_Type);
    if (!local->m_Value.m_References.Empty())
    {
        state.AddBorrower(path.m_Root.Symbol());
        state.Touch(path.m_Root.Symbol());
        NoteHolder(local->m_Value.m_References, path.m_Root.Symbol(), Agni::Borrow::NoteSite::Field);
    }
}

auto BorrowChecker::StoreSourceLoans(const Expr& arg, StoreInto::Kind kind, const Value& argument,
                                     const State& state) const -> LoanSet
{
    if (kind != StoreInto::Kind::Referent)
    {
        return argument.m_References.Check();
    }
    LoanSet result;
    for (const auto& reference : argument.m_References.Def())
    {
        const auto& loan = m_Loans.at(static_cast<size_t>(reference.m_Loan));
        std::optional<std::vector<Reference>> carried;
        if (loan.m_SharedRecord)
        {
            carried = SharedFields(reference, *arg.m_Type.m_Element);
        }
        else if (const auto k_Found = m_BorrowedCarried.find(reference.m_Loan); k_Found != m_BorrowedCarried.end())
        {
            carried = k_Found->second;
        }
        else if (loan.m_Path.m_Root.IsParameter())
        {
            carried = CarriedReferences(state, loan.m_Path, {}, *arg.m_Type.m_Element);
        }
        if (!carried)
        {
            LostCarried(arg.m_Span, "the loans this argument's referent carries could not be identified",
                        "pass-argument", loan.m_Span);
            return result;
        }
        for (const auto& inner : *carried)
        {
            result.Insert(inner);
        }
    }
    return result;
}

auto BorrowChecker::DirectParameter(const Path& path) const -> std::optional<size_t>
{
    if (!path.m_Root.IsParameter())
    {
        return std::nullopt;
    }
    for (const size_t k_Field : path.m_Fields)
    {
        if (k_Field == k_CarriedLoans || k_Field == k_OwnerDeref || ReturnedOrigin(k_Field) || DetachedField(k_Field))
        {
            return std::nullopt;
        }
    }
    const auto k_Found = m_ParameterRoots.find(path.m_Root);
    if (k_Found == m_ParameterRoots.end())
    {
        return std::nullopt;
    }
    return k_Found->second;
}

auto BorrowChecker::RelaxedStore(size_t dest, int loan) const -> bool
{
    if (!m_Function.m_StoreInto)
    {
        return false;
    }
    for (const auto& entry : *m_Function.m_StoreInto)
    {
        if (!entry.m_Whole || entry.m_Dest != dest)
        {
            continue;
        }
        for (const auto& from : entry.m_Sources)
        {
            if (from.m_Kind != StoreInto::Kind::Value)
            {
                continue;
            }
            for (const auto& [k_Id, k_Index] : m_ValueLoanParameter)
            {
                if (k_Index == from.m_Index && k_Id == loan)
                {
                    return true;
                }
            }
        }
    }
    return false;
}

void BorrowChecker::WholeStoreCall(const Expr& e, const StoreInto& entry, const Type& referent, const LoanSet& loansIn,
                                   const LoanSet& targets, State& state)
{
    const Span k_Span = e.m_Args[entry.m_Sources[0].m_Index]->m_Span;
    LoanSet placed;
    if (entry.m_Opaque)
    {
        for (auto reference : loansIn)
        {
            reference.m_At.clear();
            placed.Insert(reference);
        }
    }
    else
    {
        std::vector<std::pair<Projection, Type::Form>> leaves;
        BorrowPaths(referent, {}, leaves);
        if (BorrowAborted())
        {
            return;
        }
        for (const auto& [k_At, k_Kind] : leaves)
        {
            for (auto reference : loansIn)
            {
                reference.m_At = k_At;
                placed.Insert(reference);
            }
        }
    }
    const auto k_PlainFields = [](const Projection& fields)
    {
        return std::ranges::all_of(fields,
                                   [](size_t field)
                                   {
                                       return field != k_CarriedLoans && field != k_OwnerDeref &&
                                              field != k_OptionalPayload && field != k_EveryResult &&
                                              !ReturnedOrigin(field) && !DetachedField(field);
                                   });
    };
    for (const auto& target : targets)
    {
        const auto& loan = m_Loans.at(static_cast<size_t>(target.m_Loan));
        if (loan.m_Path.m_Root.IsLocal() && k_PlainFields(loan.m_Path.m_Fields) &&
            m_BorrowedCarried.contains(target.m_Loan) && LocalFind(state, loan.m_Path))
        {
            const Path k_Path = loan.m_Path;
            StoreIntoLocal(k_Path, placed, state);
            continue;
        }
        if (!m_RegionChecks)
        {
            continue;
        }
        const auto k_Parameter = DirectParameter(loan.m_Path);
        const LoanSet& candidates = entry.m_Opaque ? loansIn : placed;
        LoanSet rest;
        for (const auto& reference : candidates)
        {
            if (!k_Parameter || !RelaxedStore(*k_Parameter, reference.m_Loan))
            {
                rest.Insert(reference);
            }
        }
        if (rest.Empty())
        {
            continue;
        }
        if (k_Parameter && !entry.m_Opaque)
        {
            SameLoanCallStore(e, target, referent, rest, k_Span, state);
            if (BorrowAborted())
            {
                return;
            }
            continue;
        }
        if (k_Parameter)
        {
            const auto k_Carried = CarriedReferences(state, loan.m_Path, {}, referent);
            const bool k_Held =
                k_Carried && std::all_of(rest.begin(), rest.end(),
                                         [&](const Reference& r)
                                         {
                                             return std::any_of(k_Carried->begin(), k_Carried->end(),
                                                                [&](const Reference& inner)
                                                                {
                                                                    return inner.m_Loan == r.m_Loan ||
                                                                           ReturnedBelow(r.m_Loan, inner.m_Loan);
                                                                });
                                         });
            if (k_Held)
            {
                continue;
            }
        }
        FailBorrowRule(m_Source, DiagnosticRules::k_BorrowIndirectStore, k_Span,
                       entry.m_Opaque ? "`ArenaList.push` of a borrowed value needs the list itself as a "
                                        "local (`list.push(v)` on a `var list`), or `self` of a function "
                                        "whose signature may store a by-value `<ref T>` parameter into "
                                        "it "
                                        "(`fn G.pass<ref F>(self: &mut G, f: F)`); a list behind another "
                                        "reference or inside another value cannot take new loans"
                                      : "this call may store a borrowed value anywhere into a `&mut` "
                                        "argument; pass a whole local's `&mut`, or `self` of a function "
                                        "whose signature may store the same by-value `<ref T>` parameter",
                       "pass-destination", "Pass a whole local as the destination of the store.");
        return;
    }
}

auto BorrowChecker::StoreCall(const Expr& e, const std::vector<LoanSet>& stored, const std::vector<LoanSet>& dests,
                              State& state) -> LoanSet
{
    LoanSet resultStored;
    for (const auto& entry : *e.m_StoreInto)
    {
        const Type& referent = *e.m_Args[entry.m_Dest]->m_Type.m_Element;
        if (!referent.ContainsBorrow())
        {
            continue;
        }
        LoanSet loansIn;
        for (const auto& sourceEntry : entry.m_Sources)
        {
            const auto& from = stored[sourceEntry.m_Index];
            if (sourceEntry.m_Kind == StoreInto::Kind::Other && !from.Empty() && m_RegionChecks)
            {
                FailBorrowRule(m_Source, DiagnosticRules::k_BorrowStoreArgument, e.m_Args[sourceEntry.m_Index]->m_Span,
                               "this call may store a borrow from an argument whose type only "
                               "mentions `T` into a `&mut` parameter; only `T`, `&T` and `&mut "
                               "T` arguments are tracked (pass the value itself)",
                               "pass-argument", "Pass the borrowed value directly so the call can track its loans.",
                               {});
                return resultStored;
            }
            loansIn.Merge(from);
        }
        if (loansIn.Empty())
        {
            continue;
        }
        if (entry.m_Whole)
        {
            WholeStoreCall(e, entry, referent, loansIn, dests[entry.m_Dest], state);
            if (BorrowAborted())
            {
                return resultStored;
            }
            continue;
        }
        if (e.m_StoreResult && e.m_BorrowSource && entry.m_Exact && entry.m_Dest == *e.m_BorrowSource)
        {
            resultStored.Merge(loansIn);
        }
        for (const auto& target : dests[entry.m_Dest])
        {
            const auto& loan = m_Loans.at(static_cast<size_t>(target.m_Loan));
            if (loan.m_Path.m_Root.IsLocal() && m_BorrowedCarried.contains(target.m_Loan) &&
                LocalFind(state, loan.m_Path))
            {
                const Path k_Path = loan.m_Path;
                StoreIntoLocal(k_Path, loansIn, state);
            }
            else
            {
                SameLoanCallStore(e, target, referent, loansIn, e.m_Args[entry.m_Sources[0].m_Index]->m_Span, state);
                if (BorrowAborted())
                {
                    return resultStored;
                }
            }
        }
    }
    return resultStored;
}

} // namespace Agni::BorrowInternal
