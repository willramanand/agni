#include "sema/passes/ResultBorrows.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "DiagnosticRules.hpp"
#include "language/BuiltinRoles.hpp"
#include "model/BorrowTraits.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "sema/body/BorrowedResults.hpp"
#include "sema/ReceiverKind.hpp"
#include "sema/ReceiverView.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
// Returns true when `t` exposes a mutable borrow directly by value (including
// `&mut`, ref structs containing `&mut`, `<ref T>` returned by value, and
// interface types carrying mutable borrows), while treating a top-level shared
// `&T` view as non-direct so FR-26 (`fn Holder<ref T>.value(&self): &T`) is
// checked at instantiation rather than rejected on `&self`.
auto HasDirectMutableReference(const Type& t) -> bool
{
    switch (t.m_Form)
    {
    case Type::Form::MutableReference:
        return true;
    case Type::Form::SharedReference:
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
    case Type::Form::FnPointer:
        return false;
    case Type::Form::Named:
    case Type::Form::Parameter:
    case Type::Form::Interface:
        return t.ContainsMutableBorrow();
    case Type::Form::Tuple:
        return t.m_Params && std::ranges::any_of(*t.m_Params, HasDirectMutableReference);
    case Type::Form::Optional:
    case Type::Form::Owner:
    case Type::Form::Array:
        return t.m_Element && HasDirectMutableReference(*t.m_Element);
    case Type::Form::Result:
        return (t.m_Element && HasDirectMutableReference(*t.m_Element)) ||
               (t.m_Error && HasDirectMutableReference(*t.m_Error));
    }
    return false;
}
} // namespace

auto ResolveResultBorrows(const Program& program, Source& sourceFile, Function& f, ContractRole contract)
    -> SemaBailKind
{
    const auto k_FailRule = [&](DiagnosticRules::Rule rule, Span span, const std::string& message,
                                const std::string& operation, const std::string& note, std::string place = {},
                                std::initializer_list<DiagnosticRules::LocalOrigin> origins = {}) -> SemaBailKind
    {
        auto d = DiagnosticRules::Error(sourceFile, rule, span, message, operation, note);
        auto& facts = *d.m_Facts;
        facts.m_Place = std::move(place);
        for (const auto& item : origins)
        {
            if (item.m_Span.m_Start < item.m_Span.m_End && item.m_Span.m_End <= sourceFile.m_Text.size())
            {
                facts.m_Origin.push_back({item.m_Role, sourceFile.Locate(item.m_Span), item.m_Message});
            }
        }
        return RecordStop(sourceFile, std::move(d));
    };
    ResolveReceiverView(sourceFile, program, f);
    if (HasThreadBail())
    {
        return CurrentThreadBail();
    }
    if (f.m_AsyncFunction && !f.m_Result.ContainsBorrow() && f.m_BorrowFrom.empty())
    {
        // R9 step 5 (D1088): a call's operation carries the loans of every
        // borrowed argument (async_operation makes it a ref struct).
        auto more = std::make_shared<std::vector<size_t>>();
        for (size_t i = 0; i < f.m_Parameters.size(); ++i)
        {
            if (!f.m_Parameters[i].m_Type.ContainsBorrow())
            {
                continue;
            }
            if (!f.m_BorrowSource)
            {
                f.m_BorrowSource = i;
            }
            else
            {
                more->push_back(i);
            }
        }
        if (!more->empty())
        {
            f.m_BorrowSourcesMore = std::move(more);
        }
        return SemaBailKind::None;
    }
    if (!f.m_Result.ContainsBorrow())
    {
        if (!f.m_BorrowFrom.empty())
        {
            return k_FailRule(DiagnosticRules::k_BorrowSourceWithoutBorrow, f.m_Span,
                              "'from' requires a borrowed result", "declare-source",
                              "Remove the `from` clause when the result owns its data.", f.m_BorrowFrom);
        }
        return SemaBailKind::None;
    }
    if (f.m_Closure &&
        (f.m_BorrowFrom == "self" || std::ranges::find(f.m_BorrowFromMore, "self") != f.m_BorrowFromMore.end() ||
         std::ranges::any_of(f.m_Parameters,
                             [](const Parameter& p)
                             {
                                 return p.m_Type.m_Form == Type::Form::Named && p.m_Type.m_Name.Empty();
                             })))
    {
        return SemaBailKind::None; // `$env` / omitted params are resolved in closure_value /
                                   // infer_closure.
    }
    if (f.m_BorrowFrom.empty() &&
        ((program.BuiltinFamily(f) == BuiltinFamily::Meta &&
          (f.m_Name == "Field.annotation" || f.m_Name == "Variant.annotation" || f.m_Name == "Method.annotation" ||
           f.m_Name == "Method.as_fn" || f.m_Name == "Type.annotation" || f.m_Name == "annotation")) ||
         (program.BuiltinFamily(f) == BuiltinFamily::Reflect &&
          (f.m_Name == "reflect_field_annotation" || f.m_Name == "reflect_type_annotation" ||
           f.m_Name == "reflect_variant_annotation" || f.m_Name == "fn_annotation")) ||
         program.ReflectRole(f) == ReflectRole::Annotation || program.ReflectRole(f) == ReflectRole::VariantAnnotation))
    {
        // UA.6: static meta / reflect annotations carry no borrow from `&self`.
        f.m_BorrowSource.reset();
        return SemaBailKind::None;
    }
    if (!f.m_BorrowFrom.empty())
    {
        for (size_t i = 0; i < f.m_Parameters.size(); ++i)
        {
            if (f.m_Parameters[i].m_Name == f.m_BorrowFrom)
            {
                f.m_BorrowSource = i;
                break;
            }
        }
        if (!f.m_BorrowSource || !f.m_Parameters[*f.m_BorrowSource].m_Type.ContainsBorrow())
        {
            return k_FailRule(DiagnosticRules::k_BorrowInvalidInput, f.m_Span, "'from' must name a borrowed input",
                              "declare-source", "Name a borrowed parameter that can supply the returned reference.",
                              f.m_BorrowFrom,
                              {{"declaration", f.m_BorrowSource ? f.m_Parameters[*f.m_BorrowSource].m_Span : Span{},
                                "this parameter does not carry a borrow"}});
        }
        // R4-14 (D949): further listed inputs; each a distinct borrowed one.
        if (!f.m_BorrowFromMore.empty())
        {
            auto more = std::make_shared<std::vector<size_t>>();
            for (const auto& name : f.m_BorrowFromMore)
            {
                std::optional<size_t> index;
                for (size_t i = 0; i < f.m_Parameters.size(); ++i)
                {
                    if (f.m_Parameters[i].m_Name == name)
                    {
                        index = i;
                        break;
                    }
                }
                if (!index || !f.m_Parameters[*index].m_Type.ContainsBorrow())
                {
                    return k_FailRule(DiagnosticRules::k_BorrowInvalidInput, f.m_Span,
                                      "'from' must name a borrowed input", "declare-source",
                                      "Name a borrowed parameter that can supply the returned "
                                      "reference.",
                                      name,
                                      {{"declaration", index ? f.m_Parameters[*index].m_Span : Span{},
                                        "this parameter does not carry a borrow"}});
                }
                if (*index == *f.m_BorrowSource || std::find(more->begin(), more->end(), *index) != more->end())
                {
                    return k_FailRule(
                        DiagnosticRules::k_BorrowDuplicateInput, f.m_Span, "'from' names an input more than once",
                        "declare-source", "List each borrowed input only once.", name,
                        {{"declaration", f.m_Parameters[*index].m_Span, "this input was already listed"}});
                }
                more->push_back(*index);
            }
            f.m_BorrowSourcesMore = std::move(more);
        }
        // R4b b7: `from p.field` names the loans a ref struct field carries;
        // a mutable result needs an exclusive outer path and field.
        Type source = f.m_Parameters[*f.m_BorrowSource].m_Type;
        bool exclusive = true;
        if (!f.m_BorrowFromFields.empty() && source.Reference())
        {
            exclusive = source.m_Form == Type::Form::MutableReference;
            source = *source.m_Element;
        }
        f.m_BorrowField.clear();
        for (const auto& name : f.m_BorrowFromFields)
        {
            const auto k_Found = program.m_Structures->find(source.m_Name.Str());
            const Field* field = nullptr;
            if (source.RefStruct() && k_Found != program.m_Structures->end())
            {
                const auto& fields = k_Found->second->m_Fields;
                for (size_t i = 0; i < fields.size(); ++i)
                {
                    if (fields[i].m_Name == name)
                    {
                        f.m_BorrowField.push_back(i);
                        field = &fields[i];
                    }
                }
            }
            if (!field)
            {
                return k_FailRule(DiagnosticRules::k_BorrowInvalidField, f.m_Span,
                                  "'from' field '" + name + "' is not a ref struct field", "declare-source",
                                  "Name a field on the borrowed input that carries the result.", name,
                                  {{"contract", f.m_Parameters[*f.m_BorrowSource].m_Span,
                                    "the source path starts at this parameter"}});
            }
            source = field->m_Type;
        }
        if (!f.m_BorrowFromFields.empty())
        {
            if (!source.ContainsBorrow())
            {
                return k_FailRule(DiagnosticRules::k_BorrowUnborrowedField, f.m_Span,
                                  "'from' must name a borrowed field", "declare-source",
                                  "Choose a field that carries a borrow.", f.m_BorrowFromFields.back(),
                                  {{"contract", f.m_Parameters[*f.m_BorrowSource].m_Span,
                                    "the source path starts at this parameter"}});
            }
            if (f.m_Result.ContainsMutableBorrow() && (!exclusive || !source.ContainsMutableBorrow()))
            {
                return k_FailRule(DiagnosticRules::k_BorrowExclusiveInput, f.m_Span,
                                  "a mutable returned borrow requires an exclusive input", "declare-result",
                                  "Return a shared view for read-only access or borrow from an "
                                  "exclusive input.",
                                  f.m_BorrowFrom,
                                  {{"contract", f.m_Parameters[*f.m_BorrowSource].m_Span,
                                    "the source path starts at this parameter"}});
            }
        }
    }
    else if (f.m_Receiver && f.m_Parameters[0].m_Type.ContainsBorrow())
    {
        f.m_BorrowSource = 0;
    }
    else
    {
        // L-OWN.7 (D2.3): omitted `from` on non-receiver functions defaults to
        // the union of all borrowed inputs; explicit `from` narrows.
        std::vector<size_t> more;
        for (size_t i = 0; i < f.m_Parameters.size(); ++i)
        {
            if (f.m_Parameters[i].m_Type.ContainsBorrow())
            {
                if (!f.m_BorrowSource)
                {
                    f.m_BorrowSource = i;
                }
                else
                {
                    more.push_back(i);
                }
            }
        }
        if (!more.empty())
        {
            f.m_BorrowSourcesMore = std::make_shared<const std::vector<size_t>>(std::move(more));
        }
        if (!f.m_BorrowSource && (StaticTextResult(f.m_Result) ||
                                  (contract == ContractRole::StaticEmptySlice &&
                                   f.m_Result.m_Form == Type::Form::SharedReference && f.m_Result.Slice()) ||
                                  (program.BuiltinFamily(f) == BuiltinFamily::Meta && f.m_Name == "Field.default")))
        {
            // D776: no borrowed input -> only static text (or Field.default
            // constants) can be returned.
            return SemaBailKind::None;
        }
        if (!f.m_BorrowSource)
        {
            return k_FailRule(DiagnosticRules::k_BorrowMissingInput, f.m_Span,
                              "a returned borrow requires a borrowed input", "declare-result",
                              "Return an owned value or borrow from an input that lives long "
                              "enough.");
        }
    }
    // LC5 (D838 / D1034 / H9.2): sealed capabilities driven by ContractRole.
    f.m_FreshLoan = contract == ContractRole::FreshLoan && f.m_BorrowFrom.empty() && !f.m_Parameters.empty() &&
                    f.m_Parameters[0].m_Type.m_Form == Type::Form::SharedReference;
    f.m_CarriedView = contract == ContractRole::CarriedView && f.m_Receiver &&
                      ClassifyReceiverMode(f.m_Parameters, false) == ReceiverMode::Shared;
    f.m_ForeignSymbol = contract == ContractRole::ForeignSymbol;
    // SA.12 (D-C314 rule 4): `fn r<ref T>(d: &mut T, ..): T from d` returns a
    // `T` the callee held: the loans `*d` held plus those the call stores.
    if (f.m_StoreInto && f.m_BorrowField.empty() && !f.m_BorrowSourcesMore &&
        f.m_Result.m_Form == Type::Form::Parameter)
    {
        for (const auto& entry : *f.m_StoreInto)
        {
            f.m_StoreResult =
                f.m_StoreResult || (entry.m_Exact && entry.m_Dest == *f.m_BorrowSource &&
                                    f.m_Parameters[entry.m_Dest].m_Type.m_Element->m_Name == f.m_Result.m_Name);
        }
    }
    // R4-14 (D949): with `from a, b`, any listed exclusive input will do.
    if (f.m_BorrowFromFields.empty())
    {
        const bool k_DirectMut = HasDirectMutableReference(f.m_Result);
        const auto k_Exclusive = [&](size_t index) -> bool
        {
            const Type& t = f.m_Parameters[index].m_Type;
            return t.ContainsMutableBorrow() && (!k_DirectMut || t.m_Form != Type::Form::SharedReference);
        };
        bool exclusiveSource = k_Exclusive(*f.m_BorrowSource);
        if (f.m_BorrowSourcesMore)
        {
            for (const size_t k_I : *f.m_BorrowSourcesMore)
            {
                exclusiveSource = exclusiveSource || k_Exclusive(k_I);
            }
        }
        const bool k_NeedsExclusive =
            k_DirectMut || (f.m_Result.ContainsMutableBorrow() &&
                            !(f.m_Result.m_Form == Type::Form::SharedReference && f.m_Result.m_Element &&
                              f.m_Result.m_Element->m_Form == Type::Form::Parameter));
        if (k_NeedsExclusive && !f.m_FreshLoan && !f.m_CarriedView && !exclusiveSource)
        {
            return k_FailRule(
                DiagnosticRules::k_BorrowExclusiveInput, f.m_Span,
                "a mutable returned borrow requires an exclusive input", "declare-result",
                "Return a shared view for read-only access or borrow from an "
                "exclusive input.",
                f.m_Parameters[*f.m_BorrowSource].m_Name,
                {{"contract", f.m_Parameters[*f.m_BorrowSource].m_Span, "the result borrows from this input"}});
        }
    }
    return SemaBailKind::None;
}

} // namespace Agni
