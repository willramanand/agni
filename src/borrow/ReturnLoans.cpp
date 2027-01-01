#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "borrow/Engine.hpp"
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
#include "syntax/Identifier.hpp"

namespace Agni::BorrowInternal
{

auto BorrowChecker::ReturnedBelow(int loan, int held) const -> bool
{
    const auto& base = m_Loans.at(static_cast<size_t>(held)).m_Path;
    for (size_t step = 0; step < m_Loans.size(); ++step)
    {
        const auto k_Found = m_ReturnedInputOf.find(loan);
        if (k_Found == m_ReturnedInputOf.end() || k_Found->second < 0)
        {
            return false;
        }
        const auto& path = m_Loans.at(static_cast<size_t>(loan)).m_Path;
        const auto& prevLoan = m_Loans.at(static_cast<size_t>(k_Found->second));
        const size_t k_OriginIdx = prevLoan.m_Path.m_Fields.size() + (prevLoan.m_Anchor ? 1 : 0);
        if (path.m_Root != base.m_Root || path.m_Fields.size() <= base.m_Fields.size() ||
            path.m_Fields.size() <= k_OriginIdx || !PrefixOf(base.m_Fields, path.m_Fields) ||
            !ReturnedOrigin(path.m_Fields[k_OriginIdx]))
        {
            return false;
        }
        loan = k_Found->second;
        if (loan == held)
        {
            return true;
        }
    }
    return false;
}

auto BorrowChecker::FieldReferences(const Expr& e, const Value& sourceValue, const State& state,
                                    bool& fieldComplete) const -> LoanSet
{
    if (!e.m_BorrowSource.has_value())
    {
        fieldComplete = false;
        return {};
    }
    const Type* type = &e.m_Args[*e.m_BorrowSource]->m_Type;
    const bool k_Through = type->Reference();
    if (k_Through)
    {
        type = type->m_Element.get();
    }
    for (const size_t k_Field : e.m_BorrowField)
    {
        type = &m_Program.m_Structures->at(type->m_Name)->m_Fields[k_Field].m_Type;
    }
    const auto k_Input = sourceValue.m_References.Def();
    LoanSet result;
    for (const auto& reference : k_Input)
    {
        if (!k_Through)
        {
            if (Within(reference.m_At, e.m_BorrowField))
            {
                result.Insert(reference);
            }
            continue;
        }
        const auto& loan = m_Loans.at(static_cast<size_t>(reference.m_Loan));
        if (loan.m_SharedRecord)
        {
            // The selected field also depends on every returned source.
            result.Insert(reference);
            continue;
        }
        std::optional<std::vector<Reference>> carried;
        if (const auto k_Found = m_BorrowedCarried.find(reference.m_Loan); k_Found != m_BorrowedCarried.end())
        {
            carried.emplace();
            for (auto inner : k_Found->second)
            {
                if (Within(inner.m_At, e.m_BorrowField))
                {
                    inner.m_At.erase(inner.m_At.begin(),
                                     inner.m_At.begin() + static_cast<std::ptrdiff_t>(e.m_BorrowField.size()));
                    carried->push_back(std::move(inner));
                }
            }
        }
        else if (loan.m_Path.m_Root.IsParameter())
        {
            carried = CarriedReferences(state, loan.m_Path, e.m_BorrowField, *type);
        }
        if (!carried)
        {
            LostCarried(e.m_Span, "the loans this ref struct field carries could not be identified", "read-field",
                        loan.m_Span);
            return result;
        }
        for (const auto& inner : *carried)
        {
            result.Insert(inner);
        }
    }
    // A mutable sibling says nothing about the selected field. Rely on
    // the projection alone only when every possible tag has all its loans.
    // Missing loans and unknown referents keep the full input guard.
    if (!k_Input.Empty() && !e.m_BorrowField.empty() && (result.Empty() || e.m_Type.ContainsMutableBorrow()))
    {
        const auto k_Complete = [&](const Value& value, Projection fields)
        {
            fields.insert(fields.end(), e.m_BorrowField.begin(), e.m_BorrowField.end());
            auto selected = ProjectValue(value, fields, *type);
            unsigned missing = 0;
            const bool k_Ok = Available(*type, selected, {}, &missing);
            if (BorrowAborted())
            {
                return false;
            }
            return (result.Empty() == selected.m_References.Empty()) && k_Ok && !missing;
        };
        if (!k_Through)
        {
            fieldComplete = k_Complete(sourceValue, {});
        }
        else
        {
            fieldComplete = std::all_of(k_Input.begin(), k_Input.end(),
                                        [&](const auto& reference)
                                        {
                                            const auto& path = m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Path;
                                            const auto* local = LocalFind(state, path);
                                            return local && k_Complete(local->m_Value, path.m_Fields);
                                        });
        }
    }
    return result;
}

auto BorrowChecker::ProjectValue(const Value& value, const Projection& prefix, const Type& type) const -> Value
{
    auto result = Unknown(type);
    result.m_Results = ProjectResults(value.m_Results, prefix);
    result.m_Moves = value.m_Moves;
    for (auto reference : value.m_References.Def())
    {
        if (Within(reference.m_At, prefix))
        {
            reference.m_At.erase(reference.m_At.begin(),
                                 reference.m_At.begin() + static_cast<std::ptrdiff_t>(prefix.size()));
            result.m_References.Add(reference);
        }
    }
    for (const auto& [k_Path, k_Tags] : value.m_Tags)
    {
        if (Within(k_Path, prefix))
        {
            SetTags(result, Projection(k_Path.begin() + static_cast<std::ptrdiff_t>(prefix.size()), k_Path.end()),
                    k_Tags);
        }
    }
    RefreshPresence(result, type);
    return result;
}

void BorrowChecker::BorrowPaths(const Type& type, Projection prefix,
                                std::vector<std::pair<Projection, Type::Form>>& paths) const
{
    if (!type.ContainsBorrow())
    {
        return;
    }
    if (type.Reference())
    {
        paths.emplace_back(std::move(prefix), type.m_Form);
    }
    else if (type.m_Form == Type::Form::Array)
    {
        // PF1.b (D1036): the array level is transparent: every element's loans sit
        // at the element's own positions (the container region = the join of its
        // elements').
        BorrowPaths(*type.m_Element, std::move(prefix), paths);
    }
    else if (type.BorrowParameter())
    {
        // DF.3a (D122): a `ref T` value's loans are opaque: one loan at its own
        // path, exclusive unless `T: Copy` (only shared borrows copy).
        paths.emplace_back(std::move(prefix), type.m_Traits->m_MutableBorrows ? Type::Form::MutableReference
                                                                              : Type::Form::SharedReference);
    }
    else if (type.m_Form == Type::Form::Optional)
    {
        prefix.push_back(k_OptionalPayload);
        BorrowPaths(*type.m_Element, std::move(prefix), paths);
    }
    else if (type.m_Form == Type::Form::Result)
    {
        auto success = prefix;
        success.insert(success.end(), {0, 0});
        BorrowPaths(*type.m_Element, std::move(success), paths);
        prefix.insert(prefix.end(), {1, 0});
        BorrowPaths(*type.m_Error, std::move(prefix), paths);
    }
    else if (type.RefStruct() && type.m_Traits->m_Enumeration)
    {
        // R4-13 (D948): a ref enum carries each payload field's loans at {variant,
        // field}.
        const auto& variants = m_Program.m_Enumerations->at(type.m_Name)->m_Variants;
        for (size_t v = 0; v < variants.size(); ++v)
        {
            for (size_t f = 0; f < variants[v].m_Fields.size(); ++f)
            {
                auto field = prefix;
                field.insert(field.end(), {v, f});
                BorrowPaths(variants[v].m_Fields[f].m_Type, std::move(field), paths);
            }
        }
    }
    else if (type.RefStruct())
    {
        // R4b b6: a ref struct carries each borrowed field's loans at that field's
        // path.
        const auto& fields = m_Program.m_Structures->at(type.m_Name)->m_Fields;
        for (size_t f = 0; f < fields.size(); ++f)
        {
            auto field = prefix;
            field.push_back(f);
            BorrowPaths(fields[f].m_Type, std::move(field), paths);
        }
    }
    else
    {
        FailBorrow(m_Source, "E9000", "internal error: unsupported borrowed aggregate reached analysis",
                   m_Function.m_Span);
        return;
    }
}

auto BorrowChecker::ReferenceType(const Type& type, const Projection& path) const -> const Type&
{
    static const Type k_Empty{};
    const Type* current = &type;
    for (size_t i = 0; i < path.size();)
    {
        if (current->m_Form == Type::Form::Array)
        {
            current = current->m_Element.get(); // PF1.b (D1036): no position of its own
            continue;
        }
        if (current->Reference() && path[i] == k_CarriedLoans)
        {
            // D1031: a loan the referent carries; at most the pointer's own
            // capability reaches it (conservative for an exclusive pointer).
            return *current;
        }
        if (current->m_Form == Type::Form::Optional && path[i] == k_OptionalPayload)
        {
            current = current->m_Element.get();
            ++i;
        }
        else if (current->m_Form == Type::Form::Result && i + 1 < path.size() && path[i + 1] == 0)
        {
            current = path[i] == 0 ? current->m_Element.get() : current->m_Error.get();
            i += 2;
        }
        else if (current->RefStruct() && current->m_Traits->m_Enumeration && i + 1 < path.size())
        {
            // R4-13: a ref enum payload field at {variant, field}.
            const auto& variants = m_Program.m_Enumerations->at(current->m_Name)->m_Variants;
            if (path[i] >= variants.size() || path[i + 1] >= variants[path[i]].m_Fields.size())
            {
                FailBorrow(m_Source, "E9000", "internal error: invalid carried-reference type projection",
                           m_Function.m_Span);
                return k_Empty;
            }
            current = &variants[path[i]].m_Fields[path[i + 1]].m_Type;
            i += 2;
        }
        else if (current->RefStruct() && !current->BorrowParameter() && !current->m_Traits->m_Enumeration &&
                 path[i] < m_Program.m_Structures->at(current->m_Name)->m_Fields.size())
        {
            current = &m_Program.m_Structures->at(current->m_Name)->m_Fields[path[i]].m_Type;
            ++i;
        }
        else
        {
            FailBorrow(m_Source, "E9000", "internal error: invalid carried-reference type projection",
                       m_Function.m_Span);
            return k_Empty;
        }
    }
    while (current->m_Form == Type::Form::Array)
    {
        current = current->m_Element.get();
    }
    // DF.3a: a `ref T` value's opaque loan ends at the parameter type (no
    // referent).
    if (!current->Reference() && !current->BorrowParameter())
    {
        FailBorrow(m_Source, "E9000", "internal error: carried-reference projection is not a reference",
                   m_Function.m_Span);
        return k_Empty;
    }
    return *current;
}

void BorrowChecker::Embed(Value& into, const Projection& prefix, const Value& payload) const
{
    ReplaceResults(into.m_Results, prefix, payload.m_Results);
    for (auto reference : payload.m_References.Def())
    {
        reference.m_At.insert(reference.m_At.begin(), prefix.begin(), prefix.end());
        into.m_References.Add(reference);
    }
    std::erase_if(into.m_Tags,
                  [&](const auto& fact)
                  {
                      return Within(fact.first, prefix);
                  });
    for (const auto& [k_Path, k_Tags] : payload.m_Tags)
    {
        auto combined = prefix;
        combined.insert(combined.end(), k_Path.begin(), k_Path.end());
        SetTags(into, combined, k_Tags);
    }
}

auto BorrowChecker::BorrowSourceLocal(const Expr& call, size_t index) -> const Expr*
{
    if (index >= call.m_Args.size() || !call.m_Args[index])
    {
        return nullptr;
    }
    const Expr* root = call.m_Args[index].Get();
    bool borrowed = false; // `&x` of a local: a loan, whatever x's type
    while ((root->m_Kind == Expr::Kind::Borrow || root->m_Kind == Expr::Kind::Member ||
            root->m_Kind == Expr::Kind::Present || root->m_Kind == Expr::Kind::Index ||
            root->m_Kind == Expr::Kind::Subslice || root->m_Kind == Expr::Kind::Dereference ||
            root->m_Kind == Expr::Kind::Move) &&
           !root->m_Args.empty() && root->m_Args[0])
    {
        if (root->m_Kind == Expr::Kind::Dereference && root->m_Args[0]->m_Type.Pointer())
        {
            return nullptr; // `&*p` of a raw pointer: no loan to lose
        }
        borrowed = borrowed || root->m_Kind == Expr::Kind::Borrow || root->m_Kind == Expr::Kind::Subslice;
        root = root->m_Args[0].Get();
    }
    if (root->m_Kind != Expr::Kind::Name || !root->m_LinkName.Empty() || root->m_Symbol < 0 ||
        !(borrowed || root->m_Type.ContainsBorrow()))
    {
        return nullptr;
    }
    return root;
}

auto BorrowChecker::Available(const Type& type, Value& value, Projection prefix, unsigned* missing) const -> bool
{
    if (!type.ContainsBorrow())
    {
        return true;
    }
    if (type.m_Form == Type::Form::Array)
    {
        // PF1.b: transparent
        return Available(*type.m_Element, value, std::move(prefix), missing);
    }
    if (type.Reference() || type.BorrowParameter())
    {
        // DF.3a: a `ref T` value's one opaque loan sits at its own path, like a
        // reference.
        const LoanSet k_Refs = value.m_References.Def();
        const bool k_Found = std::any_of(k_Refs.begin(), k_Refs.end(),
                                         [&](const Reference& reference)
                                         {
                                             return reference.m_At == prefix;
                                         });
        if (!k_Found && missing)
        {
            *missing |= type.m_Form == Type::Form::MutableReference ? k_MissingMut : k_MissingShared;
        }
        return k_Found;
    }
    if (type.m_Form == Type::Form::Optional)
    {
        Facts<size_t> possible;
        if (MayTag(value, prefix, 0))
        {
            possible.Insert(0);
        }
        auto payload = prefix;
        payload.push_back(k_OptionalPayload);
        if (MayTag(value, prefix, 1) && Available(*type.m_Element, value, std::move(payload), missing))
        {
            possible.Insert(1);
        }
        const bool k_Exists = !possible.Empty();
        SetTags(value, prefix, std::move(possible));
        return k_Exists;
    }
    if (type.m_Form == Type::Form::Result)
    {
        Facts<size_t> possible;
        for (size_t variant = 0; variant < 2; ++variant)
        {
            auto payload = prefix;
            payload.insert(payload.end(), {variant, 0});
            if (MayTag(value, prefix, variant) &&
                Available(variant == 0 ? *type.m_Element : *type.m_Error, value, std::move(payload), missing))
            {
                possible.Insert(variant);
            }
        }
        const bool k_Exists = !possible.Empty();
        SetTags(value, prefix, std::move(possible));
        return k_Exists;
    }
    if (type.RefStruct() && type.m_Traits->m_Enumeration)
    {
        // R4-13: a ref enum exists as each variant whose borrowed payload fields
        // all can (the variant facts narrow as for a Result).
        const auto& variants = m_Program.m_Enumerations->at(type.m_Name)->m_Variants;
        Facts<size_t> possible;
        for (size_t v = 0; v < variants.size(); ++v)
        {
            if (!MayTag(value, prefix, v))
            {
                continue;
            }
            bool exists = true;
            for (size_t f = 0; f < variants[v].m_Fields.size(); ++f)
            {
                auto field = prefix;
                field.insert(field.end(), {v, f});
                exists = Available(variants[v].m_Fields[f].m_Type, value, std::move(field), missing) && exists;
            }
            if (exists)
            {
                possible.Insert(v);
            }
        }
        const bool k_Exists = !possible.Empty();
        SetTags(value, prefix, std::move(possible));
        return k_Exists;
    }
    if (type.RefStruct())
    {
        // R4b b6: a ref struct exists only when every borrowed field can.
        const auto& fields = m_Program.m_Structures->at(type.m_Name)->m_Fields;
        bool exists = true;
        for (size_t f = 0; f < fields.size(); ++f)
        {
            auto field = prefix;
            field.push_back(f);
            exists = Available(fields[f].m_Type, value, std::move(field), missing) && exists;
        }
        return exists;
    }
    FailBorrow(m_Source, "E9000", "internal error: unsupported borrowed-value availability", m_Function.m_Span);
    return false;
}

void BorrowChecker::FilterResults(Value& value) const
{
    for (const auto& [k_Prefix, k_Tags] : value.m_Tags)
    {
        (void)k_Tags;
        ExpandToward(value.m_Results, k_Prefix, true);
    }
    Facts<Projection> kept;
    for (const auto& path : value.m_Results)
    {
        bool active = true;
        for (const auto& [k_Prefix, k_Tags] : value.m_Tags)
        {
            if (Within(path, k_Prefix) && path.size() > k_Prefix.size())
            {
                const auto k_Tag = path[k_Prefix.size()] == k_OptionalPayload ? 1 : path[k_Prefix.size()];
                if (!k_Tags.Contains(k_Tag))
                {
                    active = false;
                    break;
                }
            }
        }
        if (active)
        {
            kept.Insert(path);
        }
    }
    value.m_Results = std::move(kept);
}

void BorrowChecker::VerifyReturn(const Value& value, Span span)
{
    // R5.6a (D838): a sealed fresh-loan body is audited std code; its result is a
    // new allocation, not a place of its input. R4-5 slice 3c (D1034): so is
    // `ArenaList.get` (an element of the list's arena block).
    if (BorrowAborted() || !m_RegionChecks || m_Function.m_FreshLoan || m_Function.m_CarriedView)
    {
        return;
    }
    if (!m_Function.m_BorrowSource)
    {
        // D776: a borrowed result with no borrowed input (`fn help(): StringView`,
        // the checker's static_text_result) may only carry static-text loans.
        for (const auto& reference : value.m_References.Check())
        {
            if (!StaticLifetimeRoot(m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Path.m_Root))
            {
                const bool k_Certain = CertainReference(value, reference);
                FailBorrowRule(
                    m_Source,
                    k_Certain ? DiagnosticRules::k_BorrowNonstaticResult : DiagnosticRules::k_PossibleReturnSource,
                    span,
                    "a returned borrow with no borrowed input may only hold static "
                    "text; add a borrowed input",
                    "return",
                    "Borrow from an input that outlives the call or return static "
                    "text.",
                    {},
                    {{"loan", m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Span,
                      k_Certain ? "the borrowed value originates here" : "the returned value may borrow from here"},
                     {"contract", m_Function.m_Span, "this function has no borrowed input"}});
                return;
            }
        }
        return;
    }
    // sp6f2: sparse -> the escape summary's `foreign` flag decides; a hit replays
    // the scan. R4b b7: a `from p.field` source checks every loan's path (no
    // summary fast path).
    const bool k_Sparse = HSide() && m_Function.m_BorrowField.empty();
    if (k_Sparse && !EscapeOf(value.m_References).m_Foreign)
    {
        return;
    }
    if (BorrowAborted())
    {
        return;
    }
    const auto& parameter = m_Function.m_Parameters[*m_Function.m_BorrowSource];
    const auto k_Origin = Root::Parameter(parameter.m_Symbol);
    Projection field;
    std::string name = parameter.m_Name;
    if (!m_Function.m_BorrowField.empty())
    {
        if (parameter.m_Type.Reference())
        {
            field.push_back(k_CarriedLoans);
        }
        field.insert(field.end(), m_Function.m_BorrowField.begin(), m_Function.m_BorrowField.end());
        for (const auto& part : m_Function.m_BorrowFromFields)
        {
            name += '.' + part;
        }
    }
    // R4-14 (D949): with `from a, b`, a loan rooted at any listed input is fine.
    if (m_Function.m_BorrowSourcesMore)
    {
        for (const size_t k_I : *m_Function.m_BorrowSourcesMore)
        {
            name += "', '";
            name += m_Function.m_Parameters[k_I].m_Name;
        }
    }
    for (const auto& reference : value.m_References.Check())
    {
        const auto& loan = m_Loans.at(static_cast<size_t>(reference.m_Loan));
        const Root k_Root = loan.m_Path.m_Root;
        if ((k_Root != k_Origin || !Within(loan.m_Path.m_Fields, field)) && !StaticLifetimeRoot(k_Root) &&
            !MoreSourceRoot(k_Root))
        {
            const bool k_ReceiverDefault =
                m_Function.m_Receiver && *m_Function.m_BorrowSource == 0 && m_Function.m_BorrowFrom.empty();
            // A union of loans at a join loses correlations between branches.
            // A candidate outside the contract need not reach this return.
            const bool k_Certain = CertainReference(value, reference);
            auto diagnostic =
                DiagnosticRules::Error(m_Source,
                                       !k_Certain          ? DiagnosticRules::k_PossibleReturnSource
                                       : k_ReceiverDefault ? DiagnosticRules::k_BorrowReturnReceiver
                                                           : DiagnosticRules::k_BorrowReturnInput,
                                       span, "returned reference must borrow from input '" + name + "'", "return",
                                       !k_Certain          ? "The compiler cannot rule out another source. Return the "
                                                             "allowed "
                                                             "input directly on each branch."
                                       : k_ReceiverDefault ? "A method result borrows from self by default. Return a "
                                                             "view of self or declare the intended input with `from`."
                                                           : "Return a view of an allowed input or review the result's "
                                                             "source contract.");
            if (!diagnostic.m_Facts.has_value())
            {
                FailBorrow(m_Source, std::move(diagnostic));
                return;
            }
            auto& facts = *diagnostic.m_Facts;
            if (k_Certain && k_Root.IsParameter())
            {
                for (const auto& input : m_Function.m_Parameters)
                {
                    if (input.m_Symbol == k_Root.Symbol() && ValidIdentifier(input.m_Name))
                    {
                        facts.m_Place = input.m_Name;
                        break;
                    }
                }
            }
            facts.m_Origin.push_back(
                {"loan", m_Source.Locate(loan.m_Span),
                 k_Certain ? "the returned value borrows from here" : "the returned value may borrow from here"});
            facts.m_Origin.push_back({"contract", m_Source.Locate(parameter.m_Span),
                                      k_ReceiverDefault ? "self is the default source of the returned borrow"
                                                        : "the result may borrow from this input"});
            if (m_Function.m_BorrowSourcesMore)
            {
                for (const auto k_Index : *m_Function.m_BorrowSourcesMore)
                {
                    facts.m_Origin.push_back({"contract", m_Source.Locate(m_Function.m_Parameters[k_Index].m_Span),
                                              "the result may also borrow from this input"});
                }
            }
            FailBorrow(m_Source, std::move(diagnostic));
            return;
        }
    }
    if (!m_Function.m_BorrowField.empty() && parameter.m_Type.Reference())
    {
        VerifySplitReturn(value, parameter, name, span);
    }
    if (BorrowAborted())
    {
        return;
    }
    if (k_Sparse)
    {
        FailBorrow(m_Source, "E9000", "internal error: the replay of a return check raised nothing", span);
    }
}

void BorrowChecker::VerifySplitReturn(const Value& value, const Parameter& parameter, const std::string& name,
                                      Span span) const
{
    const auto k_Found = m_CarriedParameters.find(parameter.m_Symbol);
    if (k_Found == m_CarriedParameters.end())
    {
        return;
    }
    std::vector<int> exclusive;
    for (const auto& carried : k_Found->second)
    {
        const auto& carriedType = ReferenceType(*parameter.m_Type.m_Element, carried.m_At);
        if (BorrowAborted())
        {
            return;
        }
        const bool k_Exclusive =
            carriedType.m_Form == Type::Form::MutableReference ||
            (carriedType.BorrowParameter() && carriedType.m_Traits && carriedType.m_Traits->m_MutableBorrows);
        if (Within(carried.m_At, m_Function.m_BorrowField) && k_Exclusive)
        {
            exclusive.push_back(carried.m_Loan);
        }
    }
    for (const auto& reference : value.m_References.Check())
    {
        const auto& path = m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Path;
        for (const int k_Held : exclusive)
        {
            const auto& base = m_Loans.at(static_cast<size_t>(k_Held)).m_Path;
            if (path.m_Root != base.m_Root || !Within(path.m_Fields, base.m_Fields) || reference.m_Loan == k_Held ||
                ReturnedBelow(reference.m_Loan, k_Held))
            {
                continue;
            }
            std::string message = "a result returned from '";
            message += name;
            message += "' reaches an exclusive loan the field still holds, so the next call "
                       "could return it again; move the view out and split it "
                       "(`(move self.rest).split_first_mut()`), restore the rest, and "
                       "return the split part";
            FailBorrowRule(m_Source, DiagnosticRules::k_BorrowSplitResult, span, message, "return",
                           "Move the exclusive view out of the field, split it and "
                           "restore the remainder before returning.",
                           name,
                           {{"loan", m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Span,
                             "the borrowed value originates here"},
                            {"contract", parameter.m_Span, "this parameter still holds the exclusive loan"}});
            return;
        }
    }
}

} // namespace Agni::BorrowInternal
