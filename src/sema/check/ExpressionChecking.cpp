#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni {

// Every value borrow analysis and lowering track spends its result positions here.
void Checker::expression(E& e, ExpectedType expected, ExpectedType callback_result) {
    expression_value(e, expected, callback_result);
    if (aborted()) {
        return;
    }
    ChargeValueResults(program, s, e->type, e->span);
}
void Checker::expression_value(E& e, ExpectedType expected, ExpectedType callback_result) {
    if (e->prechecked) {
        allow_unsized = false;
        allow_index_widening = false;
        return;
    }
    const bool index_widening = allow_index_widening;
    allow_index_widening = false;
    if ((e->kind == Expr::MethodCall || e->kind == Expr::Call) && !e->args.empty() &&
        interpolation_handler(e)) {
        if (aborted()) {
            return;
        }
        expression_value(e, expected);
        return;
    }
    if (aborted()) {
        return;
    }
    invalidate_hint(e.get());
    const bool unsized_allowed = allow_unsized;
    allow_unsized = false;
    validate_qualification(e);
    if (aborted()) {
        return;
    }
    expand_name(e);
    const Type* constructor_context = expected ? &*expected : nullptr;
    while (constructor_context && constructor_context->form == Type::Optional) {
        constructor_context = constructor_context->element.get();
    }
    if (e->kind == Expr::Call && (e->text == "ok" || e->text == "err") &&
        (!functions.contains(e->text) ||
         (constructor_context && constructor_context->form == Type::Result))) {
        if (!constructor_context || constructor_context->form != Type::Result) {
            fail_nonthrowing(s, "E0102",
                             "ok/err constructors require an expected Result<T, E> type", e->span);
            return;
        }
        bool ok = e->text == "ok";
        size_t count = ok && constructor_context->element->name == "void" ? 0 : 1;
        if (e->args.size() != count) {
            fail_nonthrowing(s, "E0102", "incorrect result constructor payload count", e->span);
            return;
        }
        e->kind = Expr::Variant;
        e->text = ok ? ".ok" : ".err";
        e->field_names.assign(count, "payload");
        e->result_constructor = true;
    }
    // An expected `E?` wraps below: the constant is checked against E there (HX1.5).
    if ((e->kind == Expr::Name || (e->kind == Expr::Variant && e->args.empty())) &&
        !(expected && expected->form == Type::Optional) && c_enum_constant(e, expected)) {
        if (aborted()) {
            return;
        }
        // R6a.7 slice 3: `Status.ok` / `.ok` against an expected c enum
        if (expected) {
            coerce(e, *expected);
        }
        return;
    }
    if (aborted()) {
        return;
    }
    const Enumeration* declared_variant =
        e->kind == Expr::Initializer ? bare_generic_variant(*e) : nullptr;
    if (declared_variant) {
        e->kind = Expr::Variant; // D485: the Variant case infers or takes `expected`
    } else if (e->kind == Expr::Name || e->kind == Expr::Initializer) {
        auto resolved = variant_named(e->text, e->span, expected, e.get());
        if (aborted()) {
            return;
        }
        if (resolved) {
            declared_variant = resolved->first;
            e->kind = Expr::Variant;
        }
    }
    // Presence is contextual: a fresh/copyable payload can initialize its optional type.
    // Existing optionals retain their identity rather than being silently unwrapped or widened.
    if (expected && expected->form == Type::Optional && e->kind != Expr::Null &&
        e->kind != Expr::Match) {
        auto natural = hint(e);
        if (aborted()) {
            return;
        }
        const bool bare_param = !natural && returns_bare_parameter(e);
        if (aborted()) {
            return;
        }
        if ((!natural && !bare_param) ||
            (natural && natural->form != Type::Optional) ||
            (natural && *natural == *expected->element)) {
            expression(e, *expected->element);
            if (aborted()) {
                return;
            }
            auto present = make_expr();
            present->kind = Expr::Present;
            present->span = e->span;
            present->type = *expected;
            present->args.push_back(std::move(e));
            e = std::move(present);
            return;
        }
    }
    switch (e->kind) {
    case Expr::Await: {
        await_expression(e);
        break;
    }
    case Expr::Try: {
        if (defer_depth > 0) {
            fail_nonthrowing(s, "E0303", "`try` cannot leave a `defer`", e->span);
            return;
        }
        if (result.form != Type::Result) {
            reject_try(diagnostic_rules::try_contract, *e,
                       "try requires an enclosing fallible function with the same error type",
                       "Handle the result locally or review the enclosing failure contract.");
            return;
        }
        if (e->args[0]->kind == Expr::Call &&
            (e->args[0]->text == "ok" || e->args[0]->text == "err")) {
            auto target = Type::result(expected.value_or(*result.element), *result.error);
            target = ResolveType(program, unit, target, e->span);
            if (aborted()) {
                return;
            }
            expression(e->args[0], target);
        } else if (e->args[0]->kind == Expr::New) {
            // RF1.l (spec 6): `try new T { .. }` = the fallible `new`, whose operand is
            // `own T fails AllocError` (out of memory -> `AllocError.out_of_memory`).
            e->args[0]->text = "try";
            expression(e->args[0]);
        } else {
            expression(e->args[0]);
        }
        if (aborted()) {
            return;
        }
        if (e->args[0]->type.form != Type::Result) {
            reject_try(diagnostic_rules::try_operand, *e,
                       "try requires exactly the enclosing function's error type",
                       "Use the value directly. Only a Result can propagate a failure.",
                       e->args[0].get());
            return;
        }
        if (e->text == "$return") {
            // wrap_return inserts this try even for a void success payload.
            move_return_value(e->args[0]);
            if (aborted()) {
                return;
            }
        }
        e->wrap = -1;
        if (*e->args[0]->type.error != *result.error) {
            e->wrap = wrap_variant(*result.error, *e->args[0]->type.error, e->span);
            if (aborted()) {
                return;
            }
            if (e->wrap < 0) {
                reject_try(diagnostic_rules::try_mismatch, *e,
                           "try requires the enclosing function's error type or an error enum "
                           "variant that wraps it",
                           "Handle the error locally or review whether the enclosing error "
                           "should have an explicit `wraps` variant.",
                           e->args[0].get());
                return;
            }
        }
        e->type = *e->args[0]->type.element;
        break;
    }
    case Expr::Match:
        check_match(*e, expected, false);
        break;
    case Expr::ArrayLiteral: {
        if (expected && expected->simd()) {
            // H7.3 (spec SIMD rule 2): `let v: f32x4 = [1.0, 2.0, 3.0, 4.0];`, one value
            // per lane.
            if (e->args.size() != expected->length) {
                fail_nonthrowing(s, "E0102",
                                 "Simd literal has " + std::to_string(e->args.size()) +
                                     " lanes; expected " + std::to_string(expected->length),
                                 e->span);
                return;
            }
            for (auto& element : e->args) {
                expression(element, *expected->element);
                if (aborted()) {
                    return;
                }
            }
            e->type = *expected;
            break;
        }
        if (!expected || expected->form != Type::Array || expected->length == Type::unsized) {
            fail_nonthrowing(s, "E0102",
                             "an array literal requires an expected fixed array type T[N]",
                             e->span);
            return;
        }
        if (expected->length_expr || e->args.size() != expected->length) {
            fail_nonthrowing(s, "E0102",
                             "array literal has " + std::to_string(e->args.size()) +
                                 " elements; expected " +
                                 (expected->length_expr ? expected->length_text.Str()
                                                        : std::to_string(expected->length)),
                             e->span);
            return;
        }
        for (auto& element : e->args) {
            expression(element, *expected->element);
            if (aborted()) {
                return;
            }
        }
        e->type = *expected;
        break;
    }
    case Expr::ArrayRepeat: {
        if (!expected || expected->form != Type::Array || expected->length == Type::unsized) {
            fail_nonthrowing(s, "E0102",
                             "a repeat literal requires an expected fixed array type T[N]",
                             e->span);
            return;
        }
        const LocalNames locals = LocalBindingNames(scopes);
        const PlaceholderScope placeholder_scope;
        LengthFold count = [&] {
            AstArenaPauseGuard pause;
            return FoldLengthNode(program, unit, *e->count, &locals);
        }();
        if (aborted()) {
            return;
        }
        if (count.expr) {
            const std::string got_text = canonical_length_text(*count.expr);
            if (!expected->length_expr || got_text != expected->length_text) {
                fail_nonthrowing(s, "E0102",
                                 "repeat literal has length '" + got_text + "'; expected " +
                                     (expected->length_expr ? expected->length_text.Str()
                                                            : std::to_string(expected->length)),
                                 e->count->span);
                return;
            }
            e->count = to_shared_expr(std::move(count.expr));
        } else {
            if (count.value > Wide{INT64_MAX}) {
                fail_nonthrowing(s, "E0002",
                                 "array length exceeds 2^63 - 1 elements (64-bit signed index)",
                                 e->count->span);
                return;
            }
            if (expected->length_expr ||
                static_cast<uint64_t>(count.value) != expected->length) {
                fail_nonthrowing(s, "E0102",
                                 "repeat literal has " +
                                     std::to_string(static_cast<uint64_t>(count.value)) +
                                     " elements; expected " +
                                     (expected->length_expr ? expected->length_text.Str()
                                                            : std::to_string(expected->length)),
                                 e->count->span);
                return;
            }
        }
        // DF.1a: `[null; N]` fills each slot with a fresh `null` (no value is copied).
        if (!expected->element->copyable() &&
            !(repeat_in_static_or_const && !expected->element->needs_cleanup()) &&
            (expected->element->form != Type::Optional || e->args[0]->kind != Expr::Null)) {
            fail_nonthrowing(
                s, "E0102",
                "a repeat literal requires a copyable element type or the constant `null`",
                e->span);
            return;
        }
        expression(e->args[0], *expected->element);
        if (aborted()) {
            return;
        }
        e->type = *expected;
        break;
    }
    case Expr::Index: {
        if (e->range_index) {
            subslice(e, expected);
            break;
        }
        if (index_operator(e, expected)) {
            break; // c7 slice 4: `*a.index(i)` on a user type
        }
        if (aborted()) {
            return;
        }
        {
            PlaceMark base{place_operands, e->args[0].get()};
            array_base(e->args[0]);
        }
        if (aborted()) {
            return;
        }
        check_index_operand(e->args[1]);
        if (aborted()) {
            return;
        }
        const auto& base = e->args[0]->type;
        if (e->args[1]->constant && !base.length_expr && base.length != Type::unsized &&
            *e->args[1]->constant >= static_cast<Wide>(base.length)) {
            fail_nonthrowing(s, "E0501", "constant index is out of bounds for " + base.name,
                             e->args[1]->span);
            return;
        }
        e->type = *base.element;
        if (e->args[0]->packed_align != 0) {
            // H3.2a: an element of an array field of a packed record.
            const uint64_t natural = natural_alignment(e->type);
            e->packed_align = e->args[0]->packed_align < natural ? e->args[0]->packed_align : 0;
        }
        e->is_place = true;
        e->mutable_place = e->args[0]->mutable_place;
        raw_value_check(*e);
        break;
    }
    case Expr::Length:
        std::fputs("internal error: length expression checked twice\n", stderr);
        std::fflush(stderr);
        std::abort();
    case Expr::Subslice:
        std::fputs("internal error: slice expression checked twice\n", stderr);
        std::fflush(stderr);
        std::abort();
    case Expr::Variant: {
        if (expected && e->args.empty() && flag_literal(e, *expected)) {
            break;
        }
        if (aborted()) {
            return;
        }
        if (expected && expected->form == Type::Result && !e->result_constructor) {
            reject_mismatch(e, *expected, "results are constructed with ok(...) or err(...)",
                            true, declared_variant);
            return;
        }
        std::vector<bool> checked;
        std::optional<Type> instance = expected;
        if (auto inferred = infer_literal(e, expected, checked)) {
            instance = std::move(inferred); // D485: `Opt.some { v: 3 as u8 }`
        }
        if (aborted()) {
            return;
        }
        auto variant = variant_named(e->text, e->span, instance, e.get());
        if (aborted()) {
            return;
        }
        if (!variant) {
            fail_nonthrowing(s, "E0102", "unknown enum constructor", e->span);
            return;
        }
        e->type = variant->first->type;
        e->symbol = static_cast<int>(variant->second);
        {
            const Enumeration& base =
                variant->first->instance_of ? *variant->first->instance_of : *variant->first;
            if (!e->text.starts_with('.')) {
                if (const auto info = FindDeprecation(base.annotations)) {
                    EmitDeprecationWarning(program, unit, s, e->span, base.name, *info,
                                             &base);
                }
            }
            WarnVariantDeprecated(program, unit, s, *variant->first, variant->second, e->span);
        }
        links_.IndexVariant(e->text, e->span, *variant->first, variant->second);
        std::set<size_t> seen;
        for (size_t i = 0; i < e->args.size(); ++i) {
            auto [field, index] = variant_field(*variant->first, variant->second,
                                                e->field_names[i], e->args[i]->span);
            if (aborted() || !field) {
                return;
            }
            if (!seen.insert(index).second) {
                fail_nonthrowing(s, "E0101", "duplicate enum initializer field", e->args[i]->span);
                return;
            }
            e->field_indices.push_back(index);
            if (i < checked.size() && checked[i]) {
                coerce(e->args[i], field->type);
            } else {
                expression(e->args[i], field->type);
            }
            if (aborted()) {
                return;
            }
        }
        if (seen.size() != variant->first->variants[variant->second].fields.size()) {
            fail_nonthrowing(s, "E0103", "missing required enum payload field", e->span);
            return;
        }
        break;
    }
    case Expr::New: {
        const bool fallible = e->text == "try";
        if (e->args[0]->kind == Expr::Name && e->args[0]->text.starts_with("$closure")) {
            if (fallible) {
                fail_nonthrowing(s, "E0901", "`try new` of a closure is not supported yet",
                                 e->span);
                return;
            }
            boxed_closure(e, expected, callback_result);
            break;
        }
        validate_qualification(e->args[0]); // `new Pair<T> { .. }`: E0901 (R4c c1)
        if (aborted()) {
            return;
        }
        auto type = literal_type(*e->args[0], {});
        if (aborted()) {
            return;
        }
        expression(e->args[0], type);
        if (aborted()) {
            return;
        }
        // R4b b6 (spec 6): a ref struct's loans are scoped; never heap storage.
        if (e->args[0]->type.contains_ref_struct()) {
            auto diagnostic = diagnostic_rules::error(
                s, diagnostic_rules::storage_boxed_ref_struct, e->span,
                "a ref struct cannot be placed in owned storage (`new`)" +
                    BorrowedInstanceNote(program, e->args[0]->type),
                "allocate", "Store an owned value and borrow it locally when needed.");
            if (e->args[0]->span.m_Start < e->args[0]->span.m_End &&
                e->args[0]->span.m_End <= s.m_Text.size()) {
                diagnostic.m_Facts->m_Origin.push_back(
                    {"expression", s.Locate(e->args[0]->span), "this value carries a borrow"});
            }
            record_stop(s, std::move(diagnostic));
            return;
        }
        // DF.4a (D-C319): an owner drops its payload, so a linear one could only leak.
        if (e->args[0]->type.contains_linear()) {
            std::string message = "a linear value cannot be placed in owned storage (`new`)";
            message += LinearConsumeHint(program, e->args[0]->type);
            auto diagnostic = diagnostic_rules::error(
                s, diagnostic_rules::linear_storage, e->span, std::move(message), "allocate",
                "Keep this value outside owned storage and consume it explicitly.");
            if (e->args[0]->span.m_Start < e->args[0]->span.m_End &&
                e->args[0]->span.m_End <= s.m_Text.size()) {
                diagnostic.m_Facts->m_Origin.push_back(
                    {"expression", s.Locate(e->args[0]->span),
                     "this value carries a linear obligation"});
            }
            record_stop(s, std::move(diagnostic));
            return;
        }
        // R5.1a: `new` allocates at the payload's alignment (no over-alignment refusal).
        e->type = Type::compose(Type::Owner, std::move(type));
        if (fallible) {
            // args[1] = the `AllocError.out_of_memory` value the failure path returns.
            const auto* alloc_error = program.lang_enum(LangItem::AllocError);
            if (!alloc_error) {
                reject_try(
                    diagnostic_rules::try_allocation, *e,
                    "`try new` fails `AllocError`: `import std::memory::AllocError;`",
                    "Import std::memory::AllocError and check the enclosing failure contract.");
                return;
            }
            const Type error = alloc_error->type;
            auto failure = make_expr();
            failure->kind = Expr::Variant;
            failure->text = ".out_of_memory";
            failure->span = e->span;
            e->args.push_back(std::move(failure));
            expression(e->args[1], error);
            if (aborted()) {
                return;
            }
            e->type = Type::result(std::move(e->type), error);
        }
        break;
    }
    case Expr::PlaceValue:
        break;
    case Expr::Temporary:
        std::fputs("internal error: a receiver temporary was checked twice\n", stderr);
        std::fflush(stderr);
        std::abort();
    case Expr::Borrow:
        if (e->params_pack) {
            params_pack(e, expected);
            break;
        }
        if (e->args[0]->kind == Expr::Index && e->args[0]->range_index) {
            // L1 (D632): `&xs[a..b]` / `&mut xs[a..b]` is the view itself (`Slice` /
            // `SliceMut`), not a borrow of one.
            auto view = std::move(e->args[0]);
            view->span = e->span;
            const int access = e->text == "&mut" ? 1 : 0;
            e = std::move(view);
            subslice(e, expected, access);
            break;
        }
        allow_unsized = true;
        {
            PlaceMark operand{place_operands, e->args[0].get()};
            BorrowRoot borrow(borrowed_root, e->args[0].get());
            const auto& op_kind = e->args[0]->kind;
            std::optional<Type> operand_expected;
            if (e->text == "&" && expected && expected->form == Type::SharedReference &&
                expected->element && !expected->slice() &&
                (op_kind == Expr::Integer || op_kind == Expr::Float ||
                 op_kind == Expr::Boolean || op_kind == Expr::Null ||
                 op_kind == Expr::Variant || op_kind == Expr::Initializer ||
                 op_kind == Expr::ArrayLiteral || op_kind == Expr::ArrayRepeat ||
                 op_kind == Expr::Unary)) {
                operand_expected = *expected->element;
            }
            // A borrowed pointer or interface gives a concrete signature.
            // Otherwise keep the immediate generic bound's result, if any.
            if (expected && expected->reference() && expected->element &&
                expected->element->signature_leaf()) {
                callback_result = expected->element.get();
            }
            expression(e->args[0], operand_expected, callback_result);
        }
        allow_unsized = false;
        if (aborted()) {
            return;
        }
        // A fat closure owner has no addressable Fn payload. Leave the borrow on
        // the owner for fn_interface_coercion, even when the signatures match.
        if (expected && expected->reference() && e->args[0]->type.form == Type::Owner &&
            !is_owned_interface_type(e->args[0]->type) &&
            *expected->element == *e->args[0]->type.element) {
            dereference_one(e->args[0]);
            if (aborted()) {
                return;
            }
        }
        if (!e->args[0]->is_place) {
            if (e->text == "&" && e->args[0]->type.name != "void" &&
                e->args[0]->type.name != "never") {
                // DF.6b e8 (D-DF3): `&expr` on a value expression binds a statement temporary.
                auto temporary = make_expr();
                temporary->kind = Expr::Temporary;
                temporary->span = e->args[0]->span;
                temporary->type = e->args[0]->type;
                temporary->symbol = symbols_.FreshId(temporary->span);
                if (aborted() || temporary->symbol < 0) {
                    return;
                }
                temporary->is_place = true;
                temporary->args.push_back(std::move(e->args[0]));
                e->args[0] = std::move(temporary);
            } else {
                fail_nonthrowing(s, "E0106", "a borrow requires an addressable place", e->span);
                return;
            }
        }
        if (foreign_root(*e->args[0]) >= 0) {
            // Spec 14: no safe reference to foreign storage (its lifetime, aliasing and
            // synchronization are the C side's); a raw address is the explicit form.
            fail_nonthrowing(s, "E0601",
                             "a safe reference to C storage cannot be formed; take `&raw` / "
                             "`&raw mut` in an `unsafe { }` block",
                             e->span);
            return;
        }
        if (e->text == "&mut" && !e->args[0]->mutable_place && !mutable_index(*e->args[0])) {
            fail_nonthrowing(s, "E0104", "an exclusive borrow requires a mutable place", e->span);
            return;
        }
        refuse_packed_borrow(*e->args[0], "`" + e->text + "`");
        if (aborted()) {
            return;
        }
        e->type =
            Type::compose(e->text == "&mut" ? Type::MutableReference : Type::SharedReference,
                          e->args[0]->type);
        // An explicit borrow of a fixed array forms a view of the same mutability where one
        // is expected: `&a` a Slice<T>, `&mut a` a SliceMut<T>.
        if (expected && expected->slice() && e->type.form == expected->form &&
            e->args[0]->type.form == Type::Array &&
            *e->args[0]->type.element == *expected->element->element) {
            e->type = *expected;
        }
        break;
    case Expr::RawAddress: {
        // Spec 15 Raw memory rule 2: safe, no reference made (the borrow engine checks
        // only the place's move state, D579). `&raw mut` needs a mutable place.
        {
            // `&raw *p` / `&raw (*p).f[i]`: the projected `*p` is no access (op 2 safe form);
            // an index operand (`&raw a[*p]`) still reads.
            Expr* projected = e->args[0].get();
            while (projected->kind == Expr::Member || projected->kind == Expr::Index) {
                projected = projected->args[0].get();
            }
            const bool marked =
                projected->kind == Expr::Dereference && raw_operands.insert(projected).second;
            struct Unmark {
                std::unordered_set<const Expr*>& set;
                const Expr* expr;
                bool active;
                ~Unmark() {
                    if (active) {
                        set.erase(expr);
                    }
                }
            } unmark{raw_operands, projected, marked};
            PlaceMark operand{place_operands, e->args[0].get()};
            expression(e->args[0]);
        }
        if (aborted()) {
            return;
        }
        const auto& place = *e->args[0];
        if (!place.is_place) {
            fail_nonthrowing(s, "E0836", "`&raw` operand is not a place", e->span);
            return;
        }
        refuse_bitfield_borrow(place, "`" + e->text + "`");
        if (aborted()) {
            return;
        }
        const bool writable = e->text == "&raw mut";
        if (writable && !place.mutable_place && !mutable_index(*e->args[0])) {
            if (foreign_root(place) >= 0) {
                fail_nonthrowing(s, "E0602",
                                 "`&raw mut` of read-only C storage (`extern C let`)", e->span);
                return;
            }
            fail_nonthrowing(s, "E0104", "`&raw mut` requires a mutable place", e->span);
            return;
        }
        e->type = Type::compose(writable ? Type::Pointer : Type::ConstPointer, place.type);
        // Catalogue A23: the address of an Indirect parameter's slot may escape the call.
        const Expr* root = &place;
        while ((root->kind == Expr::Member || root->kind == Expr::Index) &&
               !root->args[0]->type.reference()) {
            root = root->args[0].get();
        }
        if (root->kind == Expr::Name && root->link_name.Empty() && current_function) {
            for (auto& p : current_function->parameters) {
                p.raw_address = p.raw_address || p.symbol == root->symbol;
            }
        }
        break;
    }
    case Expr::Dereference: {
        // `**p` reads through the reference stored at `*p`; no loan is copied out.
        PlaceMark operand{place_operands, e->args[0].get()};
        expression(e->args[0]);
    }
        if (aborted()) {
            return;
        }
        if (e->args[0]->type.pointer()) {
            // Spec 15 Raw memory rule 3 / history.md#raw-memory op 2: `*p` as a place (read,
            // write, projection) is unsafe; `&raw *p` (and `&raw (*p).f`) only computes an
            // address.
            if (unsafe_depth == 0 && !raw_operands.contains(e.get())) {
                record_stop(
                    s,
                    diagnostic_rules::error(
                        s, diagnostic_rules::missing_unsafe, e->span,
                        "dereferencing a raw pointer requires an `unsafe { }` block (the "
                        "pointer must be valid, aligned and point to a live value)",
                        "unsafe-operation",
                        "Verify the operation's safety requirements before introducing an unsafe "
                        "block."));
                return;
            }
            e->type = *e->args[0]->type.element;
            if (const auto opaque = program.structures->find(e->type.name);
                e->type.form == Type::Named && opaque != program.structures->end() &&
                opaque->second->c_opaque && !raw_operands.contains(e.get())) {
                // HX1.5 (L622): a c opaque pointee (`Op*`, `H*` with `type H = Op;`) has no
                // size or value, so `*p` forms no place, as read / write refuse it.
                fail_nonthrowing(s, "E0607",
                                 "dereferencing needs a sized pointee; c opaque type '" +
                                     opaque->second->name + "' has no size or value",
                                 e->span);
                return;
            }
            e->is_place = true;
            e->mutable_place = e->args[0]->type.form == Type::Pointer;
            raw_value_check(*e);
            break;
        }
        if (e->args[0]->type.interface_reference()) {
            fail_nonthrowing(s, "E0102",
                             "an interface reference " + display(e->args[0]->type) +
                                 " has no readable referent; call its methods",
                             e->span);
            return;
        }
        if (!e->args[0]->type.reference() && e->args[0]->type.form != Type::Owner) {
            fail_nonthrowing(s, "E0102", "dereferencing requires a safe reference", e->span);
            return;
        }
        if (e->args[0]->type.form == Type::Owner) {
            auto value = std::move(e->args[0]);
            dereference_one(value);
            if (aborted()) {
                return;
            }
            e = std::move(value);
            break;
        }
        e->type = *e->args[0]->type.element;
        e->is_place = true;
        e->mutable_place =
            e->args[0]->type.form == Type::MutableReference && !through_shared(*e->args[0]);
        break;
    case Expr::Move:
        expression(e->args[0]);
        if (aborted()) {
            return;
        }
        check_move(*e);
        break;
    case Expr::Null:
        if (!expected || expected->form != Type::Optional) {
            fail_nonthrowing(s, "E0102", "null requires an expected optional type", e->span);
            return;
        }
        e->type = *expected;
        break;
    case Expr::Present:
    case Expr::OptionalTest:
    case Expr::PointerMethod: // made from a checked Call / MethodCall, never re-checked
        if (e->text == "caller_location") {
            break;
        }
        std::fputs("internal error: expression checked twice\n", stderr);
        std::fflush(stderr);
        std::abort();
    case Expr::Integer:
        if (e->embed_pending) {
            // Only load_program reads embed files; a bare parse + check never does.
            fail_nonthrowing(s, "E0891",
                             e->literal == Expr::Literal::DirEntries
                                 ? "@build::embed_dir directory not read here (no package load)"
                                 : "@build::embed file not read here (no package load)",
                             e->span);
            return;
        }
        if (e->literal == Expr::Literal::Bytes) {
            // L4: `@build::embed` bytes are a static read-only `Slice<u8>` view.
            e->type = embed_bytes_type();
        } else if (e->literal == Expr::Literal::DirEntries) {
            // L4: `@build::embed_dir` entries are a static read-only
            // `Slice<(StringView, Slice<u8>)>` view.
            e->type = embed_dir_type(program, unit, e->span);
        } else if (e->literal == Expr::Literal::Text) {
            // A string literal is a static view: typed without importing StringView.
            e->type = StringViewType(program, s, e->span);
        } else if (e->literal == Expr::Literal::CText || e->literal == Expr::Literal::WText) {
            // R6a.9f: a C string literal is a static CStr / WStr, no import needed
            // (SA.5: the lang item struct, its leaf auto-loaded by the parser).
            e->type = LangItemType(
                program, e->literal == Expr::Literal::CText ? LangItem::CStr : LangItem::WStr,
                s, e->span);
        } else if (e->literal != Expr::Literal::Number) {
            // The lexer already checked the scalar (E0008 / E0009); `text` is its value.
            e->type = Type{e->literal == Expr::Literal::Char ? "char" : "u8"};
            e->constant = integer(*e, Type{"u32"});
        } else if (expected && expected->floating()) {
            e->type = *expected;
            e->floating_constant = floating(*e, e->type);
        } else {
            e->type = expected && expected->integer() ? *expected : Type{"i32"};
            e->constant = integer(*e, e->type);
        }
        if (aborted()) {
            return;
        }
        break;
    case Expr::Float:
        e->type = expected && expected->floating() ? *expected : Type{"f64"};
        e->floating_constant = floating(*e, e->type);
        if (aborted()) {
            return;
        }
        break;
    case Expr::Boolean:
        e->type = Type{"bool"};
        e->constant = e->text == "true";
        break;
    case Expr::Name: {
        refuse_capture(e->text, e->span);
        if (aborted()) {
            return;
        }
        if (auto* closure = capturing_closure(e->text, e->span)) {
            inherit_target_features(*closure);
            closure_value(e, *closure, expected, callback_result);
            if (aborted()) {
                return;
            }
            if (expected) {
                coerce(e, *expected);
            }
            return;
        }
        if (aborted()) {
            return;
        }
        if (variant_named(e->text, e->span, expected, e.get())) {
            e->kind = Expr::Variant;
            expression(e, expected);
            return;
        }
        if (aborted()) {
            return;
        }
        if (associated_constant(*e)) {
            break;
        }
        if (aborted()) {
            return;
        }
        if (auto* named = named_function_value(e->text, e->span)) {
            refuse_builtin_reference(*named, e->span);
            if (aborted()) {
                return;
            }
            inherit_target_features(*named);
            if (named->closure) {
                const ClosureContext ctx = ClosureContextOf(expected.ptr, callback_result.ptr);
                const bool filled_params = FillClosureContext(s, current_function, *named, ctx, e->span);
                if (aborted()) {
                    return;
                }
                infer_closure(*named, ctx.result ? ExpectedType(&*ctx.result) : ExpectedType{},
                              filled_params);
                if (aborted()) {
                    return;
                }
                if (named->async_function && !(expected && expected->fn_pointer())) {
                    const Type op_type = EnsureAsyncOperation(program, unit, s, *named);
                    if (aborted()) {
                        return;
                    }
                    if (op_type.contains_borrow()) {
                        closure_value(e, *named, expected, callback_result);
                        if (aborted()) {
                            return;
                        }
                        if (expected) {
                            coerce(e, *expected);
                        }
                        return;
                    }
                }
                if (named->result.contains_borrow() && !named->borrow_source) {
                    ValidateClosureBorrowResult(s, *named, named->result);
                    if (aborted()) {
                        return;
                    }
                }
            } else {
                infer_closure(*named, expected && expected->fn_pointer()
                                          ? ExpectedType(expected->element.get())
                                          : callback_result);
                if (aborted()) {
                    return;
                }
            }
            // R4d d2: a named function as a value is its `fn(..)` pointer.
            if (e->type_args && !e->type_args_on_type && named->generics.empty()) {
                fail_nonthrowing(s, "E0102",
                                 "'" + e->text + "' is not generic; drop the type arguments",
                                 GenericNameSpan(s, *e));
                return;
            }
            // RF2.d.7 (Veyl): a non-capturing literal naming the enclosing fn's type params
            // (`fn(p: &mut Pass<B>) {..}`) is that fn's own instance, `$closure<N><B..>`,
            // as a capturing one is (D755); each instance of the fn substitutes it.
            if (!e->type_args && parametric_closure(*named)) {
                TypeArguments args;
                for (const auto& g : named->generics) {
                    args.push_back({Type{g.name}, nullptr, e->span});
                }
                e->type_args = std::make_shared<const TypeArguments>(std::move(args));
            }
            if (!e->type_args && !e->type_args_on_type && !named->generics.empty() &&
                !named->closure && !parametric_closure(*named) && expected) {
                const Type* sig = nullptr;
                if (expected->fn_pointer()) {
                    sig = &*expected;
                } else if ((expected->reference() || expected->form == Type::Owner) &&
                           expected->element && expected->element->fn_interface()) {
                    sig = expected->element.get();
                }
                if (sig && sig->params && sig->element &&
                    sig->params->size() == named->parameters.size()) {
                    Bindings bound(named->generics.size());
                    bool matched = true;
                    for (size_t i = 0; i < named->parameters.size() && matched; ++i) {
                        matched =
                            unify(*named, named->parameters[i].type, (*sig->params)[i], bound);
                        if (aborted()) {
                            return;
                        }
                    }
                    if (matched) {
                        matched = unify(*named, named->result, *sig->element, bound);
                        if (aborted()) {
                            return;
                        }
                    }
                    if (matched && std::ranges::all_of(
                                       bound, [](const auto& b) { return b.has_value(); })) {
                        TypeArguments args;
                        args.reserve(bound.size());
                        for (const auto& b : bound) {
                            Type arg = *b;
                            args.push_back({std::move(arg), nullptr, e->span, true});
                        }
                        e->type_args = std::make_shared<const TypeArguments>(std::move(args));
                    }
                }
            }
            const bool instance = e->type_args && !named->generics.empty();
            e->type = instance ? generic_function_value(e, *named)
                               : function_pointer_of(*named, e->span);
            if (aborted()) {
                return;
            }
            links_.IndexCall(*e, *named, false);
            if (const auto info = FindDeprecation(named->annotations)) {
                EmitDeprecationWarning(program, unit, s, e->span, named->name, *info, named);
            }
            // A generic instance keeps the link name generic_call recorded; inside a
            // generic body none is recorded and the clone substitutes it.
            if (!instance || e->link_name.Empty()) {
                e->link_name = named->link_name;
            }
            e->symbol = -1;
            e->dyn_slot = Expr::fn_pointer_slot;
            e->is_place = false;
            e->mutable_place = false;
            break;
        }
        if (aborted()) {
            return;
        }
        {
            // `m::C.x.y` (PF1.c debt): the parser folds the dots into the name; a qualified
            // constant / static has no dotted member, so check it as `(m::C).x.y`.
            if (const auto dot = qualified_value_end(e->text); dot != std::string::npos) {
                std::vector<std::string> fields;
                for (auto begin = dot + 1;;) {
                    const auto next = e->text.find('.', begin);
                    fields.push_back(e->text.substr(begin, next - begin));
                    if (next == std::string::npos) {
                        break;
                    }
                    begin = next + 1;
                }
                e->text.resize(dot);
                for (auto& name : fields) {
                    auto member = make_expr();
                    member->kind = Expr::Member;
                    member->text = std::move(name);
                    member->span = e->span;
                    member->args.push_back(std::move(e));
                    e = std::move(member);
                }
                expression(e, expected);
                return;
            }
        }
        if (!scopes.HasLocalRoot(e->text) && !e->type_args) {
            if (const GenericParam* p = ConstParameter(program, e->text)) {
                e->type = *p->const_type;
                e->symbol = -1;
                e->constant.reset();
                e->floating_constant.reset();
                e->link_name.Clear();
                e->is_place = false;
                e->mutable_place = false;
                if (IsConstArgument(p->type)) {
                    e->constant = const_argument_value(p->type);
                }
                break;
            }
        }
        const auto& b = lookup(e->text, e->span);
        if (aborted()) {
            return;
        }
        if (b.foreign && unsafe_depth == 0) {
            // Spec 14: C may alias or synchronize on it; reads and writes are unsafe.
            const auto message =
                "access to C storage '" + e->text + "' requires an `unsafe { }` block";
            if (borrowed_root == e.get()) {
                auto diagnostic = diagnostic_rules::error(
                    s, diagnostic_rules::foreign_borrow, e->span, message, "borrow-c-storage",
                    "Even in an unsafe block, C storage cannot supply a safe reference or view.");
                diagnostic.m_Facts->m_Place = e->text;
                record_stop(s, std::move(diagnostic));
                return;
            }
            auto diagnostic = diagnostic_rules::error(
                s, diagnostic_rules::missing_storage_unsafe, e->span, message, "access-c-storage",
                "Verify the lifetime, aliasing and synchronization requirements of the C storage.");
            diagnostic.m_Facts->m_Place = e->text;
            record_stop(s, std::move(diagnostic));
            return;
        }
        links_.IndexName(*e);
        if (b.view) {
            view_constant_use(*e, *b.view);
            break;
        }
        if (b.composite) {
            e = composite_use(*b.composite->expr, e->span);
            break;
        }
        if (const_for_symbols.contains(b.id) && !allow_meta_receiver) {
            const ConstForHandle h = const_for_symbols.at(b.id);
            const char* kind_name = h == ConstForHandle::Variant  ? "Variant"
                                    : h == ConstForHandle::Method ? "Method"
                                                                  : "Field";
            fail_nonthrowing(s, "E0805",
                             std::string("compile-time descriptor '") + e->text +
                                 "' cannot leave `const for` (call `meta::" + kind_name +
                                 "` methods directly on it)",
                             e->span);
            return;
        }
        if (async_let_polls.contains(b.id) && !allow_async_let_await) {
            fail_nonthrowing(s, "E0102",
                             "`async let` binding '" + e->text +
                                 "' can only be consumed with `await " + e->text + "`",
                             e->span);
            return;
        }
        e->type = b.type;
        e->symbol = b.id;
        e->constant = b.constant;
        e->floating_constant = b.floating_constant;
        e->link_name = b.link_name;
        e->is_place = true;
        e->mutable_place = b.mut;
        break;
    }
    case Expr::Initializer: {
        if (e->text == "$tuple") {
            const Structure* want = expected ? TupleStructure(program, *expected) : nullptr;
            if (want && want->fields.size() != e->args.size()) {
                fail_nonthrowing(s, "E0102",
                                 "tuple literal has " + std::to_string(e->args.size()) +
                                     " elements; expected " + std::to_string(want->fields.size()),
                                 e->span);
                return;
            }
            std::vector<Type> elements;
            elements.reserve(e->args.size());
            e->field_indices.reserve(e->args.size());
            for (size_t i = 0; i < e->args.size(); ++i) {
                const std::optional<Type> elem_expected =
                    want ? std::optional<Type>{want->fields[i].type} : std::nullopt;
                expression(e->args[i], elem_expected);
                if (aborted()) {
                    return;
                }
                if (e->args[i]->type.name == "void") {
                    fail_nonthrowing(s, "E0102", "tuple elements must be value types",
                                     e->args[i]->span);
                    return;
                }
                elements.push_back(e->args[i]->type);
                e->field_indices.push_back(i);
            }
            e->type = MakeTuple(program, &unit, std::move(elements), e->span);
            break;
        }
        std::vector<bool> checked;
        auto inferred = infer_literal(e, expected, checked);
        if (aborted()) {
            return;
        }
        if (!inferred) {
            const auto resolved = variant_named(e->text, e->span, expected, e.get());
            if (aborted()) {
                return;
            }
            if (resolved) {
                e->kind = Expr::Variant;
                expression(e, expected);
                return;
            }
        }
        if (inferred) {
            e->type = std::move(*inferred);
        } else if (!e->text.empty()) {
            e->type = literal_type(*e, expected);
            if (aborted()) {
                return;
            }
        } else if (expected) {
            e->type = *expected;
        } else {
            fail_nonthrowing(s, "E0102",
                             "unnamed initializer requires an expected nominal struct type",
                             e->span);
            return;
        }
        auto found = program.structures->find(e->type.name);
        if (found == program.structures->end()) {
            fail_nonthrowing(s, "E0102", "initializer requires a nominal struct type", e->span);
            return;
        }
        const auto& structure = *found->second;
        if (structure.tuple) {
            fail_nonthrowing(s, "E0102",
                             "tuple type '" + display_type(e->type) +
                                 "' cannot be initialized with '{ ... }'; use '(a, b)'",
                             e->span);
            return;
        }
        if (e->text.empty() || (!e->type_args && structure.instance_of)) {
            const Structure& base = structure.instance_of ? *structure.instance_of : structure;
            if (const auto info = FindDeprecation(base.annotations)) {
                EmitDeprecationWarning(program, unit, s, e->span, base.name, *info, &base);
            }
        }
        links_.IndexInitializer(*e);
        std::set<size_t> seen;
        for (size_t i = 0; i < e->args.size(); ++i) {
            ProbeInitializer(program, unit, *e, i);
            auto [f, index] = field(e->type, e->field_names[i], e->args[i]->span);
            if (aborted() || !f) {
                return;
            }
            if (!seen.insert(index).second) {
                fail_nonthrowing(s, "E0101", "duplicate initializer field '" + f->name + "'",
                                 e->args[i]->span);
                return;
            }
            {
                Span fspan = IdentifierBefore(s.m_Text, e->args[i]->span.m_Start, ':');
                if (fspan.m_End <= fspan.m_Start) {
                    fspan = e->args[i]->span;
                }
                WarnFieldDeprecated(program, unit, s, structure, index, fspan);
            }
            e->field_indices.push_back(index);
            if (i < checked.size() && checked[i]) {
                coerce(e->args[i], f->type);
            } else {
                expression(e->args[i], f->type);
            }
            if (aborted()) {
                return;
            }
            if (!structure.c_union) {
                bit_constant(layout::BitWidth(*f), f->type, *e->args[i]); // L18
                if (aborted()) {
                    return;
                }
            }
        }
        if (structure.c_union) {
            // Spec section 15: a `c union` initializer names exactly one member (safe).
            if (e->args.size() != 1) {
                fail_nonthrowing(s, "E0103",
                                 "c union initializer must name exactly one member, got " +
                                     std::to_string(e->args.size()),
                                 e->span);
                return;
            }
            break;
        }
        for (size_t i = 0; i < structure.fields.size(); ++i) {
            if (seen.contains(i)) {
                continue;
            }
            auto value = field_default(structure, i, e->span);
            if (aborted()) {
                return;
            }
            if (value) {
                e->field_names.push_back(structure.fields[i].name);
                e->field_indices.push_back(i);
                e->args.push_back(std::move(value));
                continue;
            }
            fail_nonthrowing(s, "E0103",
                             "missing required initializer field '" + structure.fields[i].name +
                                 "'" +
                                 (e->rest_defaults ? " (`..` fills only fields with a default)"
                                                   : ""),
                             e->span);
            return;
        }
        break;
    }
    case Expr::Member: {
        {
            PlaceMark base{place_operands, e->args[0].get()};
            expression(e->args[0]);
        }
        if (aborted()) {
            return;
        }
        member_of_checked_base(e);
        break;
    }
    case Expr::Call:
    case Expr::MethodCall: {
        // D671: a deferred const item's layout query folds like in a body.
        if (constant_initializer && e->kind == Expr::Call &&
            ((LayoutQueryName(program, unit, *e) && memory_intrinsic(e)) ||
             (meta_builtin_name(e->text) == "has_hidden" && meta_builtin(e)))) {
            break;
        }
        if (aborted()) {
            return;
        }
        if (e->kind == Expr::Call && int_method(e)) {
            break; // H7.1 `T.from_be(v)` / `T.from_le_bytes(b)` ..
        }
        if (aborted()) {
            return;
        }
        if (e->kind == Expr::Call && simd_method(e)) {
            break; // H7.3 `f32x4.splat(x)` / `f32x4.from_array(a)`
        }
        if (aborted()) {
            return;
        }
        if (constant_initializer && int_constant_call(e)) {
            break; // H7.1 `K.count_ones()` in a const initializer folds
        }
        if (aborted()) {
            return;
        }
        if (constant_initializer) {
            // Signatures are not resolved yet while constants are checked: resolve the
            // callee name only, so unknown functions keep E0100.
            if (e->kind == Expr::Call && !scopes.HasLocalRoot(e->text)) {
                auto* found = find_function(e->text, e->span);
                if (aborted()) {
                    return;
                }
                if (!found) {
                    FailLookup(program, unit, e->text, e->span, MissingLookup::kFunction);
                    return;
                }
            }
            fail_nonthrowing(
                s, "E0901",
                "constant requires a scalar constant expression; function evaluation is "
                "not implemented",
                e->span);
            return;
        }
        if (char_from_u32(*e)) {
            // The one checked u32 -> char entry (D535): a Cast to char?, null when the value
            // is a surrogate or above 0x10FFFF.
            if (e->args.size() != 1) {
                fail_nonthrowing(s, "E0127", "char.from_u32 takes one u32", e->span);
                return;
            }
            expression(e->args[0], Type{"u32"});
            if (aborted()) {
                return;
            }
            if (const auto& value = e->args[0]->constant;
                value && (*value > 0x10ffff || (*value >= 0xd800 && *value <= 0xdfff))) {
                fail_nonthrowing(s, "E0501", "constant is not a Unicode scalar value", e->span);
                return;
            }
            e->kind = Expr::Cast;
            e->text.clear();
            e->type = Type::compose(Type::Optional, Type{"char"});
            e->cast_type = e->type;
            break;
        }
        if (retype_primitive(*e)) {
            // D556 / D687: unsafe retype. The caller promises `bytes` is UTF-8 (std's
            // `utf8::view` validates first); the StringView
            // shares the slice's {ptr, len}, so lowering is the identity Cast `bytes()` uses.
            if (unsafe_depth == 0) {
                record_stop(
                    s,
                    diagnostic_rules::error(
                        s, diagnostic_rules::missing_unsafe, e->span,
                        "StringView.from_utf8_unchecked requires an `unsafe { }` block",
                        "unsafe-operation",
                        "Verify the operation's safety requirements before introducing an unsafe "
                        "block."));
                return;
            }
            if (e->args.size() != 1) {
                fail_nonthrowing(s, "E0127",
                                 "StringView.from_utf8_unchecked takes one Slice<u8>", e->span);
                return;
            }
            expression(e->args[0], Type::compose(Type::SharedReference,
                                                 Type::array(Type{"u8"}, Type::unsized)));
            if (aborted()) {
                return;
            }
            const Type sv_type = StringViewType(program, s, e->span);
            if (aborted()) {
                return;
            }
            e->kind = Expr::Cast;
            e->text.clear();
            e->type = sv_type;
            e->cast_type = e->type;
            // D776: the view keeps the slice's bytes and its loans (src/borrow/evaluate.cc).
            break;
        }
        if (e->kind == Expr::Call) {
            bool handled = memory_intrinsic(e, expected);
            if (aborted()) {
                return;
            }
            if (!handled) {
                handled = atomic_fence(e);
                if (aborted()) {
                    return;
                }
            }
            if (!handled) {
                handled = vendor_intrinsic(e);
                if (aborted()) {
                    return;
                }
            }
            if (!handled) {
                handled = fast_math_call(e);
                if (aborted()) {
                    return;
                }
            }
            if (!handled) {
                handled = meta_builtin(e);
                if (aborted()) {
                    return;
                }
            }
            if (handled) {
                break;
            }
        }
        if (e->kind == Expr::Call && e->text == "static_assert" && !scopes.HasLocalRoot(e->text)) {
            // D670: a module item or block statement only, never a value.
            if (e.get() != assert_statement) {
                fail_nonthrowing(
                    s, "E0102",
                    "static_assert is a module item or block statement, not an expression",
                    e->span);
                return;
            }
            // c-raw-mem-ed4: keep the folded condition for LSP hover; lowering reads only
            // the `true` constant.
            static_assertion(e, true);
            break;
        }
        if (e->kind == Expr::Call && e->text == "assert" && !scopes.HasLocalRoot(e->text) &&
            !functions.contains("assert")) {
            assertion(e);
            break;
        }
        if (raw_view_call(*e)) {
            raw_view(e);
            break;
        }
        if (e->kind == Expr::Call) {
            refuse_capture(e->text, e->span);
            if (aborted()) {
                return;
            }
        }
        if (e->kind == Expr::Call && e->args.empty() && constant_receiver(e->text)) {
            const auto dot = e->text.find_last_of('.');
            auto object = make_expr();
            object->kind = Expr::Name;
            object->text = e->text.substr(0, dot);
            object->module_segments = e->module_segments; // RF1.j `vk::E.V.raw()`
            e->module_segments = 0;
            object->span = e->span;
            e->text = e->text.substr(dot + 1);
            e->kind = Expr::MethodCall;
            e->args.insert(e->args.begin(), std::move(object));
        }
        if (e->kind == Expr::Call && scopes.HasLocalRoot(e->text) &&
            e->text.find('.') != std::string::npos) {
            auto dot = e->text.find_last_of('.');
            auto object = make_expr();
            object->kind = Expr::Name;
            object->text = e->text.substr(0, dot);
            object->span = e->span;
            invalidate_hint(e.get());
            e->text = e->text.substr(dot + 1);
            e->kind = Expr::MethodCall;
            e->args.insert(e->args.begin(), std::move(object));
        }
        if (distinct_conversion(e)) {
            break;
        }
        if (aborted()) {
            return;
        }
        if (backed_enum_eq_method(e)) {
            break;
        }
        if (aborted()) {
            return;
        }
        if (int_method(e)) {
            break; // H7.1 integer bit / byte methods
        }
        if (aborted()) {
            return;
        }
        if (float_method(e)) {
            break; // H7.7 f32 / f64 math methods
        }
        if (aborted()) {
            return;
        }
        if (simd_method(e)) {
            break; // H7.3 Simd lane methods
        }
        if (aborted()) {
            return;
        }
        if (fn_pointer_call(e)) {
            break;
        }
        if (aborted()) {
            return;
        }
        bool instance = e->kind == Expr::MethodCall;
        // A local with this name shadows the module function, but is not callable.
        for (auto i = scopes.ReverseBegin(); i != scopes.ReverseEnd(); ++i) {
            if (!instance && i->contains(e->text)) {
                fail_nonthrowing(s, "E0102", "binding '" + e->text + "' is not callable", e->span);
                return;
            }
        }
        if (instance && (e->text == "as_ptr" || e->text == "as_mut_ptr")) {
            // H2.2c (D573): a view's data pointer, safe (no access). Slices only; an
            // array's first element is `&raw a[0]`.
            if (auto receiver_type = hint(e->args[0]);
                receiver_type && receiver_type->slice()) {
                const bool mut = e->text == "as_mut_ptr";
                if (mut && receiver_type->form != Type::MutableReference) {
                    fail_nonthrowing(s, "E0102",
                                     "as_mut_ptr() needs a SliceMut<T>; use as_ptr()", e->span);
                    return;
                }
                if (e->args.size() != 1 || e->type_args) {
                    fail_nonthrowing(s, "E0127", e->text + "() takes no arguments", e->span);
                    return;
                }
                array_base(e->args[0]);
                if (aborted()) {
                    return;
                }
                e->kind = Expr::PointerMethod;
                e->type = Type::compose(mut ? Type::Pointer : Type::ConstPointer,
                                        *receiver_type->element->element);
                e->is_place = false;
                break;
            }
            if (aborted()) {
                return;
            }
        }
        if (instance && atomic_method(e)) {
            break;
        }
        if (aborted()) {
            return;
        }
        if (instance && pointer_method_info(e->text)) {
            auto receiver_type = hint(e->args[0]);
            if (aborted()) {
                return;
            }
            if (receiver_type && receiver_type->pointer()) {
                pointer_method(e);
                break;
            }
        }
        Function* function = nullptr;
        const auto builtin =
            instance ? array_method(hint(e->args[0]).value_or(Type{}), e->text) : std::nullopt;
        if (aborted()) {
            return;
        }
        if (builtin && e->type_args) {
            fail_nonthrowing(s, "E0127",
                             "'" + e->text + "' is not generic; drop the type arguments", e->span);
            return;
        }
        if (builtin && e->text == "slice") {
            // L1 (D-C205): one way to slice; the method is gone, no compat.
            fail_nonthrowing(s, "E0102",
                             "arrays and views have no method 'slice'; slice with `xs[a..b]`",
                             e->span);
            return;
        }
        if (builtin && (e->text == "bytes" || e->text == "byte_len")) {
            // A StringView accessor: a Cast node (no new node kind), lowered as the view
            // itself (`bytes`) or its length field (`byte_len`).
            if (e->args.size() != 1) {
                fail_nonthrowing(s, "E0127", e->text + "() takes no arguments", e->span);
                return;
            }
            expression(e->args[0]);
            if (aborted()) {
                return;
            }
            dereference(e->args[0]);
            if (aborted()) {
                return;
            }
            e->kind = Expr::Cast;
            e->type = *builtin;
            break;
        }
        if (builtin) {
            if (e->args.size() != 1) {
                fail_nonthrowing(s, "E0127", "len() takes no arguments", e->span);
                return;
            }
            array_base(e->args[0]);
            if (aborted()) {
                return;
            }
            e->kind = Expr::Length;
            e->type = Type{"usize"};
            break;
        }
        const auto operator_method = operator_methods.find(e.get());
        const bool from_operator = operator_method != operator_methods.end();
        if (from_operator) {
            function = operator_method->second; // c7: the operand types chose it
            // A scalar receiver (`2.0 * v`, D735) types an untyped literal left operand;
            // so does a flag set (`.a | .b`, L-6 D1045).
            const Type& self = function->parameters[0].type;
            const auto flag = flag_receivers.find(e.get());
            expression(e->args[0],
                       flag != flag_receivers.end() ? std::optional<Type>{flag->second}
                       : self.form == Type::Named && self.numeric() ? std::optional<Type>{self}
                                                                    : std::optional<Type>{});
            if (aborted()) {
                return;
            }
        } else if (instance) {
            {
                struct MetaRecvGuard {
                    bool& flag;
                    bool prev;
                    ~MetaRecvGuard() {
                        flag = prev;
                    }
                } guard{allow_meta_receiver, allow_meta_receiver};
                allow_meta_receiver = true;
                expression(e->args[0]);
            }
            if (aborted()) {
                return;
            }
            // R9: a reference to an interface reference (`if let r = &mut self.hook` over
            // `(&mut I)?`) calls through the inner one: read it in place, no move.
            while (e->args[0]->type.reference() && e->args[0]->type.element &&
                   (e->args[0]->type.element->interface_reference() ||
                    is_owned_interface_type(*e->args[0]->type.element))) {
                auto deref = make_expr();
                deref->kind = Expr::Dereference;
                deref->span = e->args[0]->span;
                deref->type = *e->args[0]->type.element;
                deref->is_place = true;
                deref->mutable_place = e->args[0]->type.form == Type::MutableReference &&
                                       !through_shared(*e->args[0]);
                deref->args.push_back(std::move(e->args[0]));
                e->args[0] = std::move(deref);
            }
            const Field* callee = nullptr;
            for (size_t deref_steps = 0;; ++deref_steps) {
                if (deref_steps > 0) {
                    if (e->text == "as_ptr" || e->text == "as_mut_ptr") {
                        if (e->args[0]->type.slice()) {
                            const bool mut = e->text == "as_mut_ptr";
                            if (mut && e->args[0]->type.form != Type::MutableReference) {
                                fail_nonthrowing(
                                    s, "E0102", "as_mut_ptr() needs a SliceMut<T>; use as_ptr()",
                                    e->span);
                                return;
                            }
                            if (e->args.size() != 1 || e->type_args) {
                                fail_nonthrowing(s, "E0127", e->text + "() takes no arguments",
                                                 e->span);
                                return;
                            }
                            array_place(e->args[0]);
                            if (aborted()) {
                                return;
                            }
                            e->kind = Expr::PointerMethod;
                            e->type = Type::compose(mut ? Type::Pointer : Type::ConstPointer,
                                                    *e->args[0]->type.element->element);
                            e->is_place = false;
                            break;
                        }
                    }
                    if (const auto post_builtin = array_method(e->args[0]->type, e->text)) {
                        if (e->type_args) {
                            fail_nonthrowing(
                                s, "E0127",
                                "'" + e->text + "' is not generic; drop the type arguments",
                                e->span);
                            return;
                        }
                        if (e->text == "bytes" || e->text == "byte_len") {
                            if (e->args.size() != 1) {
                                fail_nonthrowing(s, "E0127", e->text + "() takes no arguments",
                                                 e->span);
                                return;
                            }
                            dereference(e->args[0]);
                            if (aborted()) {
                                return;
                            }
                            e->kind = Expr::Cast;
                            e->type = *post_builtin;
                            break;
                        }
                        if (e->text == "len") {
                            if (e->args.size() != 1) {
                                fail_nonthrowing(s, "E0127", "len() takes no arguments", e->span);
                                return;
                            }
                            array_place(e->args[0]);
                            if (aborted()) {
                                return;
                            }
                            e->kind = Expr::Length;
                            e->type = Type{"usize"};
                            break;
                        }
                    }
                }
                if (is_owned_interface_type(e->args[0]->type) && !e->args[0]->type.owned_closure()) {
                    const bool mut_recv = !e->args[0]->is_place || e->args[0]->mutable_place ||
                                          index_places.contains(e->args[0].get());
                    const Type recv_ref =
                        Type::compose(mut_recv ? Type::MutableReference : Type::SharedReference,
                                      *e->args[0]->type.element);
                    function = dyn_method(recv_ref, e->text, e->span);
                    if (aborted()) {
                        return;
                    }
                    break;
                }
                function = method_or_field(e->args[0]->type, e->text, e->span, &callee, false);
                if (aborted()) {
                    return;
                }
                if (function || callee) {
                    break;
                }
                if (deref_steps >= max_deref_steps) {
                    fail_nonthrowing(s, "E0102",
                                     "deref recursion limit (" + std::to_string(max_deref_steps) +
                                         ") reached while looking up method '" + e->text + "'",
                                     e->span);
                    return;
                }
                const bool deref_ok = try_deref_step(e->args[0], e->span);
                if (aborted()) {
                    return;
                }
                const bool raw_ok =
                    deref_ok || try_raw_pointer_deref_step(e->args[0], e->span,
                                                           "method call '" + e->text + "'");
                if (aborted()) {
                    return;
                }
                if (!raw_ok) {
                    function =
                        method_or_field(e->args[0]->type, e->text, e->span, &callee, true);
                    if (aborted()) {
                        return;
                    }
                    break;
                }
            }
            if (!function && !callee && e->kind != Expr::MethodCall) {
                break;
            }
            if (callee) {
                // CI.3 (D-CI3-2): no method `f`, a fn-pointer field `f`: `v.f(x)` is
                // `(v.f)(x)` with the same checks (E0830 unsafe for C, arity, types).
                auto member = make_expr();
                member->kind = Expr::Member;
                member->text = e->text;
                member->span = e->span;
                member->args.push_back(std::move(e->args[0]));
                member_of_checked_base(member);
                if (aborted()) {
                    return;
                }
                e->args[0] = std::move(member);
                e->kind = Expr::Call;
                e->text.clear();
                fn_pointer_call(e, true);
                break;
            }
            if (function && !function->receiver) {
                fail_nonthrowing(s, "E0102",
                                 "a factory/static method requires a type-qualified call", e->span);
                return;
            }
        } else {
            function = find_function(e->text, e->span);
            if (aborted()) {
                return;
            }
            if (const auto* param = static_bound_param(e->text);
                param && function && function->link_name.starts_with("crux_bound$")) {
                e->cast_type = param->type; // R4-1: lowering picks T's fn per instance
            }
        }
        if (!function) {
            if (instance) {
                ProbeMember(program, unit, e->args[0]->type, e->text);
            } else {
                ProbeName(program, unit, scopes, symbols_, e->text);
            }
            FailLookup(program, unit, e->text, e->span, MissingLookup::kFunction);
            return;
        }
        const bool is_meta_std = program.builtin_family(*function) == BuiltinFamily::Meta;
        const bool meta_field_builtin = is_meta_std && function->name.starts_with("Field.");
        const bool meta_variant_builtin = is_meta_std && function->name.starts_with("Variant.");
        const bool meta_method_builtin = is_meta_std && function->name.starts_with("Method.");
        const bool meta_type_builtin = is_meta_std && function->name.starts_with("Type.");
        if (instance && !e->args.empty() && e->args[0]->kind == Expr::Name &&
            const_for_symbols.contains(e->args[0]->symbol)) {
            const ConstForHandle handle_kind = const_for_symbols.at(e->args[0]->symbol);
            if (handle_kind == ConstForHandle::Variant) {
                if (!meta_variant_builtin) {
                    fail_nonthrowing(
                        s, "E0805",
                        "only `meta::Variant` methods may be called on a `meta::variants` "
                        "loop handle",
                        e->span);
                    return;
                }
                if (function->name == "Variant.fields") {
                    fail_nonthrowing(
                        s, "E0805",
                        "'v.fields()' can only appear as the iterable of a `const for` statement",
                        e->span);
                    return;
                }
            } else if (handle_kind == ConstForHandle::Method) {
                if (!meta_method_builtin) {
                    fail_nonthrowing(
                        s, "E0805",
                        "only `meta::Method` methods may be called on a `meta::methods` "
                        "loop handle",
                        e->span);
                    return;
                }
                if (function->name == "Method.match_fn0" ||
                    function->name == "Method.match_fn1" ||
                    function->name == "Method.match_fn2") {
                    fail_nonthrowing(
                        s, "E0805",
                        "'m.match_fn*()' can only appear as the iterable of a `const for` "
                        "statement",
                        e->span);
                    return;
                }
            } else {
                if (!meta_field_builtin) {
                    fail_nonthrowing(
                        s, "E0805",
                        "only `meta::Field` methods may be called on a `const for` loop handle",
                        e->span);
                    return;
                }
                const bool is_in_variant = function->name == "Field.get_in" ||
                                           function->name == "Field.get_mut_in" ||
                                           function->name == "Field.get_if_in" ||
                                           function->name == "Field.get_mut_if_in";
                const bool is_struct_place =
                    function->name == "Field.get" || function->name == "Field.get_mut" ||
                    function->name == "Field.get_if" || function->name == "Field.get_mut_if" ||
                    function->name == "Field.offset";
                if (handle_kind == ConstForHandle::StructField && is_in_variant) {
                    fail_nonthrowing(
                        s, "E0805",
                        "`meta::" + function->name +
                            "` is only valid on enum variant payload fields; use `get` / "
                            "`get_mut` for struct fields",
                        e->span);
                    return;
                }
                if (handle_kind == ConstForHandle::VariantField && is_struct_place) {
                    fail_nonthrowing(
                        s, "E0805",
                        "`meta::" + function->name +
                            "` is only valid on struct fields; use `get_in` / `get_mut_in` "
                            "for enum variant payload fields",
                        e->span);
                    return;
                }
            }
        }
        if (meta_field_builtin) {
            if (!instance || e->args.empty() || e->args[0]->kind != Expr::Name ||
                !const_for_symbols.contains(e->args[0]->symbol) ||
                (const_for_symbols.at(e->args[0]->symbol) != ConstForHandle::StructField &&
                 const_for_symbols.at(e->args[0]->symbol) != ConstForHandle::VariantField)) {
                fail_nonthrowing(
                    s, "E0805",
                    "`meta::Field` methods must be called directly on the `const for` loop handle",
                    e->span);
                return;
            }
        } else if (meta_variant_builtin) {
            if (!instance || e->args.empty() || e->args[0]->kind != Expr::Name ||
                !const_for_symbols.contains(e->args[0]->symbol) ||
                const_for_symbols.at(e->args[0]->symbol) != ConstForHandle::Variant) {
                fail_nonthrowing(
                    s, "E0805",
                    "`meta::Variant` methods must be called directly on the `const for` loop "
                    "handle",
                    e->span);
                return;
            }
        } else if (meta_method_builtin) {
            if (!instance || e->args.empty() || e->args[0]->kind != Expr::Name ||
                !const_for_symbols.contains(e->args[0]->symbol) ||
                const_for_symbols.at(e->args[0]->symbol) != ConstForHandle::Method) {
                fail_nonthrowing(
                    s, "E0805",
                    "`meta::Method` methods must be called directly on the `const for` loop handle",
                    e->span);
                return;
            }
        } else if (meta_type_builtin) {
            // `Type.{annotation,has,name}` are `@runtime::builtin` methods handled inline.
        } else {
            refuse_builtin_reference(*function, e->span);
            if (aborted()) {
                return;
            }
        }
        links_.IndexCall(*e, *function, instance);
        auto& f = *function;
        if (const auto info = FindDeprecation(f.annotations)) {
            Span use_span = e->span;
            if (instance && !e->args.empty() && e->args[0]->span.m_End < e->span.m_End) {
                const Span m = MemberAfter(s.m_Text, e->args[0]->span.m_End);
                if (m.m_End > m.m_Start) {
                    use_span = m;
                }
            } else if (!instance && f.method_type && e->type_args && e->type_args_on_type) {
                const Span m = links_.OnTypeMember(e->span, f.name.substr(f.name.rfind('.') + 1));
                if (m.m_End > m.m_Start) {
                    use_span = m;
                }
            }
            EmitDeprecationWarning(program, unit, s, use_span, f.name, *info, &f);
        }
        if (f.unsafe_function && unsafe_depth == 0) {
            record_stop(
                s, diagnostic_rules::error(
                       s, diagnostic_rules::missing_unsafe, e->span,
                       "call to unsafe function '" + e->text +
                           "' requires an `unsafe { }` block (the caller upholds its contract)",
                       "unsafe-operation",
                       "Verify the operation's safety requirements before introducing an unsafe "
                       "block."));
            return;
        }
        target_feature_use(f, e->span, "call to");
        if (aborted()) {
            return;
        }
        e->link_name = f.link_name;
        e->dyn_interface = f.dyn_interface;
        e->dyn_slot = f.dyn_slot;
        e->bound_interface = f.bound_interface;
        e->bound_arguments = f.bound_arguments;
        e->borrow_source = f.borrow_source;
        e->borrow_field = f.borrow_field;
        e->borrow_carried = f.borrow_carried;
        e->borrow_sources_more = f.borrow_sources_more;
        e->fresh_loan = f.fresh_loan;
        e->carried_view = f.carried_view;
        e->store_into = f.store_into;
        e->store_result = f.store_result;
        e->scoped_spawn = f.scoped_spawn;
        if (!f.parameters.empty() && f.parameters.back().params &&
            e->args.size() + 1 >= f.parameters.size()) {
            params_arguments(e, f);
            if (aborted()) {
                return;
            }
        } else if (!f.parameters.empty() &&
                   program.is_lang_item(LangItem::Caller, f.parameters.back().type) &&
                   e->args.size() + 1 == f.parameters.size()) {
            e->args.push_back(make_caller(e->span, f.parameters.back().type));
        }
        if (f.c_variadic && e->args.size() > f.parameters.size()) {
            // H9.1a (spec 14): the fixed arguments as usual, the rest by E0870.
            for (size_t i = 0; i < f.parameters.size(); ++i) {
                site_expression(e->args[i], f.parameters[i].type, &f, i);
                if (aborted()) {
                    return;
                }
            }
            for (size_t i = f.parameters.size(); i < e->args.size(); ++i) {
                variadic_argument(e->args[i]);
                if (aborted()) {
                    return;
                }
            }
            e->type = f.result;
            e->kind = Expr::Call;
            e->terminates = f.never_result;
            break;
        }
        if (e->args.size() != f.parameters.size()) {
            probe_arguments(e, instance);
            if (aborted()) {
                return;
            }
            fail_nonthrowing(
                s, "E0102",
                "wrong argument count for '" + e->text + "'" +
                    (f.c_variadic
                         ? " (expected at least " + std::to_string(f.parameters.size()) + ")"
                         : std::string()),
                e->span);
            return;
        }
        Type result_type = f.result;
        if (e->type_args && f.generics.empty()) {
            fail_nonthrowing(s, "E0102",
                             "'" + e->text + "' is not generic; drop the type arguments",
                             GenericNameSpan(s, *e));
            return;
        }
        if (!f.generics.empty()) {
            // D115: the body checked once at its definition; the call binds each type
            // parameter (explicit, expected type, arguments) and checks its bounds.
            const bool outer_operator = generic_operator;
            generic_operator = from_operator;
            result_type = generic_call(e, f, expected, instance);
            generic_operator = outer_operator;
            if (aborted()) {
                return;
            }
            if (meta_field_builtin && (f.name == "Field.annotation" || f.name == "Field.has") &&
                e->instance_call && e->instance_call->args.size() >= 3) {
                validate_meta_annotation_type(e->instance_call->args[2], e->span);
                if (aborted()) {
                    return;
                }
            }
            if (meta_variant_builtin &&
                (f.name == "Variant.annotation" || f.name == "Variant.has") &&
                e->instance_call && e->instance_call->args.size() >= 2) {
                validate_meta_annotation_type(e->instance_call->args[1], e->span);
                if (aborted()) {
                    return;
                }
            }
            if (meta_method_builtin &&
                (f.name == "Method.annotation" || f.name == "Method.has") && e->instance_call &&
                e->instance_call->args.size() >= 2) {
                validate_meta_annotation_type(e->instance_call->args[1], e->span);
                if (aborted()) {
                    return;
                }
            }
            if (meta_method_builtin && f.name == "Method.as_fn" && e->instance_call &&
                e->instance_call->args.size() >= 2) {
                const Type& f_arg = e->instance_call->args[1];
                if (!TypeMentionsParameter(f_arg) && f_arg.form != Type::FnPointer) {
                    fail_nonthrowing(
                        s, "E0102",
                        "`meta::Method.as_fn<F>()` requires a function pointer type `fn(..): R`",
                        e->span);
                    return;
                }
            }
            if (meta_type_builtin && (f.name == "Type.annotation" || f.name == "Type.has") &&
                e->instance_call && e->instance_call->args.size() >= 2) {
                validate_meta_annotation_type(e->instance_call->args[1], e->span);
                if (aborted()) {
                    return;
                }
            }
            const auto role = program.reflect_role(*function);
            if (e->instance_call && e->instance_call->args.size() >= 2 &&
                (role == ReflectRole::Annotation || role == ReflectRole::VariantAnnotation ||
                 role == ReflectRole::Has)) {
                if (role == ReflectRole::VariantAnnotation) {
                    const Type& enum_arg = e->instance_call->args[0];
                    if (!TypeMentionsParameter(enum_arg) &&
                        !is_meta_enum(program, enum_arg)) {
                        fail_nonthrowing(
                            s, "E0102",
                            "type " + display_type(enum_arg) +
                                " is not an enum (expected an `enum`)",
                            e->span);
                        return;
                    }
                }
                validate_meta_annotation_type(e->instance_call->args[1], e->span);
                if (aborted()) {
                    return;
                }
            }
            // R8.3 (S1): the closure literal `thread::scope` runs is a scope body (a closure
            // value from elsewhere is not: it may run under another scope). R8.7: the body is
            // the last argument (`Pool.scope` has the pool first).
            if (f.scope_entry && !e->args.empty() &&
                e->args.back()->kind == Expr::Initializer &&
                e->args.back()->type.form == Type::Named) {
                if (const auto env = program.structures->find(e->args.back()->type.name.str());
                    env != program.structures->end() && env->second->closure) {
                    auto& closure = *env->second->closure;
                    const size_t expected_params =
                        (!closure.parameters.empty() && closure.parameters[0].name == "$env")
                            ? 2
                            : 1;
                    if (closure.parameters.size() == expected_params &&
                        closure.parameters.back().type.form == Type::SharedReference &&
                        closure.parameters.back().type.element &&
                        closure.parameters.back().type.element->form == Type::Named) {
                        closure.scope_body = true;
                    }
                }
            }
        } else {
            for (size_t i = 0; i < e->args.size(); ++i) {
                if (instance && i == 0) {
                    receiver(e->args[i], f.parameters[i].type);
                } else if (from_operator && f.parameters[i].type.reference()) {
                    // `a == b` passes `b` as `&b` (ops::Eq takes `other: &Self`).
                    // An already borrowed `b: &V` takes no pointee hint.
                    const auto given = hint(e->args[i]);
                    if (aborted()) {
                        return;
                    }
                    if (given && given->reference()) {
                        expression(e->args[i]);
                    } else {
                        expression(e->args[i], *f.parameters[i].type.element);
                    }
                    if (aborted()) {
                        return;
                    }
                    receiver(e->args[i], f.parameters[i].type);
                } else {
                    site_expression(e->args[i], f.parameters[i].type, &f, i);
                }
                if (aborted()) {
                    return;
                }
            }
        }
        if (unsafe_depth == 0 && e->args.size() > 1 && !f.parameters.empty() &&
            f.parameters[0].name == "self") {
            // D589: a safe write of a Linear value into a never-dropped Uninit would be a
            // safe forget (D584). Checked on the resolved function, so the method form
            // (`u.write(v)`) and the path form (`Uninit<T>.write(&mut u, v)`) both hit it.
            // SA.6 slice 3: keyed on the receiver's never-drop marker (the Uninit lang
            // item) and a by-value Linear argument, not on the name `Uninit.write`.
            const Type* base = &e->args[0]->type;
            while (base->reference() || base->form == Type::Owner) {
                base = base->element.get();
            }
            bool stores_linear = false;
            if (base->traits && base->traits->never_drops) {
                std::optional<std::unordered_set<std::string_view>> seen;
                stores_linear =
                    std::any_of(e->args.begin() + 1, e->args.end(), [&](const E& arg) {
                        return !arg->type.reference() && (holds_linear(arg->type, seen) ||
                                                          arg->type.contains_released_linear());
                    });
            }
            if (stores_linear) {
                std::string message = "'";
                message += f.name;
                message += "' of a value that may hold a Linear value requires an "
                           "`unsafe { }` block (the ";
                message += "Uninit never drops it; assume_init must take it out)";
                record_stop(s, diagnostic_rules::error(
                                   s, diagnostic_rules::missing_unsafe, e->span,
                                   std::move(message), "unsafe-operation",
                                   "Verify the operation's safety requirements before introducing "
                                   "an unsafe block."));
                return;
            }
        }
        if (!f.async_function && result_type.form == Type::Result &&
            !program.enumerations->contains(result_type.name)) {
            result_type = ResolveResultShape(program, unit, result_type, e->span);
            if (aborted()) {
                return;
            }
        }
        e->type = !f.async_function ? result_type
                  : f.generics.empty() || !e->instance_call
                      ? EnsureAsyncOperation(program, unit, s, f)
                      : InstantiateAsyncOperation(program, unit, s, f, e->instance_call->args, e->span);
        if (aborted()) {
            return;
        }
        e->kind = Expr::Call;
        // H2.1d: a call to a `never` fn has no value (void) and ends reachability.
        e->terminates = f.never_result;
        if (meta_type_builtin && !e->args.empty()) {
            const auto recv = program.structures->find(e->args[0]->type.name.str());
            if (recv != program.structures->end() && !recv->second->instance_args.empty()) {
                const Type& target = recv->second->instance_args[0];
                if (f.name == "Type.name" && !TypeMentionsParameter(target)) {
                    fold_meta_type_query(e, f.name, target, nullptr);
                } else if ((f.name == "Type.annotation" || f.name == "Type.has") &&
                           e->instance_call && e->instance_call->args.size() >= 2) {
                    const Type& ann = e->instance_call->args[1];
                    if (!TypeMentionsParameter(target) && !TypeMentionsParameter(ann) &&
                        user_annotations_checked) {
                        fold_meta_type_query(e, f.name, target, &ann);
                    }
                }
            }
        }
        break;
    }
    case Expr::Cast: {
        expression(e->args[0]);
        if (aborted()) {
            return;
        }
        e->type = ResolveLocalType(program, unit, scopes, e->cast_type, e->span);
        if (aborted()) {
            return;
        }
        {
            // R6a.7 slice 3 (spec 14): no unchecked `as` into or out of a c enum, nor from
            // one into a closed enum: E.from_raw(v) / e.raw() (+ a validating match).
            const auto* from = DistinctStructure(program, e->args[0]->type);
            const auto* to = DistinctStructure(program, e->type);
            if ((from && from->c_enum) || (to && to->c_enum)) {
                fail_nonthrowing(
                    s, "E0605",
                    "'as' does not convert a c enum; use " +
                        std::string(to && to->c_enum ? to->name + ".from_raw(v)" : "e.raw()") +
                        " (a closed enum needs a validating match)",
                    e->span);
                return;
            }
            const auto* from_backed = BackedEnumeration(program, e->args[0]->type);
            const auto* to_backed = BackedEnumeration(program, e->type);
            if (from_backed || to_backed) {
                fail_nonthrowing(
                    s, "E0605",
                    "'as' does not convert an integer-backed enum; use " +
                        std::string(to_backed ? to_backed->name + ".from_raw(v)" : "e.raw()"),
                    e->span);
                return;
            }
        }
        if (is_owned_interface_type(e->type) && !e->type.owned_closure()) {
            auto inner = std::move(e->args[0]);
            if (inner->type == e->type) {
                e = std::move(inner);
                break;
            }
            if (inner->type.form != Type::Owner) {
                fail_nonthrowing(s, "E0102",
                                 "converting to '" + display(e->type) +
                                     "' requires an owned value ('new ... as " + display(e->type) +
                                     "')",
                                 e->span);
                return;
            }
            owned_interface_coercion(inner, e->type);
            if (aborted()) {
                return;
            }
            e = std::move(inner);
            break;
        }
        if (e->type.interface_reference() && !e->type.element->fn_interface()) {
            auto inner = std::move(e->args[0]);
            coerce(inner, e->type);
            if (aborted()) {
                return;
            }
            e = std::move(inner);
            break;
        }
        if (e->type.simd() || e->args[0]->type.simd()) {
            // H7.3 (spec SIMD rule 4): `v as Simd<U, N>` converts lane by lane with the
            // scalar `as` rules (checked per lane); another lane count is no conversion.
            const auto& from = e->args[0]->type;
            if (!e->type.simd() || !from.simd() || from.length != e->type.length) {
                fail_nonthrowing(
                    s, "E0102",
                    "'as' converts a Simd only to a Simd of the same lane count; found `" +
                        display_type(from) + "` as `" + display_type(e->type) +
                        "` (memory::bitcast reinterprets bits)",
                    e->span);
                return;
            }
            break;
        }
        if (e->type.character()) {
            fail_nonthrowing(s, "E0102",
                             "'as char' is not a conversion; use char.from_u32(x): char?", e->span);
            return;
        }
        if (e->args[0]->type.character() && !e->type.integer()) {
            fail_nonthrowing(s, "E0102", "a char converts only to integer types with 'as'", e->span);
            return;
        }
        if (!e->type.numeric() ||
            !(e->args[0]->type.numeric() || e->args[0]->type.character())) {
            fail_nonthrowing(s, "E0102", "'as' requires numeric types", e->span);
            return;
        }
        if (e->args[0]->constant) {
            auto value = *e->args[0]->constant;
            if (e->type.floating()) {
                // D51: an integer that rounds to +-inf as f32 (|v| >= 2^128 - 2^103, only
                // u128 reaches it) is out of range, as f64 -> f32 overflow is.
                if (e->type.name == "f32" &&
                    (value >= f32_overflow_integer() || value <= -f32_overflow_integer())) {
                    fail_nonthrowing(s, "E0501", "constant integer-to-float cast is out of range",
                                     e->span);
                    return;
                }
                e->floating_constant = integer_to_floating(value, e->type);
                if (e->type.half() && std::isinf(*e->floating_constant)) {
                    fail_nonthrowing(s, "E0501", "constant integer-to-float cast is out of range",
                                     e->span);
                    return;
                }
            } else {
                if (value < minimum(e->type) || value > maximum(e->type)) {
                    fail_nonthrowing(s, "E0501", "constant checked cast is out of range", e->span);
                    return;
                }
                e->constant = value;
            }
        } else if (e->args[0]->floating_constant) {
            double value = *e->args[0]->floating_constant;
            if (e->type.integer()) {
                if (!floating_in_integer_range(value, e->type)) {
                    fail_nonthrowing(s, "E0501",
                                     "constant float-to-integer cast is non-finite or out of range",
                                     e->span);
                    return;
                }
                e->constant = static_cast<Wide>(value);
            } else {
                const auto half = half_max(e->type);
                if ((e->type.name == "f32" || half) && std::isfinite(value) &&
                    std::abs(value) >
                        half.value_or(static_cast<double>(std::numeric_limits<float>::max()))) {
                    fail_nonthrowing(s, "E0501", "constant floating cast is out of range", e->span);
                    return;
                }
                e->floating_constant = round_floating(value, e->type);
            }
        }
        break;
    }
    case Expr::Unary: {
        if (e->text != "!" && operator_call(e, expected)) {
            break; // R4c c7: ops::Neg / ops::BitNot on a user type
        }
        if (aborted()) {
            return;
        }
        Type target;
        if (e->text == "!") {
            target = Type{"bool"};
        } else if (expected && expected->numeric()) {
            target = *expected;
        } else {
            const auto op_hint = hint(e->args[0]);
            if (aborted()) {
                return;
            }
            target = op_hint.value_or(Type{IsFloatingLiteral(e->args[0]) ? "f64" : "i32"});
        }
        if (e->text == "-" && e->args[0]->kind == Expr::Integer &&
            e->args[0]->literal == Expr::Literal::Number && target.integer()) {
            e->type = target;
            e->constant = integer(*e->args[0], target, true);
            if (aborted()) {
                return;
            }
            e->args[0]->type = std::move(target);
            break;
        }
        expression(e->args[0], target);
        if (aborted()) {
            return;
        }
        e->type = e->args[0]->type;
        if (e->type.simd()) {
            // H7.3 (spec SIMD rule 3): lane-wise `-` (checked on integer lanes), `-%` and
            // `~` (integer lanes).
            const Type& lane = *e->type.element;
            if (e->text == "!" || ((e->text == "~" || e->text == "-%") && !lane.integer())) {
                fail_nonthrowing(s, "E0102",
                                 "operator '" + e->text + "' does not apply to `" +
                                     display_type(e->type) + "` lanes",
                                 e->span);
                return;
            }
            break;
        }
        if (e->text == "!" && e->type.name != "bool") {
            fail_nonthrowing(s, "E0102", "logical negation requires bool", e->span);
            return;
        }
        if (e->text != "!" && e->text != "-%" && !e->type.numeric()) {
            fail_nonthrowing(s, "E0102", "numeric unary operator requires a number", e->span);
            return;
        }
        if (e->text == "~" && !e->type.integer()) {
            fail_nonthrowing(s, "E0102", "bitwise complement requires an integer", e->span);
            return;
        }
        if (e->text == "-%" && !e->type.integer()) {
            fail_nonthrowing(s, "E0102", "wrapping operator requires integers", e->span);
            return;
        }
        if (e->args[0]->floating_constant) {
            e->floating_constant = e->text == "-" ? -*e->args[0]->floating_constant
                                                  : *e->args[0]->floating_constant;
        }
        if (e->args[0]->constant) {
            Wide v = *e->args[0]->constant;
            if (e->text == "-" || e->text == "-%") {
                v = fold(e->text, 0, v, e->type, e->span);
                if (aborted()) {
                    return;
                }
            } else if (e->text == "!") {
                v = !v;
            } else if (e->text == "~") {
                v = e->type.signed_int() ? ~v : (~v) & maximum(e->type);
            }
            e->constant = v;
        }
        break;
    }
    case Expr::Binary: {
        const auto& op = e->text;
        if (op == "+" &&
            (e->interpolation || text_operand(*e->args[0]) || text_operand(*e->args[1]))) {
            concatenate_text(e);
            break;
        }
        if (op == "??") {
            bool fallback_checked = false;
            if (e->args[0]->kind == Expr::Null) {
                auto payload = expected;
                if (!payload) {
                    expression(e->args[1]);
                    if (aborted()) {
                        return;
                    }
                    fallback_checked = true;
                    payload = e->args[1]->type;
                }
                if (payload->name == "void") {
                    fail_nonthrowing(s, "E0102", "null-default requires a payload value", e->span);
                    return;
                }
                expression(e->args[0], Type::compose(Type::Optional, *payload));
            } else {
                expression(e->args[0]);
            }
            if (aborted()) {
                return;
            }
            if (e->args[0]->type.form != Type::Optional) {
                fail_nonthrowing(s, "E0102", "null-default left operand must be optional",
                                 e->args[0]->span);
                return;
            }
            e->type = *e->args[0]->type.element;
            if (!fallback_checked) {
                expression(e->args[1], e->type);
                if (aborted()) {
                    return;
                }
            }
            break;
        }
        if ((op == "==" || op == "!=") &&
            (e->args[0]->kind == Expr::Null || e->args[1]->kind == Expr::Null)) {
            size_t value_index = e->args[0]->kind == Expr::Null ? 1 : 0;
            expression(e->args[value_index]);
            if (aborted()) {
                return;
            }
            if (e->args[value_index]->type.form != Type::Optional) {
                fail_nonthrowing(s, "E0102", "null comparison requires an optional value",
                                 e->span);
                return;
            }
            auto value = std::move(e->args[value_index]);
            invalidate_hint(e->args[0].get());
            invalidate_hint(e->args[1].get());
            e->args.clear();
            e->args.push_back(std::move(value));
            e->kind = Expr::OptionalTest;
            e->type = Type{"bool"};
            break;
        }
        if (operator_call(e, expected)) {
            break; // R4c c7: a std::ops method call on a user type
        }
        if (aborted()) {
            return;
        }
        bool logical = op == "&&" || op == "||";
        bool compare =
            op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=";
        bool shift = op == "<<" || op == ">>";
        auto a = hint(e->args[0]);
        if (aborted()) {
            return;
        }
        auto b = hint(e->args[1]);
        if (aborted()) {
            return;
        }
        {
            // fix-distinct-eq nit: look through references like operator_call (`&D == &D`).
            auto pointee = a ? a : b;
            while (pointee && pointee->reference()) {
                pointee = *pointee->element;
            }
            if (const auto* d = DistinctStructure(program, pointee.value_or(Type{}))) {
                distinct_compare(e, *d, *pointee);
                break;
            }
            if (compare && (op == "==" || op == "!=")) {
                if (const auto* backed =
                        BackedEnumeration(program, pointee.value_or(Type{}))) {
                    backed_enum_compare(e, *backed, *pointee);
                    break;
                }
            }
        }
        if (!compare && !logical && ((a && a->pointer()) || (b && b->pointer()))) {
            pointer_operator(e->span);
            return;
        }
        Type fallback{IsFloatingLiteral(e->args[0]) || IsFloatingLiteral(e->args[1]) ? "f64"
                                                                                   : "i32"};
        // c7 slice 5 (D738): an operand with no hint (a generic call `sum(f, f)`, result
        // `T.Output`) beside an untyped number literal is checked first and types the
        // literal (`sum(f, f) != 4.0` with f: f32 compares f32), instead of the f64 / i32
        // literal fallback.
        std::array<bool, 2> checked{};
        if (!logical && !a && !b && !(!compare && expected && expected->numeric())) {
            const auto number = [&](const E& x) {
                return IsFloatingLiteral(x) ||
                       (x->kind == Expr::Integer && x->literal == Expr::Literal::Number);
            };
            const bool first = number(e->args[0]), second = number(e->args[1]);
            // `1 + 2 == 3.0` and `id(2) == 2.0` have no hint only because their literals
            // default later; a pre-check would default them to i32 before the float literal
            // is seen (checkable_first).
            if (first != second && checkable_first(e->args[first ? 1 : 0])) {
                const size_t other = first ? 1 : 0;
                expression(e->args[other]);
                if (aborted()) {
                    return;
                }
                checked[other] = true;
                if (e->args[other]->type.numeric()) {
                    (other == 0 ? a : b) = e->args[other]->type;
                }
            }
        }
        Type target = logical ? Type{"bool"}
                      : (!compare && expected && expected->numeric())
                          ? *expected
                          : a.value_or(b.value_or(fallback));
        if (!logical && !shift && a && b && a->integer() && b->integer() &&
            (a->signed_int() == b->signed_int() || widens(*a, *b)) &&
            b->bits() > target.bits()) {
            target = *b;
        }
        if (!logical && !(a && a->simd()) && b && b->simd()) {
            target = *b; // `s * v`: the Simd operand sets the type
        }
        // H7.7f (D909 overruled): beside a Simd operand, the other operand is a Simd of
        // the same type or a scalar of its lane type, so an untyped literal takes the lane
        // type (`v * 2.0` on f32x4 = f32 2.0; a shift count too).
        const auto operand_target = [&](const std::optional<Type>& h) -> std::optional<Type> {
            if (target.simd() && !(h && h->simd())) {
                if (h && !logical && !compare && !(*h == *target.element)) {
                    // Exactly the lane type: no implicit widening of the scalar either.
                    fail_nonthrowing(
                        s, "E0102",
                        "operator '" + op + "' broadcasts a scalar of the lane type `" +
                            display_type(*target.element) +
                            "` only (no implicit conversion); found `" + display_type(*h) + "`",
                        e->span);
                    return std::nullopt;
                }
                return *target.element;
            }
            return shift ? std::optional<Type>{} : std::optional<Type>{target};
        };
        if (!checked[0]) {
            // A shifted Simd keeps the Simd target (operand_target gives a shift operand
            // none); a shifted scalar still gets the lane type, so simd_binary names it.
            const bool shifted_simd = shift && a && a->simd();
            const std::optional<Type> lhs_target =
                target.simd() && !shifted_simd ? operand_target(a) : std::optional<Type>{target};
            if (aborted()) {
                return;
            }
            expression(e->args[0], lhs_target);
            if (aborted()) {
                return;
            }
        }
        if (!checked[1]) {
            const std::optional<Type> rhs_target = operand_target(b);
            if (aborted()) {
                return;
            }
            expression(e->args[1], rhs_target);
            if (aborted()) {
                return;
            }
        }
        if (e->args[0]->type.pointer() || e->args[1]->type.pointer()) {
            // Pointer compare = address compare (icmp on ptr, unsigned order;
            // history.md#raw-memory Provenance lowering). Both sides were checked against one
            // pointer type.
            if (!compare) {
                pointer_operator(e->span);
                return;
            }
            e->type = Type{"bool"};
            break;
        }
        if (e->args[0]->type.simd() || e->args[1]->type.simd()) {
            simd_binary(e, logical, compare, shift);
            break;
        }
        // `("a" + "b") + ("c" + "d")`: an operand only shows it is text once checked (a
        // parenthesised `+` chain folds to one literal), so the D601 fold runs here too.
        if (op == "+" && (e->args[0]->type.string_view() || e->args[1]->type.string_view())) {
            concatenate_text(e);
            break;
        }
        // A generic call has no hint (`f.get<u64>(&p) != 7`: the result binds only when the
        // call is checked), so the fallback target typed the literal i32 and an optional
        // operand slipped through to lowering (E9000). Same rejection as the hinted path.
        if (!logical && target.numeric() &&
            (e->args[0]->type.form == Type::Optional ||
             e->args[1]->type.form == Type::Optional)) {
            fail_nonthrowing(s, "E0102", "operator requires numeric operands", e->span);
            return;
        }
        if (shift && !e->args[1]->type.integer()) {
            fail_nonthrowing(s, "E0102", "shift count must be an integer", e->args[1]->span);
            return;
        }
        if (logical && target.name != "bool") {
            fail_nonthrowing(s, "E0102", "logical operators require bool", e->span);
            return;
        }
        const bool wrapping = op == "+%" || op == "-%" || op == "*%";
        // One E0102 per operator: a wrapping operator on a non-integer reports only the
        // wrapping message, not the generic numeric / integers ones as well.
        if (target.character() && !logical) {
            if (!compare) {
                fail_nonthrowing(s, "E0102", "char has no arithmetic; convert with 'as u32'",
                                 e->span);
                return;
            }
        } else if (wrapping && !target.integer()) {
            fail_nonthrowing(s, "E0102", "wrapping operator requires integers", e->span);
            return;
        } else if (!logical &&
                   !(compare && (op == "==" || op == "!=") && target.name == "bool") &&
                   !target.numeric()) {
            fail_nonthrowing(s, "E0102", "operator requires numeric operands", e->span);
            return;
        } else if (target.floating() && !compare && op != "+" && op != "-" && op != "*" &&
                   op != "/") {
            fail_nonthrowing(s, "E0102", "operator requires integers", e->span);
            return;
        }
        e->type = logical || compare ? Type{"bool"} : target;
        if (e->args[0]->constant && e->args[1]->constant) {
            // A char compare folds as its u32 scalars.
            e->constant = fold(op, *e->args[0]->constant, *e->args[1]->constant,
                               target.character() ? Type{"u32"} : target, e->span);
            if (aborted()) {
                return;
            }
        }
        if (e->args[0]->floating_constant && e->args[1]->floating_constant) {
            double left = *e->args[0]->floating_constant,
                   right = *e->args[1]->floating_constant;
            if (compare) {
                if (op == "==") {
                    e->constant = left == right;
                } else if (op == "!=") {
                    e->constant = left != right;
                } else if (op == "<") {
                    e->constant = left < right;
                } else if (op == "<=") {
                    e->constant = left <= right;
                } else if (op == ">") {
                    e->constant = left > right;
                } else {
                    e->constant = left >= right;
                }
            } else {
                double value = op == "+"   ? left + right
                               : op == "-" ? left - right
                               : op == "*" ? left * right
                                           : left / right;
                e->floating_constant = round_floating(value, target);
            }
        }
        break;
    }
    }
    if (aborted()) {
        return;
    }
    if (e->type.form == Type::Array && e->type.length == Type::unsized && !unsized_allowed) {
        fail_nonthrowing(s, "E0102",
                         "a slice's elements cannot be used as one value; index or borrow it",
                         e->span);
        return;
    }
    if (expected) {
        allow_index_widening = index_widening;
        coerce(e, *expected);
        allow_index_widening = false;
    }
}

// `base.field` once `base` is checked (the Member case; CI.3 a fn-pointer field callee).
void Checker::member_of_checked_base(E& e) {
    const Field* f = nullptr;
    size_t index = 0;
    for (size_t deref_steps = 0;; ++deref_steps) {
        dereference(e->args[0]);
        if (aborted()) {
            return;
        }
        std::tie(f, index) = field(e->args[0]->type, e->text, e->span, false);
        if (aborted()) {
            return;
        }
        if (f) {
            break;
        }
        if (deref_steps >= max_deref_steps) {
            fail_nonthrowing(s, "E0102",
                             "deref recursion limit (" + std::to_string(max_deref_steps) +
                                 ") reached while looking up field '" + e->text + "'",
                             e->span);
            return;
        }
        const bool deref_ok = try_deref_step(e->args[0], e->span);
        if (aborted()) {
            return;
        }
        const bool raw_ok =
            deref_ok || try_raw_pointer_deref_step(e->args[0], e->span,
                                                   "field access '" + e->text + "'");
        if (aborted()) {
            return;
        }
        if (!raw_ok) {
            std::tie(f, index) = field(e->args[0]->type, e->text, e->span, true);
            if (aborted() || !f) {
                return;
            }
            break;
        }
    }
    if (!f) {
        return;
    }
    // D2.6 (L-OWN.4b): materialize an rvalue base as a statement temporary so field access
    // produces a real subplace (e.g. `mk().s.view()` borrows `mk()` without copying `s` into
    // a second unconsumed temporary).
    if (!e->args[0]->is_place) {
        auto temporary = make_expr();
        temporary->kind = Expr::Temporary;
        temporary->span = e->args[0]->span;
        temporary->type = e->args[0]->type;
        temporary->symbol = symbols_.FreshId(temporary->span);
        if (aborted() || temporary->symbol < 0) {
            return;
        }
        temporary->is_place = true;
        temporary->args.push_back(std::move(e->args[0]));
        e->args[0] = std::move(temporary);
    }
    if (!CUnionType(program, e->args[0]->type)) {
        e->bit_width = layout::BitWidth(*f); // H3.3a: a bitfield place
    }
    links_.IndexMember(*e, *f);
    if (auto found = program.structures->find(e->args[0]->type.name);
        found != program.structures->end() && !found->second->tuple) {
        Span at = (!e->args.empty() && e->args[0]->span.m_End < e->span.m_End)
                      ? MemberAfter(s.m_Text, e->args[0]->span.m_End)
                      : Span{};
        if (at.m_End <= at.m_Start) {
            at = e->span;
        }
        WarnFieldDeprecated(program, unit, s, *found->second, index, at);
    }
    // H3.1b3 (spec section 15 C unions): a member read / write / borrow is unsafe;
    // nothing tracks the active member.
    if (CUnionType(program, e->args[0]->type)) {
        if (unsafe_depth == 0) {
            fail_nonthrowing(s, "E0612",
                             "c union member '" + e->text +
                                 "' access requires an `unsafe { }` block (no active member is "
                                 "tracked)",
                             e->span);
            return;
        }
        e->union_member = true;
    }
    e->type = f->type;
    // H3.2a: a field of a packed record (or any place inside one) may sit below its
    // natural alignment.
    if (const auto* packed = PackedRecord(program, e->args[0]->type);
        packed || e->args[0]->packed_align != 0) {
        const uint64_t natural = natural_alignment(f->type);
        uint64_t align = natural;
        if (packed) {
            align = layout::FieldAlignment(natural, *packed, *f, *program.target);
        }
        if (e->args[0]->packed_align != 0) {
            align = std::min(align, e->args[0]->packed_align);
        }
        e->packed_align = align < natural ? align : 0;
    }
    e->field_indices.push_back(index);
    e->is_place = e->args[0]->is_place;
    e->mutable_place = e->args[0]->mutable_place;
    raw_value_check(*e);
}
// Signature help (D234) re-analyzes the text with the call being typed closed, so the outer
// calls around it have too few arguments. In a probe analysis the arguments of a call with
// the wrong argument count are still checked (their errors dropped), so a nested call is
// indexed before the count error ends the declaration.
void Checker::probe_arguments(E& e, bool instance) {
    const DeprecatedSuppressGuard dep_guard(true);
    if (!program.resolutions || !program.resolutions->probing || program.units.empty() ||
        program.units.front().get() != &unit) {
        return;
    }
    for (size_t i = instance ? 1 : 0; i < e->args.size(); ++i) {
        // A Stop mid-argument (a match arm's scope, a loop, a slice base) must not leak
        // into the next argument.
        const Unwind restore(*this);
        (void)recover_nonthrowing(s, [&] { expression(e->args[i]); });
        if (aborted()) {
            return;
        }
    }
}

}  // namespace Agni
