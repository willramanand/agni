#include "sema/passes/Signatures.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "DiagnosticRules.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/ReceiverKind.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
// Whether `t` names type parameter `name` anywhere (instances via their args).
auto NamesParameter(const Program& program, const Type& t, const std::string& name) -> bool
{
    if (t.m_Form == Type::Form::Parameter)
    {
        return t.m_Name == name;
    }
    if (t.m_Params)
    {
        for (const auto& p : *t.m_Params)
        {
            if (NamesParameter(program, p, name))
            {
                return true;
            }
        }
    }
    if (t.m_Form == Type::Form::Named && t.m_Traits && t.m_Traits->m_Parametric)
    {
        const std::vector<Type>* args = nullptr;
        if (const auto k_S = program.m_Structures->find(t.m_Name.Str()); k_S != program.m_Structures->end())
        {
            args = &k_S->second->m_InstanceArgs;
        }
        else if (const auto k_E = program.m_Enumerations->find(t.m_Name); k_E != program.m_Enumerations->end())
        {
            args = &k_E->second->m_InstanceArgs;
        }
        if (!args)
        {
            return true; // unknown parametric shape: assume it does
        }
        for (const auto& a : *args)
        {
            if (NamesParameter(program, a, name))
            {
                return true;
            }
        }
    }
    return (t.m_Element && NamesParameter(program, *t.m_Element, name)) ||
           (t.m_Error && NamesParameter(program, *t.m_Error, name));
}
} // namespace

namespace
{
auto RecordRuleStop(Source& source, DiagnosticRules::Rule rule, Span span, const std::string& message,
                    const std::string& operation, const std::string& note, std::string place = {},
                    std::initializer_list<DiagnosticRules::LocalOrigin> origins = {}) -> SemaBailKind
{
    auto d = DiagnosticRules::Error(source, rule, span, message, operation, note);
    if (!d.m_Facts)
    {
        return RecordStop(source, std::move(d));
    }
    auto& facts = *d.m_Facts;
    facts.m_Place = std::move(place);
    for (const auto& item : origins)
    {
        if (item.m_Span.m_Start < item.m_Span.m_End && item.m_Span.m_End <= source.m_Text.size())
        {
            facts.m_Origin.push_back({item.m_Role, source.Locate(item.m_Span), item.m_Message});
        }
    }
    return RecordStop(source, std::move(d));
}
} // namespace

auto ValidateCallerParameters(const Program& program, Source& source, const std::vector<Parameter>& parameters,
                              bool isCAbi) -> SemaBailKind
{
    for (size_t i = 0; i < parameters.size(); ++i)
    {
        if (!program.IsLangItem(LangItem::Caller, parameters[i].m_Type))
        {
            continue;
        }
        if (isCAbi)
        {
            return FailNonThrowing(source, "E0881", "an extern or export C function cannot take `std::source::Caller`",
                                   parameters[i].m_Span);
        }
        if (i + 1 != parameters.size())
        {
            return FailNonThrowing(source, "E0881",
                                   "`std::source::Caller` must be the last parameter (and "
                                   "appears at most once)",
                                   parameters[i].m_Span);
        }
    }
    return SemaBailKind::None;
}

void ValidateFnBoundLending(Source& source, const GenericParam& p, const std::string& path, const Type& fnRes)
{
    if (!p.m_FnBoundLending)
    {
        return;
    }
    SemaBailKind bail = SemaBailKind::None;
    if (path == "FnOnce")
    {
        bail = RecordRuleStop(source, DiagnosticRules::k_BorrowInvalidInput, p.m_Span,
                              "'from self' is not valid on an `FnOnce` bound", "declare-source",
                              "Use `Fn` or `FnMut` when the returned borrow lives in `&self` / `&mut "
                              "self` "
                              "(`FnOnce` consumes `self`).",
                              "self");
    }
    else if (!fnRes.ContainsBorrow())
    {
        bail = RecordRuleStop(source, DiagnosticRules::k_BorrowSourceWithoutBorrow, p.m_Span,
                              "'from' requires a borrowed result", "declare-source",
                              "Remove `from self` when the callable result owns its data.", "self");
    }
    (void)bail;
}

// R4d d3 slice 2 (D747): a closure type argument holds the closure's loans, so
// a Fn-bounded parameter F appears in the signature only as a whole parameter
// `F`, `&F` or
// `&mut F`: never in the result or inside another type, so no instance can
// return or store the closure past the call (its loans end with the call, like
// any by-value argument).
auto CheckClosureParameters(const Program& program, Source& source, const Function& f) -> SemaBailKind
{
    for (const auto& g : f.m_Generics)
    {
        if (!g.m_FnSignature || g.m_Ref || g.m_TransferBound)
        {
            continue;
        }
        if (NamesParameter(program, f.m_Result, g.m_Name))
        {
            return RecordRuleStop(source, DiagnosticRules::k_BorrowEscapingClosure, f.m_Span,
                                  "closure type parameter '" + g.m_Name +
                                      "' cannot escape through the result (a closure borrows "
                                      "its captures for the call only)",
                                  "declare-result",
                                  "Keep the borrowed closure inside the call or return a "
                                  "closure that owns its captures.",
                                  g.m_Name);
        }
        for (const auto& parameter : f.m_Parameters)
        {
            const Type& t = parameter.m_Type;
            const bool k_Whole =
                t.m_Form == Type::Form::Parameter || (t.Reference() && t.m_Element->m_Form == Type::Form::Parameter);
            if (!k_Whole && NamesParameter(program, t, g.m_Name))
            {
                return RecordRuleStop(source, DiagnosticRules::k_BorrowNestedClosure, parameter.m_Span,
                                      "closure type parameter '" + g.m_Name + "' may only be a whole parameter type (" +
                                          g.m_Name + ", &" + g.m_Name + " or &mut " + g.m_Name + ")",
                                      "declare-parameter", "Pass the closure directly or by reference.",
                                      parameter.m_Name);
            }
        }
    }
    return SemaBailKind::None;
}

// R4-14 s3: a requirement's `from` names follow the module-fn rules (each a
// distinct borrowed parameter); unchecked, an unknown name silently fell back
// to the receiver.
auto CheckRequirementSources(Source& source, const Interface& interface, const Function& r,
                             const RequirementParts& requirementParts) -> SemaBailKind
{
    if (r.m_BorrowFrom.empty())
    {
        return SemaBailKind::None;
    }
    const auto k_Borrowed = [&](const Type& t)
    {
        const auto k_Found = requirementParts.find({&interface, &t});
        return t.ContainsBorrow() || (k_Found != requirementParts.end() && k_Found->second.ContainsBorrow());
    };
    std::vector<size_t> seen;

    const auto k_CheckName = [&](const std::string& name) -> SemaBailKind
    {
        std::optional<size_t> index;
        for (size_t i = 0; i < r.m_Parameters.size(); ++i)
        {
            if (r.m_Parameters[i].m_Name == name)
            {
                index = i;
                break;
            }
        }
        if (!index || !k_Borrowed(r.m_Parameters[*index].m_Type))
        {
            return RecordRuleStop(source, DiagnosticRules::k_BorrowInvalidInput, r.m_Span,
                                  "'from' must name a borrowed input", "declare-source",
                                  "Name a borrowed parameter that can supply the returned reference.", name,
                                  {{"declaration", index ? r.m_Parameters[*index].m_Span : Span{},
                                    "this parameter does not carry a borrow"}});
        }
        if (std::find(seen.begin(), seen.end(), *index) != seen.end())
        {
            return RecordRuleStop(source, DiagnosticRules::k_BorrowDuplicateInput, r.m_Span,
                                  "'from' names an input more than once", "declare-source",
                                  "List each borrowed input only once.", name,
                                  {{"declaration", r.m_Parameters[*index].m_Span, "this input was already listed"}});
        }
        seen.push_back(*index);
        return SemaBailKind::None;
    };
    if (const auto k_Bail = k_CheckName(r.m_BorrowFrom); k_Bail != SemaBailKind::None)
    {
        return k_Bail;
    }
    for (const auto& name : r.m_BorrowFromMore)
    {
        if (const auto k_Bail = k_CheckName(name); k_Bail != SemaBailKind::None)
        {
            return k_Bail;
        }
    }
    return SemaBailKind::None;
}

// DF.3b (D124): whether `t` names `Self.X` for an associated type X declared
// `ref type`.
auto MentionsRefAssociated(const Interface& interface, const Type& t) -> bool
{
    if (t.m_Form == Type::Form::Named && t.m_Name.StartsWith("Self."))
    {
        const auto k_Name = t.m_Name.Str().substr(5);
        return std::ranges::any_of(interface.m_Types,
                                   [&](const auto& a)
                                   {
                                       return a.m_Name == k_Name && a.m_Ref;
                                   });
    }
    return (t.m_Element && MentionsRefAssociated(interface, *t.m_Element)) ||
           (t.m_Error && MentionsRefAssociated(interface, *t.m_Error));
}
// DF.3b (D124, K15): a result typed `Self.X` (X ref) depends on the loans the
// `self` value holds, never on the call's receiver borrow: the impl must name a
// field (`from self.rest`); `from self` (explicit or default) would lend the
// receiver (E0204).

auto CheckLendingImplementation(Source& source, const Interface& interface, const Function& r, const Function& f)
    -> SemaBailKind
{
    if (!MentionsRefAssociated(interface, r.m_Result) || !f.m_Result.ContainsBorrow())
    {
        return SemaBailKind::None;
    }
    if (f.m_AssociatedSyntax || !HasSelfParameter(f.m_Parameters) || f.m_BorrowFrom != "self" ||
        f.m_BorrowFromFields.empty() || !f.m_BorrowFromMore.empty())
    {
        return RecordRuleStop(source, DiagnosticRules::k_BorrowLendingImplementation, f.m_Span,
                              "a `ref type` result borrows only the loans `self` holds, not `self` "
                              "itself (a lending impl); write `from self.field` naming a borrowed "
                              "field",
                              "declare-source", "Name the borrowed field that supplies this result.", f.m_BorrowFrom);
    }
    return SemaBailKind::None;
}
// DF.3b (D124): a generic body ties a bound call's `I.X` result (X ref) to the
// receiver, so the requirement itself must name the receiver as the source
// (default or `from self`, no `from a, b`); otherwise an impl `from self.m`
// would be called as if it borrowed a key (E0204).
auto CheckLendingRequirement(Source& source, const Interface& interface, const Function& r) -> SemaBailKind
{
    if (!MentionsRefAssociated(interface, r.m_Result))
    {
        return SemaBailKind::None;
    }
    const bool k_Receiver = !r.m_AssociatedSyntax && HasSelfParameter(r.m_Parameters);
    if (!k_Receiver || (!r.m_BorrowFrom.empty() && r.m_BorrowFrom != "self") || !r.m_BorrowFromMore.empty())
    {
        return RecordRuleStop(source, DiagnosticRules::k_BorrowLendingRequirement, r.m_Span,
                              "a requirement whose result names a `ref type` borrows the receiver: "
                              "take `self` and write no `from` (or `from self`)",
                              "declare-source", "Take a receiver and tie the result to it.", r.m_BorrowFrom);
    }
    return SemaBailKind::None;
}

} // namespace Agni
