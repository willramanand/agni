#include "sema/passes/ResultBorrows.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "language/BuiltinRoles.hpp"
#include "model/BorrowTraits.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "sema/body/borrowed_results.h"
#include "sema/receiver_view.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

auto ResolveResultBorrows(const Program& program, Source& sourceFile, Function& f,
                          ContractRole contract) -> SemaBailKind
{
    const auto fail_rule = [&](diagnostic_rules::Rule rule, Span span, std::string message, std::string operation,
                               std::string note, std::string place = {},
                               std::initializer_list<diagnostic_rules::LocalOrigin> origins = {}) -> SemaBailKind
    {
        auto d = diagnostic_rules::error(sourceFile, rule, span, std::move(message), std::move(operation),
                                         std::move(note));
        auto& facts = *d.m_Facts;
        facts.m_Place = std::move(place);
        for (const auto& item : origins)
        {
            if (item.span.m_Start < item.span.m_End && item.span.m_End <= sourceFile.m_Text.size())
            {
                facts.m_Origin.push_back({item.role, sourceFile.Locate(item.span), item.message});
            }
        }
        return RecordStop(sourceFile, std::move(d));
    };
    resolve_receiver_view(sourceFile, program, f);
    if (HasThreadBail())
    {
        return CurrentThreadBail();
    }
    if (f.async_function && !f.result.contains_borrow() && f.borrow_from.empty())
    {
        // R9 step 5 (D1088): a call's operation carries the loans of every
        // borrowed argument (async_operation makes it a ref struct).
        auto more = std::make_shared<std::vector<size_t>>();
        for (size_t i = 0; i < f.parameters.size(); ++i)
        {
            if (!f.parameters[i].type.contains_borrow())
            {
                continue;
            }
            if (!f.borrow_source)
            {
                f.borrow_source = i;
            }
            else
            {
                more->push_back(i);
            }
        }
        if (!more->empty())
        {
            f.borrow_sources_more = std::move(more);
        }
        return SemaBailKind::None;
    }
    if (!f.result.contains_borrow())
    {
        if (!f.borrow_from.empty())
        {
            return fail_rule(diagnostic_rules::borrow_source_without_borrow, f.span,
                             "'from' requires a borrowed result", "declare-source",
                             "Remove the `from` clause when the result owns its data.", f.borrow_from);
        }
        return SemaBailKind::None;
    }
    if (f.closure &&
        (f.borrow_from == "self" || std::ranges::find(f.borrow_from_more, "self") != f.borrow_from_more.end() ||
         std::ranges::any_of(f.parameters,
                             [](const Parameter& p)
                             {
                                 return p.type.form == Type::Named && p.type.name.empty();
                             })))
    {
        return SemaBailKind::None; // `$env` / omitted params are resolved in closure_value /
                                    // infer_closure.
    }
    if (f.borrow_from.empty() &&
        ((program.builtin_family(f) == BuiltinFamily::Meta &&
          (f.name == "Field.annotation" || f.name == "Variant.annotation" || f.name == "Method.annotation" ||
           f.name == "Method.as_fn" || f.name == "Type.annotation" || f.name == "annotation")) ||
         (program.builtin_family(f) == BuiltinFamily::Reflect &&
          (f.name == "reflect_field_annotation" || f.name == "reflect_type_annotation" ||
           f.name == "reflect_variant_annotation" || f.name == "fn_annotation")) ||
         program.reflect_role(f) == ReflectRole::Annotation ||
         program.reflect_role(f) == ReflectRole::VariantAnnotation))
    {
        // UA.6: static meta / reflect annotations carry no borrow from `&self`.
        f.borrow_source.reset();
        return SemaBailKind::None;
    }
    if (!f.borrow_from.empty())
    {
        for (size_t i = 0; i < f.parameters.size(); ++i)
        {
            if (f.parameters[i].name == f.borrow_from)
            {
                f.borrow_source = i;
                break;
            }
        }
        if (!f.borrow_source || !f.parameters[*f.borrow_source].type.contains_borrow())
        {
            return fail_rule(diagnostic_rules::borrow_invalid_input, f.span, "'from' must name a borrowed input",
                             "declare-source", "Name a borrowed parameter that can supply the returned reference.",
                             f.borrow_from,
                             {{"declaration", f.borrow_source ? f.parameters[*f.borrow_source].span : Span{},
                               "this parameter does not carry a borrow"}});
        }
        // R4-14 (D949): further listed inputs; each a distinct borrowed one.
        if (!f.borrow_from_more.empty())
        {
            auto more = std::make_shared<std::vector<size_t>>();
            for (const auto& name : f.borrow_from_more)
            {
                std::optional<size_t> index;
                for (size_t i = 0; i < f.parameters.size(); ++i)
                {
                    if (f.parameters[i].name == name)
                    {
                        index = i;
                        break;
                    }
                }
                if (!index || !f.parameters[*index].type.contains_borrow())
                {
                    return fail_rule(diagnostic_rules::borrow_invalid_input, f.span,
                                     "'from' must name a borrowed input", "declare-source",
                                     "Name a borrowed parameter that can supply the returned "
                                     "reference.",
                                     name,
                                     {{"declaration", index ? f.parameters[*index].span : Span{},
                                       "this parameter does not carry a borrow"}});
                }
                if (*index == *f.borrow_source || std::find(more->begin(), more->end(), *index) != more->end())
                {
                    return fail_rule(
                        diagnostic_rules::borrow_duplicate_input, f.span, "'from' names an input more than once",
                        "declare-source", "List each borrowed input only once.", name,
                        {{"declaration", f.parameters[*index].span, "this input was already listed"}});
                }
                more->push_back(*index);
            }
            f.borrow_sources_more = std::move(more);
        }
        // R4b b7: `from p.field` names the loans a ref struct field carries;
        // a mutable result needs an exclusive outer path and field.
        Type source = f.parameters[*f.borrow_source].type;
        bool exclusive = true;
        if (!f.borrow_from_fields.empty() && source.reference())
        {
            exclusive = source.form == Type::MutableReference;
            source = *source.element;
        }
        f.borrow_field.clear();
        for (const auto& name : f.borrow_from_fields)
        {
            const auto found = program.structures->find(source.name.str());
            const Field* field = nullptr;
            if (source.ref_struct() && found != program.structures->end())
            {
                const auto& fields = found->second->fields;
                for (size_t i = 0; i < fields.size(); ++i)
                {
                    if (fields[i].name == name)
                    {
                        f.borrow_field.push_back(i);
                        field = &fields[i];
                    }
                }
            }
            if (!field)
            {
                return fail_rule(
                    diagnostic_rules::borrow_invalid_field, f.span,
                    "'from' field '" + name + "' is not a ref struct field", "declare-source",
                    "Name a field on the borrowed input that carries the result.", name,
                    {{"contract", f.parameters[*f.borrow_source].span, "the source path starts at this parameter"}});
            }
            source = field->type;
        }
        if (!f.borrow_from_fields.empty())
        {
            if (!source.contains_borrow())
            {
                return fail_rule(
                    diagnostic_rules::borrow_unborrowed_field, f.span, "'from' must name a borrowed field",
                    "declare-source", "Choose a field that carries a borrow.", f.borrow_from_fields.back(),
                    {{"contract", f.parameters[*f.borrow_source].span, "the source path starts at this parameter"}});
            }
            if (f.result.contains_mutable_borrow() && (!exclusive || !source.contains_mutable_borrow()))
            {
                return fail_rule(
                    diagnostic_rules::borrow_exclusive_input, f.span,
                    "a mutable returned borrow requires an exclusive input", "declare-result",
                    "Return a shared view for read-only access or borrow from an "
                    "exclusive input.",
                    f.borrow_from,
                    {{"contract", f.parameters[*f.borrow_source].span, "the source path starts at this parameter"}});
            }
        }
    }
    else if (f.receiver && f.parameters[0].type.contains_borrow())
    {
        f.borrow_source = 0;
    }
    else
    {
        // L-OWN.7 (D2.3): omitted `from` on non-receiver functions defaults to
        // the union of all borrowed inputs; explicit `from` narrows.
        std::vector<size_t> more;
        for (size_t i = 0; i < f.parameters.size(); ++i)
        {
            if (f.parameters[i].type.contains_borrow())
            {
                if (!f.borrow_source)
                {
                    f.borrow_source = i;
                }
                else
                {
                    more.push_back(i);
                }
            }
        }
        if (!more.empty())
        {
            f.borrow_sources_more = std::make_shared<const std::vector<size_t>>(std::move(more));
        }
        if (!f.borrow_source && (static_text_result(f.result) ||
                                 (contract == ContractRole::StaticEmptySlice &&
                                  f.result.form == Type::SharedReference && f.result.slice()) ||
                                 (program.builtin_family(f) == BuiltinFamily::Meta && f.name == "Field.default")))
        {
            // D776: no borrowed input -> only static text (or Field.default
            // constants) can be returned.
            return SemaBailKind::None;
        }
        if (!f.borrow_source)
        {
            return fail_rule(diagnostic_rules::borrow_missing_input, f.span,
                             "a returned borrow requires a borrowed input", "declare-result",
                             "Return an owned value or borrow from an input that lives long "
                             "enough.");
        }
    }
    // LC5 (D838 / D1034 / H9.2): sealed capabilities driven by ContractRole.
    f.fresh_loan = contract == ContractRole::FreshLoan && f.borrow_from.empty() && !f.parameters.empty() &&
                   f.parameters[0].type.form == Type::SharedReference;
    f.carried_view = contract == ContractRole::CarriedView && f.receiver && !f.parameters.empty() &&
                     f.parameters[0].type.form == Type::SharedReference;
    f.foreign_symbol = contract == ContractRole::ForeignSymbol;
    // SA.12 (D-C314 rule 4): `fn r<ref T>(d: &mut T, ..): T from d` returns a
    // `T` the callee held: the loans `*d` held plus those the call stores.
    if (f.store_into && f.borrow_field.empty() && !f.borrow_sources_more && f.result.form == Type::Parameter)
    {
        for (const auto& entry : *f.store_into)
        {
            f.store_result = f.store_result || (entry.exact && entry.dest == *f.borrow_source &&
                                                f.parameters[entry.dest].type.element->name == f.result.name);
        }
    }
    // R4-14 (D949): with `from a, b`, any listed exclusive input will do.
    if (f.borrow_from_fields.empty())
    {
        bool exclusive_source = f.parameters[*f.borrow_source].type.contains_mutable_borrow();
        if (f.borrow_sources_more)
        {
            for (const size_t i : *f.borrow_sources_more)
            {
                exclusive_source = exclusive_source || f.parameters[i].type.contains_mutable_borrow();
            }
        }
        if (f.result.contains_mutable_borrow() && !f.fresh_loan && !f.carried_view && !exclusive_source)
        {
            return fail_rule(
                diagnostic_rules::borrow_exclusive_input, f.span,
                "a mutable returned borrow requires an exclusive input", "declare-result",
                "Return a shared view for read-only access or borrow from an "
                "exclusive input.",
                f.parameters[*f.borrow_source].name,
                {{"contract", f.parameters[*f.borrow_source].span, "the result borrows from this input"}});
        }
    }
    return SemaBailKind::None;
}

} // namespace Agni
