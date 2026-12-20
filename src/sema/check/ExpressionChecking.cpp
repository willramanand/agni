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
    ChargeValueResults(program, s, e->m_Type, e->m_Span);
}
void Checker::expression_value(E& e, ExpectedType expected, ExpectedType callback_result) {
    if (e->m_Prechecked) {
        allow_unsized = false;
        allow_index_widening = false;
        return;
    }
    const bool index_widening = allow_index_widening;
    allow_index_widening = false;
    if ((e->m_Kind == Expr::Kind::MethodCall || e->m_Kind == Expr::Kind::Call) && !e->m_Args.empty() &&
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
    invalidate_hint(e.Get());
    const bool unsized_allowed = allow_unsized;
    allow_unsized = false;
    validate_qualification(e);
    if (aborted()) {
        return;
    }
    expand_name(e);
    const Type* constructor_context = expected ? &*expected : nullptr;
    while (constructor_context && constructor_context->m_Form == Type::Form::Optional) {
        constructor_context = constructor_context->m_Element.get();
    }
    if (e->m_Kind == Expr::Kind::Call && (e->m_Text == "ok" || e->m_Text == "err") &&
        (!functions.contains(e->m_Text) ||
         (constructor_context && constructor_context->m_Form == Type::Form::Result))) {
        if (!constructor_context || constructor_context->m_Form != Type::Form::Result) {
            fail_nonthrowing(s, "E0102",
                             "ok/err constructors require an expected Result<T, E> type", e->m_Span);
            return;
        }
        bool ok = e->m_Text == "ok";
        size_t count = ok && constructor_context->m_Element->m_Name == "void" ? 0 : 1;
        if (e->m_Args.size() != count) {
            fail_nonthrowing(s, "E0102", "incorrect result constructor payload count", e->m_Span);
            return;
        }
        e->m_Kind = Expr::Kind::Variant;
        e->m_Text = ok ? ".ok" : ".err";
        e->m_FieldNames.assign(count, "payload");
        e->m_ResultConstructor = true;
    }
    // An expected `E?` wraps below: the constant is checked against E there (HX1.5).
    if ((e->m_Kind == Expr::Kind::Name || (e->m_Kind == Expr::Kind::Variant && e->m_Args.empty())) &&
        !(expected && expected->m_Form == Type::Form::Optional) && c_enum_constant(e, expected)) {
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
        e->m_Kind == Expr::Kind::Initializer ? bare_generic_variant(*e) : nullptr;
    if (declared_variant) {
        e->m_Kind = Expr::Kind::Variant; // D485: the Variant case infers or takes `expected`
    } else if (e->m_Kind == Expr::Kind::Name || e->m_Kind == Expr::Kind::Initializer) {
        auto resolved = variant_named(e->m_Text, e->m_Span, expected, e.Get());
        if (aborted()) {
            return;
        }
        if (resolved) {
            declared_variant = resolved->first;
            e->m_Kind = Expr::Kind::Variant;
        }
    }
    // Presence is contextual: a fresh/copyable payload can initialize its optional type.
    // Existing optionals retain their identity rather than being silently unwrapped or widened.
    if (expected && expected->m_Form == Type::Form::Optional && e->m_Kind != Expr::Kind::Null &&
        e->m_Kind != Expr::Kind::Match) {
        auto natural = hint(e);
        if (aborted()) {
            return;
        }
        const bool bare_param = !natural && returns_bare_parameter(e);
        if (aborted()) {
            return;
        }
        if ((!natural && !bare_param) ||
            (natural && natural->m_Form != Type::Form::Optional) ||
            (natural && *natural == *expected->m_Element)) {
            expression(e, *expected->m_Element);
            if (aborted()) {
                return;
            }
            auto present = make_expr();
            present->m_Kind = Expr::Kind::Present;
            present->m_Span = e->m_Span;
            present->m_Type = *expected;
            present->m_Args.push_back(std::move(e));
            e = std::move(present);
            return;
        }
    }
    switch (e->m_Kind) {
    case Expr::Kind::Await: {
        await_expression(e);
        break;
    }
    case Expr::Kind::Try: {
        if (defer_depth > 0) {
            fail_nonthrowing(s, "E0303", "`try` cannot leave a `defer`", e->m_Span);
            return;
        }
        if (result.m_Form != Type::Form::Result) {
            reject_try(diagnostic_rules::try_contract, *e,
                       "try requires an enclosing fallible function with the same error type",
                       "Handle the result locally or review the enclosing failure contract.");
            return;
        }
        if (e->m_Args[0]->m_Kind == Expr::Kind::Call &&
            (e->m_Args[0]->m_Text == "ok" || e->m_Args[0]->m_Text == "err")) {
            auto target = Type::Result(expected.value_or(*result.m_Element), *result.m_Error);
            target = ResolveType(program, unit, target, e->m_Span);
            if (aborted()) {
                return;
            }
            expression(e->m_Args[0], target);
        } else if (e->m_Args[0]->m_Kind == Expr::Kind::New) {
            // RF1.l (spec 6): `try new T { .. }` = the fallible `new`, whose operand is
            // `own T fails AllocError` (out of memory -> `AllocError.out_of_memory`).
            e->m_Args[0]->m_Text = "try";
            expression(e->m_Args[0]);
        } else {
            expression(e->m_Args[0]);
        }
        if (aborted()) {
            return;
        }
        if (e->m_Args[0]->m_Type.m_Form != Type::Form::Result) {
            reject_try(diagnostic_rules::try_operand, *e,
                       "try requires exactly the enclosing function's error type",
                       "Use the value directly. Only a Result can propagate a failure.",
                       e->m_Args[0].Get());
            return;
        }
        if (e->m_Text == "$return") {
            // wrap_return inserts this try even for a void success payload.
            move_return_value(e->m_Args[0]);
            if (aborted()) {
                return;
            }
        }
        e->m_Wrap = -1;
        if (*e->m_Args[0]->m_Type.m_Error != *result.m_Error) {
            e->m_Wrap = wrap_variant(*result.m_Error, *e->m_Args[0]->m_Type.m_Error, e->m_Span);
            if (aborted()) {
                return;
            }
            if (e->m_Wrap < 0) {
                reject_try(diagnostic_rules::try_mismatch, *e,
                           "try requires the enclosing function's error type or an error enum "
                           "variant that wraps it",
                           "Handle the error locally or review whether the enclosing error "
                           "should have an explicit `wraps` variant.",
                           e->m_Args[0].Get());
                return;
            }
        }
        e->m_Type = *e->m_Args[0]->m_Type.m_Element;
        break;
    }
    case Expr::Kind::Match:
        check_match(*e, expected, false);
        break;
    case Expr::Kind::ArrayLiteral: {
        if (expected && expected->Simd()) {
            // H7.3 (spec SIMD rule 2): `let v: f32x4 = [1.0, 2.0, 3.0, 4.0];`, one value
            // per lane.
            if (e->m_Args.size() != expected->m_Length) {
                fail_nonthrowing(s, "E0102",
                                 "Simd literal has " + std::to_string(e->m_Args.size()) +
                                     " lanes; expected " + std::to_string(expected->m_Length),
                                 e->m_Span);
                return;
            }
            for (auto& element : e->m_Args) {
                expression(element, *expected->m_Element);
                if (aborted()) {
                    return;
                }
            }
            e->m_Type = *expected;
            break;
        }
        if (!expected || expected->m_Form != Type::Form::Array || expected->m_Length == Type::k_Unsized) {
            fail_nonthrowing(s, "E0102",
                             "an array literal requires an expected fixed array type T[N]",
                             e->m_Span);
            return;
        }
        if (expected->m_LengthExpr || e->m_Args.size() != expected->m_Length) {
            fail_nonthrowing(s, "E0102",
                             "array literal has " + std::to_string(e->m_Args.size()) +
                                 " elements; expected " +
                                 (expected->m_LengthExpr ? expected->m_LengthText.Str()
                                                        : std::to_string(expected->m_Length)),
                             e->m_Span);
            return;
        }
        for (auto& element : e->m_Args) {
            expression(element, *expected->m_Element);
            if (aborted()) {
                return;
            }
        }
        e->m_Type = *expected;
        break;
    }
    case Expr::Kind::ArrayRepeat: {
        if (!expected || expected->m_Form != Type::Form::Array || expected->m_Length == Type::k_Unsized) {
            fail_nonthrowing(s, "E0102",
                             "a repeat literal requires an expected fixed array type T[N]",
                             e->m_Span);
            return;
        }
        const LocalNames locals = LocalBindingNames(scopes);
        const PlaceholderScope placeholder_scope;
        LengthFold count = [&] {
            AstArenaPauseGuard pause;
            return FoldLengthNode(program, unit, *e->m_Count, &locals);
        }();
        if (aborted()) {
            return;
        }
        if (count.expr) {
            const std::string got_text = canonical_length_text(*count.expr);
            if (!expected->m_LengthExpr || got_text != expected->m_LengthText) {
                fail_nonthrowing(s, "E0102",
                                 "repeat literal has length '" + got_text + "'; expected " +
                                     (expected->m_LengthExpr ? expected->m_LengthText.Str()
                                                            : std::to_string(expected->m_Length)),
                                 e->m_Count->m_Span);
                return;
            }
            e->m_Count = ToSharedExpr(std::move(count.expr));
        } else {
            if (count.value > Wide{INT64_MAX}) {
                fail_nonthrowing(s, "E0002",
                                 "array length exceeds 2^63 - 1 elements (64-bit signed index)",
                                 e->m_Count->m_Span);
                return;
            }
            if (expected->m_LengthExpr ||
                static_cast<uint64_t>(count.value) != expected->m_Length) {
                fail_nonthrowing(s, "E0102",
                                 "repeat literal has " +
                                     std::to_string(static_cast<uint64_t>(count.value)) +
                                     " elements; expected " +
                                     (expected->m_LengthExpr ? expected->m_LengthText.Str()
                                                            : std::to_string(expected->m_Length)),
                                 e->m_Count->m_Span);
                return;
            }
        }
        // DF.1a: `[null; N]` fills each slot with a fresh `null` (no value is copied).
        if (!expected->m_Element->Copyable() &&
            !(repeat_in_static_or_const && !expected->m_Element->NeedsCleanup()) &&
            (expected->m_Element->m_Form != Type::Form::Optional || e->m_Args[0]->m_Kind != Expr::Kind::Null)) {
            fail_nonthrowing(
                s, "E0102",
                "a repeat literal requires a copyable element type or the constant `null`",
                e->m_Span);
            return;
        }
        expression(e->m_Args[0], *expected->m_Element);
        if (aborted()) {
            return;
        }
        e->m_Type = *expected;
        break;
    }
    case Expr::Kind::Index: {
        if (e->m_RangeIndex) {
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
            PlaceMark base{place_operands, e->m_Args[0].Get()};
            array_base(e->m_Args[0]);
        }
        if (aborted()) {
            return;
        }
        check_index_operand(e->m_Args[1]);
        if (aborted()) {
            return;
        }
        const auto& base = e->m_Args[0]->m_Type;
        if (e->m_Args[1]->m_Constant && !base.m_LengthExpr && base.m_Length != Type::k_Unsized &&
            *e->m_Args[1]->m_Constant >= static_cast<Wide>(base.m_Length)) {
            fail_nonthrowing(s, "E0501", "constant index is out of bounds for " + base.m_Name,
                             e->m_Args[1]->m_Span);
            return;
        }
        e->m_Type = *base.m_Element;
        if (e->m_Args[0]->m_PackedAlign != 0) {
            // H3.2a: an element of an array field of a packed record.
            const uint64_t natural = natural_alignment(e->m_Type);
            e->m_PackedAlign = e->m_Args[0]->m_PackedAlign < natural ? e->m_Args[0]->m_PackedAlign : 0;
        }
        e->m_IsPlace = true;
        e->m_MutablePlace = e->m_Args[0]->m_MutablePlace;
        raw_value_check(*e);
        break;
    }
    case Expr::Kind::Length:
        std::fputs("internal error: length expression checked twice\n", stderr);
        std::fflush(stderr);
        std::abort();
    case Expr::Kind::Subslice:
        std::fputs("internal error: slice expression checked twice\n", stderr);
        std::fflush(stderr);
        std::abort();
    case Expr::Kind::Variant: {
        if (expected && e->m_Args.empty() && flag_literal(e, *expected)) {
            break;
        }
        if (aborted()) {
            return;
        }
        if (expected && expected->m_Form == Type::Form::Result && !e->m_ResultConstructor) {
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
        auto variant = variant_named(e->m_Text, e->m_Span, instance, e.Get());
        if (aborted()) {
            return;
        }
        if (!variant) {
            fail_nonthrowing(s, "E0102", "unknown enum constructor", e->m_Span);
            return;
        }
        e->m_Type = variant->first->m_Type;
        e->m_Symbol = static_cast<int>(variant->second);
        {
            const Enumeration& base =
                variant->first->m_InstanceOf ? *variant->first->m_InstanceOf : *variant->first;
            if (!e->m_Text.starts_with('.')) {
                if (const auto info = FindDeprecation(base.m_Annotations)) {
                    EmitDeprecationWarning(program, unit, s, e->m_Span, base.m_Name, *info,
                                             &base);
                }
            }
            WarnVariantDeprecated(program, unit, s, *variant->first, variant->second, e->m_Span);
        }
        links_.IndexVariant(e->m_Text, e->m_Span, *variant->first, variant->second);
        std::set<size_t> seen;
        for (size_t i = 0; i < e->m_Args.size(); ++i) {
            auto [field, index] = variant_field(*variant->first, variant->second,
                                                e->m_FieldNames[i], e->m_Args[i]->m_Span);
            if (aborted() || !field) {
                return;
            }
            if (!seen.insert(index).second) {
                fail_nonthrowing(s, "E0101", "duplicate enum initializer field", e->m_Args[i]->m_Span);
                return;
            }
            e->m_FieldIndices.push_back(index);
            if (i < checked.size() && checked[i]) {
                coerce(e->m_Args[i], field->m_Type);
            } else {
                expression(e->m_Args[i], field->m_Type);
            }
            if (aborted()) {
                return;
            }
        }
        if (seen.size() != variant->first->m_Variants[variant->second].m_Fields.size()) {
            fail_nonthrowing(s, "E0103", "missing required enum payload field", e->m_Span);
            return;
        }
        break;
    }
    case Expr::Kind::New: {
        const bool fallible = e->m_Text == "try";
        if (e->m_Args[0]->m_Kind == Expr::Kind::Name && e->m_Args[0]->m_Text.starts_with("$closure")) {
            if (fallible) {
                fail_nonthrowing(s, "E0901", "`try new` of a closure is not supported yet",
                                 e->m_Span);
                return;
            }
            boxed_closure(e, expected, callback_result);
            break;
        }
        validate_qualification(e->m_Args[0]); // `new Pair<T> { .. }`: E0901 (R4c c1)
        if (aborted()) {
            return;
        }
        auto type = literal_type(*e->m_Args[0], {});
        if (aborted()) {
            return;
        }
        expression(e->m_Args[0], type);
        if (aborted()) {
            return;
        }
        // R4b b6 (spec 6): a ref struct's loans are scoped; never heap storage.
        if (e->m_Args[0]->m_Type.ContainsRefStruct()) {
            auto diagnostic = diagnostic_rules::error(
                s, diagnostic_rules::storage_boxed_ref_struct, e->m_Span,
                "a ref struct cannot be placed in owned storage (`new`)" +
                    BorrowedInstanceNote(program, e->m_Args[0]->m_Type),
                "allocate", "Store an owned value and borrow it locally when needed.");
            if (e->m_Args[0]->m_Span.m_Start < e->m_Args[0]->m_Span.m_End &&
                e->m_Args[0]->m_Span.m_End <= s.m_Text.size()) {
                diagnostic.m_Facts->m_Origin.push_back(
                    {"expression", s.Locate(e->m_Args[0]->m_Span), "this value carries a borrow"});
            }
            record_stop(s, std::move(diagnostic));
            return;
        }
        // DF.4a (D-C319): an owner drops its payload, so a linear one could only leak.
        if (e->m_Args[0]->m_Type.ContainsLinear()) {
            std::string message = "a linear value cannot be placed in owned storage (`new`)";
            message += LinearConsumeHint(program, e->m_Args[0]->m_Type);
            auto diagnostic = diagnostic_rules::error(
                s, diagnostic_rules::linear_storage, e->m_Span, std::move(message), "allocate",
                "Keep this value outside owned storage and consume it explicitly.");
            if (e->m_Args[0]->m_Span.m_Start < e->m_Args[0]->m_Span.m_End &&
                e->m_Args[0]->m_Span.m_End <= s.m_Text.size()) {
                diagnostic.m_Facts->m_Origin.push_back(
                    {"expression", s.Locate(e->m_Args[0]->m_Span),
                     "this value carries a linear obligation"});
            }
            record_stop(s, std::move(diagnostic));
            return;
        }
        // R5.1a: `new` allocates at the payload's alignment (no over-alignment refusal).
        e->m_Type = Type::Compose(Type::Form::Owner, std::move(type));
        if (fallible) {
            // args[1] = the `AllocError.out_of_memory` value the failure path returns.
            const auto* alloc_error = program.LangEnum(LangItem::AllocError);
            if (!alloc_error) {
                reject_try(
                    diagnostic_rules::try_allocation, *e,
                    "`try new` fails `AllocError`: `import std::memory::AllocError;`",
                    "Import std::memory::AllocError and check the enclosing failure contract.");
                return;
            }
            const Type error = alloc_error->m_Type;
            auto failure = make_expr();
            failure->m_Kind = Expr::Kind::Variant;
            failure->m_Text = ".out_of_memory";
            failure->m_Span = e->m_Span;
            e->m_Args.push_back(std::move(failure));
            expression(e->m_Args[1], error);
            if (aborted()) {
                return;
            }
            e->m_Type = Type::Result(std::move(e->m_Type), error);
        }
        break;
    }
    case Expr::Kind::PlaceValue:
        break;
    case Expr::Kind::Temporary:
        std::fputs("internal error: a receiver temporary was checked twice\n", stderr);
        std::fflush(stderr);
        std::abort();
    case Expr::Kind::Borrow:
        if (e->m_ParamsPack) {
            params_pack(e, expected);
            break;
        }
        if (e->m_Args[0]->m_Kind == Expr::Kind::Index && e->m_Args[0]->m_RangeIndex) {
            // L1 (D632): `&xs[a..b]` / `&mut xs[a..b]` is the view itself (`Slice` /
            // `SliceMut`), not a borrow of one.
            auto view = std::move(e->m_Args[0]);
            view->m_Span = e->m_Span;
            const int access = e->m_Text == "&mut" ? 1 : 0;
            e = std::move(view);
            subslice(e, expected, access);
            break;
        }
        allow_unsized = true;
        {
            PlaceMark operand{place_operands, e->m_Args[0].Get()};
            BorrowRoot borrow(borrowed_root, e->m_Args[0].Get());
            const auto& op_kind = e->m_Args[0]->m_Kind;
            std::optional<Type> operand_expected;
            if (e->m_Text == "&" && expected && expected->m_Form == Type::Form::SharedReference &&
                expected->m_Element && !expected->Slice() &&
                (op_kind == Expr::Kind::Integer || op_kind == Expr::Kind::Float ||
                 op_kind == Expr::Kind::Boolean || op_kind == Expr::Kind::Null ||
                 op_kind == Expr::Kind::Variant || op_kind == Expr::Kind::Initializer ||
                 op_kind == Expr::Kind::ArrayLiteral || op_kind == Expr::Kind::ArrayRepeat ||
                 op_kind == Expr::Kind::Unary)) {
                operand_expected = *expected->m_Element;
            }
            // A borrowed pointer or interface gives a concrete signature.
            // Otherwise keep the immediate generic bound's result, if any.
            if (expected && expected->Reference() && expected->m_Element &&
                expected->m_Element->SignatureLeaf()) {
                callback_result = expected->m_Element.get();
            }
            expression(e->m_Args[0], operand_expected, callback_result);
        }
        allow_unsized = false;
        if (aborted()) {
            return;
        }
        // A fat closure owner has no addressable Fn payload. Leave the borrow on
        // the owner for fn_interface_coercion, even when the signatures match.
        if (expected && expected->Reference() && e->m_Args[0]->m_Type.m_Form == Type::Form::Owner &&
            !IsOwnedInterfaceType(e->m_Args[0]->m_Type) &&
            *expected->m_Element == *e->m_Args[0]->m_Type.m_Element) {
            dereference_one(e->m_Args[0]);
            if (aborted()) {
                return;
            }
        }
        if (!e->m_Args[0]->m_IsPlace) {
            if (e->m_Text == "&" && e->m_Args[0]->m_Type.m_Name != "void" &&
                e->m_Args[0]->m_Type.m_Name != "never") {
                // DF.6b e8 (D-DF3): `&expr` on a value expression binds a statement temporary.
                auto temporary = make_expr();
                temporary->m_Kind = Expr::Kind::Temporary;
                temporary->m_Span = e->m_Args[0]->m_Span;
                temporary->m_Type = e->m_Args[0]->m_Type;
                temporary->m_Symbol = symbols_.FreshId(temporary->m_Span);
                if (aborted() || temporary->m_Symbol < 0) {
                    return;
                }
                temporary->m_IsPlace = true;
                temporary->m_Args.push_back(std::move(e->m_Args[0]));
                e->m_Args[0] = std::move(temporary);
            } else {
                fail_nonthrowing(s, "E0106", "a borrow requires an addressable place", e->m_Span);
                return;
            }
        }
        if (foreign_root(*e->m_Args[0]) >= 0) {
            // Spec 14: no safe reference to foreign storage (its lifetime, aliasing and
            // synchronization are the C side's); a raw address is the explicit form.
            fail_nonthrowing(s, "E0601",
                             "a safe reference to C storage cannot be formed; take `&raw` / "
                             "`&raw mut` in an `unsafe { }` block",
                             e->m_Span);
            return;
        }
        if (e->m_Text == "&mut" && !e->m_Args[0]->m_MutablePlace && !mutable_index(*e->m_Args[0])) {
            fail_nonthrowing(s, "E0104", "an exclusive borrow requires a mutable place", e->m_Span);
            return;
        }
        refuse_packed_borrow(*e->m_Args[0], "`" + e->m_Text + "`");
        if (aborted()) {
            return;
        }
        e->m_Type =
            Type::Compose(e->m_Text == "&mut" ? Type::Form::MutableReference : Type::Form::SharedReference,
                          e->m_Args[0]->m_Type);
        // An explicit borrow of a fixed array forms a view of the same mutability where one
        // is expected: `&a` a Slice<T>, `&mut a` a SliceMut<T>.
        if (expected && expected->Slice() && e->m_Type.m_Form == expected->m_Form &&
            e->m_Args[0]->m_Type.m_Form == Type::Form::Array &&
            *e->m_Args[0]->m_Type.m_Element == *expected->m_Element->m_Element) {
            e->m_Type = *expected;
        }
        break;
    case Expr::Kind::RawAddress: {
        // Spec 15 Raw memory rule 2: safe, no reference made (the borrow engine checks
        // only the place's move state, D579). `&raw mut` needs a mutable place.
        {
            // `&raw *p` / `&raw (*p).f[i]`: the projected `*p` is no access (op 2 safe form);
            // an index operand (`&raw a[*p]`) still reads.
            Expr* projected = e->m_Args[0].Get();
            while (projected->m_Kind == Expr::Kind::Member || projected->m_Kind == Expr::Kind::Index) {
                projected = projected->m_Args[0].Get();
            }
            const bool marked =
                projected->m_Kind == Expr::Kind::Dereference && raw_operands.insert(projected).second;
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
            PlaceMark operand{place_operands, e->m_Args[0].Get()};
            expression(e->m_Args[0]);
        }
        if (aborted()) {
            return;
        }
        const auto& place = *e->m_Args[0];
        if (!place.m_IsPlace) {
            fail_nonthrowing(s, "E0836", "`&raw` operand is not a place", e->m_Span);
            return;
        }
        refuse_bitfield_borrow(place, "`" + e->m_Text + "`");
        if (aborted()) {
            return;
        }
        const bool writable = e->m_Text == "&raw mut";
        if (writable && !place.m_MutablePlace && !mutable_index(*e->m_Args[0])) {
            if (foreign_root(place) >= 0) {
                fail_nonthrowing(s, "E0602",
                                 "`&raw mut` of read-only C storage (`extern C let`)", e->m_Span);
                return;
            }
            fail_nonthrowing(s, "E0104", "`&raw mut` requires a mutable place", e->m_Span);
            return;
        }
        e->m_Type = Type::Compose(writable ? Type::Form::Pointer : Type::Form::ConstPointer, place.m_Type);
        // Catalogue A23: the address of an Indirect parameter's slot may escape the call.
        const Expr* root = &place;
        while ((root->m_Kind == Expr::Kind::Member || root->m_Kind == Expr::Kind::Index) &&
               !root->m_Args[0]->m_Type.Reference()) {
            root = root->m_Args[0].Get();
        }
        if (root->m_Kind == Expr::Kind::Name && root->m_LinkName.Empty() && current_function) {
            for (auto& p : current_function->m_Parameters) {
                p.m_RawAddress = p.m_RawAddress || p.m_Symbol == root->m_Symbol;
            }
        }
        break;
    }
    case Expr::Kind::Dereference: {
        // `**p` reads through the reference stored at `*p`; no loan is copied out.
        PlaceMark operand{place_operands, e->m_Args[0].Get()};
        expression(e->m_Args[0]);
    }
        if (aborted()) {
            return;
        }
        if (e->m_Args[0]->m_Type.Pointer()) {
            // Spec 15 Raw memory rule 3 / history.md#raw-memory op 2: `*p` as a place (read,
            // write, projection) is unsafe; `&raw *p` (and `&raw (*p).f`) only computes an
            // address.
            if (unsafe_depth == 0 && !raw_operands.contains(e.Get())) {
                record_stop(
                    s,
                    diagnostic_rules::error(
                        s, diagnostic_rules::missing_unsafe, e->m_Span,
                        "dereferencing a raw pointer requires an `unsafe { }` block (the "
                        "pointer must be valid, aligned and point to a live value)",
                        "unsafe-operation",
                        "Verify the operation's safety requirements before introducing an unsafe "
                        "block."));
                return;
            }
            e->m_Type = *e->m_Args[0]->m_Type.m_Element;
            if (const auto opaque = program.m_Structures->find(e->m_Type.m_Name);
                e->m_Type.m_Form == Type::Form::Named && opaque != program.m_Structures->end() &&
                opaque->second->m_COpaque && !raw_operands.contains(e.Get())) {
                // HX1.5 (L622): a c opaque pointee (`Op*`, `H*` with `type H = Op;`) has no
                // size or value, so `*p` forms no place, as read / write refuse it.
                fail_nonthrowing(s, "E0607",
                                 "dereferencing needs a sized pointee; c opaque type '" +
                                     opaque->second->m_Name + "' has no size or value",
                                 e->m_Span);
                return;
            }
            e->m_IsPlace = true;
            e->m_MutablePlace = e->m_Args[0]->m_Type.m_Form == Type::Form::Pointer;
            raw_value_check(*e);
            break;
        }
        if (e->m_Args[0]->m_Type.InterfaceReference()) {
            fail_nonthrowing(s, "E0102",
                             "an interface reference " + display(e->m_Args[0]->m_Type) +
                                 " has no readable referent; call its methods",
                             e->m_Span);
            return;
        }
        if (!e->m_Args[0]->m_Type.Reference() && e->m_Args[0]->m_Type.m_Form != Type::Form::Owner) {
            fail_nonthrowing(s, "E0102", "dereferencing requires a safe reference", e->m_Span);
            return;
        }
        if (e->m_Args[0]->m_Type.m_Form == Type::Form::Owner) {
            auto value = std::move(e->m_Args[0]);
            dereference_one(value);
            if (aborted()) {
                return;
            }
            e = std::move(value);
            break;
        }
        e->m_Type = *e->m_Args[0]->m_Type.m_Element;
        e->m_IsPlace = true;
        e->m_MutablePlace =
            e->m_Args[0]->m_Type.m_Form == Type::Form::MutableReference && !through_shared(*e->m_Args[0]);
        break;
    case Expr::Kind::Move:
        expression(e->m_Args[0]);
        if (aborted()) {
            return;
        }
        check_move(*e);
        break;
    case Expr::Kind::Null:
        if (!expected || expected->m_Form != Type::Form::Optional) {
            fail_nonthrowing(s, "E0102", "null requires an expected optional type", e->m_Span);
            return;
        }
        e->m_Type = *expected;
        break;
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::PointerMethod: // made from a checked Call / MethodCall, never re-checked
        if (e->m_Text == "caller_location") {
            break;
        }
        std::fputs("internal error: expression checked twice\n", stderr);
        std::fflush(stderr);
        std::abort();
    case Expr::Kind::Integer:
        if (e->m_EmbedPending) {
            // Only load_program reads embed files; a bare parse + check never does.
            fail_nonthrowing(s, "E0891",
                             e->m_Literal == Expr::Literal::DirEntries
                                 ? "@build::embed_dir directory not read here (no package load)"
                                 : "@build::embed file not read here (no package load)",
                             e->m_Span);
            return;
        }
        if (e->m_Literal == Expr::Literal::Bytes) {
            // L4: `@build::embed` bytes are a static read-only `Slice<u8>` view.
            e->m_Type = embed_bytes_type();
        } else if (e->m_Literal == Expr::Literal::DirEntries) {
            // L4: `@build::embed_dir` entries are a static read-only
            // `Slice<(StringView, Slice<u8>)>` view.
            e->m_Type = embed_dir_type(program, unit, e->m_Span);
        } else if (e->m_Literal == Expr::Literal::Text) {
            // A string literal is a static view: typed without importing StringView.
            e->m_Type = StringViewType(program, s, e->m_Span);
        } else if (e->m_Literal == Expr::Literal::CText || e->m_Literal == Expr::Literal::WText) {
            // R6a.9f: a C string literal is a static CStr / WStr, no import needed
            // (SA.5: the lang item struct, its leaf auto-loaded by the parser).
            e->m_Type = LangItemType(
                program, e->m_Literal == Expr::Literal::CText ? LangItem::CStr : LangItem::WStr,
                s, e->m_Span);
        } else if (e->m_Literal != Expr::Literal::Number) {
            // The lexer already checked the scalar (E0008 / E0009); `text` is its value.
            e->m_Type = Type{e->m_Literal == Expr::Literal::Char ? "char" : "u8"};
            e->m_Constant = integer(*e, Type{"u32"});
        } else if (expected && expected->Floating()) {
            e->m_Type = *expected;
            e->m_FloatingConstant = floating(*e, e->m_Type);
        } else {
            e->m_Type = expected && expected->Integer() ? *expected : Type{"i32"};
            e->m_Constant = integer(*e, e->m_Type);
        }
        if (aborted()) {
            return;
        }
        break;
    case Expr::Kind::Float:
        e->m_Type = expected && expected->Floating() ? *expected : Type{"f64"};
        e->m_FloatingConstant = floating(*e, e->m_Type);
        if (aborted()) {
            return;
        }
        break;
    case Expr::Kind::Boolean:
        e->m_Type = Type{"bool"};
        e->m_Constant = e->m_Text == "true";
        break;
    case Expr::Kind::Name: {
        refuse_capture(e->m_Text, e->m_Span);
        if (aborted()) {
            return;
        }
        if (auto* closure = capturing_closure(e->m_Text, e->m_Span)) {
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
        if (variant_named(e->m_Text, e->m_Span, expected, e.Get())) {
            e->m_Kind = Expr::Kind::Variant;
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
        if (auto* named = named_function_value(e->m_Text, e->m_Span)) {
            refuse_builtin_reference(*named, e->m_Span);
            if (aborted()) {
                return;
            }
            inherit_target_features(*named);
            if (named->m_Closure) {
                const ClosureContext ctx = ClosureContextOf(expected.ptr, callback_result.ptr);
                const bool filled_params = FillClosureContext(s, current_function, *named, ctx, e->m_Span);
                if (aborted()) {
                    return;
                }
                infer_closure(*named, ctx.result ? ExpectedType(&*ctx.result) : ExpectedType{},
                              filled_params);
                if (aborted()) {
                    return;
                }
                if (named->m_AsyncFunction && !(expected && expected->FnPointer())) {
                    const Type op_type = EnsureAsyncOperation(program, unit, s, *named);
                    if (aborted()) {
                        return;
                    }
                    if (op_type.ContainsBorrow()) {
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
                if (named->m_Result.ContainsBorrow() && !named->m_BorrowSource) {
                    ValidateClosureBorrowResult(s, *named, named->m_Result);
                    if (aborted()) {
                        return;
                    }
                }
            } else {
                infer_closure(*named, expected && expected->FnPointer()
                                          ? ExpectedType(expected->m_Element.get())
                                          : callback_result);
                if (aborted()) {
                    return;
                }
            }
            // R4d d2: a named function as a value is its `fn(..)` pointer.
            if (e->m_TypeArgs && !e->m_TypeArgsOnType && named->m_Generics.empty()) {
                fail_nonthrowing(s, "E0102",
                                 "'" + e->m_Text + "' is not generic; drop the type arguments",
                                 GenericNameSpan(s, *e));
                return;
            }
            // RF2.d.7 (Veyl): a non-capturing literal naming the enclosing fn's type params
            // (`fn(p: &mut Pass<B>) {..}`) is that fn's own instance, `$closure<N><B..>`,
            // as a capturing one is (D755); each instance of the fn substitutes it.
            if (!e->m_TypeArgs && parametric_closure(*named)) {
                TypeArguments args;
                for (const auto& g : named->m_Generics) {
                    args.push_back({Type{g.m_Name}, nullptr, e->m_Span});
                }
                e->m_TypeArgs = std::make_shared<const TypeArguments>(std::move(args));
            }
            if (!e->m_TypeArgs && !e->m_TypeArgsOnType && !named->m_Generics.empty() &&
                !named->m_Closure && !parametric_closure(*named) && expected) {
                const Type* sig = nullptr;
                if (expected->FnPointer()) {
                    sig = &*expected;
                } else if ((expected->Reference() || expected->m_Form == Type::Form::Owner) &&
                           expected->m_Element && expected->m_Element->FnInterface()) {
                    sig = expected->m_Element.get();
                }
                if (sig && sig->m_Params && sig->m_Element &&
                    sig->m_Params->size() == named->m_Parameters.size()) {
                    Bindings bound(named->m_Generics.size());
                    bool matched = true;
                    for (size_t i = 0; i < named->m_Parameters.size() && matched; ++i) {
                        matched =
                            unify(*named, named->m_Parameters[i].m_Type, (*sig->m_Params)[i], bound);
                        if (aborted()) {
                            return;
                        }
                    }
                    if (matched) {
                        matched = unify(*named, named->m_Result, *sig->m_Element, bound);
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
                            args.push_back({std::move(arg), nullptr, e->m_Span, true});
                        }
                        e->m_TypeArgs = std::make_shared<const TypeArguments>(std::move(args));
                    }
                }
            }
            const bool instance = e->m_TypeArgs && !named->m_Generics.empty();
            e->m_Type = instance ? generic_function_value(e, *named)
                               : function_pointer_of(*named, e->m_Span);
            if (aborted()) {
                return;
            }
            links_.IndexCall(*e, *named, false);
            if (const auto info = FindDeprecation(named->m_Annotations)) {
                EmitDeprecationWarning(program, unit, s, e->m_Span, named->m_Name, *info, named);
            }
            // A generic instance keeps the link name generic_call recorded; inside a
            // generic body none is recorded and the clone substitutes it.
            if (!instance || e->m_LinkName.Empty()) {
                e->m_LinkName = named->m_LinkName;
            }
            e->m_Symbol = -1;
            e->m_DynSlot = Expr::k_FnPointerSlot;
            e->m_IsPlace = false;
            e->m_MutablePlace = false;
            break;
        }
        if (aborted()) {
            return;
        }
        {
            // `m::C.x.y` (PF1.c debt): the parser folds the dots into the name; a qualified
            // constant / static has no dotted member, so check it as `(m::C).x.y`.
            if (const auto dot = qualified_value_end(e->m_Text); dot != std::string::npos) {
                std::vector<std::string> fields;
                for (auto begin = dot + 1;;) {
                    const auto next = e->m_Text.find('.', begin);
                    fields.push_back(e->m_Text.substr(begin, next - begin));
                    if (next == std::string::npos) {
                        break;
                    }
                    begin = next + 1;
                }
                e->m_Text.resize(dot);
                for (auto& name : fields) {
                    auto member = make_expr();
                    member->m_Kind = Expr::Kind::Member;
                    member->m_Text = std::move(name);
                    member->m_Span = e->m_Span;
                    member->m_Args.push_back(std::move(e));
                    e = std::move(member);
                }
                expression(e, expected);
                return;
            }
        }
        if (!scopes.HasLocalRoot(e->m_Text) && !e->m_TypeArgs) {
            if (const GenericParam* p = ConstParameter(program, e->m_Text)) {
                e->m_Type = *p->m_ConstType;
                e->m_Symbol = -1;
                e->m_Constant.Reset();
                e->m_FloatingConstant.reset();
                e->m_LinkName.Clear();
                e->m_IsPlace = false;
                e->m_MutablePlace = false;
                if (IsConstArgument(p->m_Type)) {
                    e->m_Constant = const_argument_value(p->m_Type);
                }
                break;
            }
        }
        const auto& b = lookup(e->m_Text, e->m_Span);
        if (aborted()) {
            return;
        }
        if (b.foreign && unsafe_depth == 0) {
            // Spec 14: C may alias or synchronize on it; reads and writes are unsafe.
            const auto message =
                "access to C storage '" + e->m_Text + "' requires an `unsafe { }` block";
            if (borrowed_root == e.Get()) {
                auto diagnostic = diagnostic_rules::error(
                    s, diagnostic_rules::foreign_borrow, e->m_Span, message, "borrow-c-storage",
                    "Even in an unsafe block, C storage cannot supply a safe reference or view.");
                diagnostic.m_Facts->m_Place = e->m_Text;
                record_stop(s, std::move(diagnostic));
                return;
            }
            auto diagnostic = diagnostic_rules::error(
                s, diagnostic_rules::missing_storage_unsafe, e->m_Span, message, "access-c-storage",
                "Verify the lifetime, aliasing and synchronization requirements of the C storage.");
            diagnostic.m_Facts->m_Place = e->m_Text;
            record_stop(s, std::move(diagnostic));
            return;
        }
        links_.IndexName(*e);
        if (b.view) {
            view_constant_use(*e, *b.view);
            break;
        }
        if (b.composite) {
            e = composite_use(*b.composite->m_Expr, e->m_Span);
            break;
        }
        if (const_for_symbols.contains(b.id) && !allow_meta_receiver) {
            const ConstForHandle h = const_for_symbols.at(b.id);
            const char* kind_name = h == ConstForHandle::Variant  ? "Variant"
                                    : h == ConstForHandle::Method ? "Method"
                                                                  : "Field";
            fail_nonthrowing(s, "E0805",
                             std::string("compile-time descriptor '") + e->m_Text +
                                 "' cannot leave `const for` (call `meta::" + kind_name +
                                 "` methods directly on it)",
                             e->m_Span);
            return;
        }
        if (async_let_polls.contains(b.id) && !allow_async_let_await) {
            fail_nonthrowing(s, "E0102",
                             "`async let` binding '" + e->m_Text +
                                 "' can only be consumed with `await " + e->m_Text + "`",
                             e->m_Span);
            return;
        }
        e->m_Type = b.type;
        e->m_Symbol = b.id;
        e->m_Constant = b.constant;
        e->m_FloatingConstant = b.floating_constant;
        e->m_LinkName = b.link_name;
        e->m_IsPlace = true;
        e->m_MutablePlace = b.mut;
        break;
    }
    case Expr::Kind::Initializer: {
        if (e->m_Text == "$tuple") {
            const Structure* want = expected ? TupleStructure(program, *expected) : nullptr;
            if (want && want->m_Fields.size() != e->m_Args.size()) {
                fail_nonthrowing(s, "E0102",
                                 "tuple literal has " + std::to_string(e->m_Args.size()) +
                                     " elements; expected " + std::to_string(want->m_Fields.size()),
                                 e->m_Span);
                return;
            }
            std::vector<Type> elements;
            elements.reserve(e->m_Args.size());
            e->m_FieldIndices.reserve(e->m_Args.size());
            for (size_t i = 0; i < e->m_Args.size(); ++i) {
                const std::optional<Type> elem_expected =
                    want ? std::optional<Type>{want->m_Fields[i].m_Type} : std::nullopt;
                expression(e->m_Args[i], elem_expected);
                if (aborted()) {
                    return;
                }
                if (e->m_Args[i]->m_Type.m_Name == "void") {
                    fail_nonthrowing(s, "E0102", "tuple elements must be value types",
                                     e->m_Args[i]->m_Span);
                    return;
                }
                elements.push_back(e->m_Args[i]->m_Type);
                e->m_FieldIndices.push_back(i);
            }
            e->m_Type = MakeTuple(program, &unit, std::move(elements), e->m_Span);
            break;
        }
        std::vector<bool> checked;
        auto inferred = infer_literal(e, expected, checked);
        if (aborted()) {
            return;
        }
        if (!inferred) {
            const auto resolved = variant_named(e->m_Text, e->m_Span, expected, e.Get());
            if (aborted()) {
                return;
            }
            if (resolved) {
                e->m_Kind = Expr::Kind::Variant;
                expression(e, expected);
                return;
            }
        }
        if (inferred) {
            e->m_Type = std::move(*inferred);
        } else if (!e->m_Text.empty()) {
            e->m_Type = literal_type(*e, expected);
            if (aborted()) {
                return;
            }
        } else if (expected) {
            e->m_Type = *expected;
        } else {
            fail_nonthrowing(s, "E0102",
                             "unnamed initializer requires an expected nominal struct type",
                             e->m_Span);
            return;
        }
        auto found = program.m_Structures->find(e->m_Type.m_Name);
        if (found == program.m_Structures->end()) {
            fail_nonthrowing(s, "E0102", "initializer requires a nominal struct type", e->m_Span);
            return;
        }
        const auto& structure = *found->second;
        if (structure.m_Tuple) {
            fail_nonthrowing(s, "E0102",
                             "tuple type '" + display_type(e->m_Type) +
                                 "' cannot be initialized with '{ ... }'; use '(a, b)'",
                             e->m_Span);
            return;
        }
        if (e->m_Text.empty() || (!e->m_TypeArgs && structure.m_InstanceOf)) {
            const Structure& base = structure.m_InstanceOf ? *structure.m_InstanceOf : structure;
            if (const auto info = FindDeprecation(base.m_Annotations)) {
                EmitDeprecationWarning(program, unit, s, e->m_Span, base.m_Name, *info, &base);
            }
        }
        links_.IndexInitializer(*e);
        std::set<size_t> seen;
        for (size_t i = 0; i < e->m_Args.size(); ++i) {
            ProbeInitializer(program, unit, *e, i);
            auto [f, index] = field(e->m_Type, e->m_FieldNames[i], e->m_Args[i]->m_Span);
            if (aborted() || !f) {
                return;
            }
            if (!seen.insert(index).second) {
                fail_nonthrowing(s, "E0101", "duplicate initializer field '" + f->m_Name + "'",
                                 e->m_Args[i]->m_Span);
                return;
            }
            {
                Span fspan = IdentifierBefore(s.m_Text, e->m_Args[i]->m_Span.m_Start, ':');
                if (fspan.m_End <= fspan.m_Start) {
                    fspan = e->m_Args[i]->m_Span;
                }
                WarnFieldDeprecated(program, unit, s, structure, index, fspan);
            }
            e->m_FieldIndices.push_back(index);
            if (i < checked.size() && checked[i]) {
                coerce(e->m_Args[i], f->m_Type);
            } else {
                expression(e->m_Args[i], f->m_Type);
            }
            if (aborted()) {
                return;
            }
            if (!structure.m_CUnion) {
                bit_constant(layout::BitWidth(*f), f->m_Type, *e->m_Args[i]); // L18
                if (aborted()) {
                    return;
                }
            }
        }
        if (structure.m_CUnion) {
            // Spec section 15: a `c union` initializer names exactly one member (safe).
            if (e->m_Args.size() != 1) {
                fail_nonthrowing(s, "E0103",
                                 "c union initializer must name exactly one member, got " +
                                     std::to_string(e->m_Args.size()),
                                 e->m_Span);
                return;
            }
            break;
        }
        for (size_t i = 0; i < structure.m_Fields.size(); ++i) {
            if (seen.contains(i)) {
                continue;
            }
            auto value = field_default(structure, i, e->m_Span);
            if (aborted()) {
                return;
            }
            if (value) {
                e->m_FieldNames.push_back(structure.m_Fields[i].m_Name);
                e->m_FieldIndices.push_back(i);
                e->m_Args.push_back(std::move(value));
                continue;
            }
            fail_nonthrowing(s, "E0103",
                             "missing required initializer field '" + structure.m_Fields[i].m_Name +
                                 "'" +
                                 (e->m_RestDefaults ? " (`..` fills only fields with a default)"
                                                   : ""),
                             e->m_Span);
            return;
        }
        break;
    }
    case Expr::Kind::Member: {
        {
            PlaceMark base{place_operands, e->m_Args[0].Get()};
            expression(e->m_Args[0]);
        }
        if (aborted()) {
            return;
        }
        member_of_checked_base(e);
        break;
    }
    case Expr::Kind::Call:
    case Expr::Kind::MethodCall: {
        // D671: a deferred const item's layout query folds like in a body.
        if (constant_initializer && e->m_Kind == Expr::Kind::Call &&
            ((LayoutQueryName(program, unit, *e) && memory_intrinsic(e)) ||
             (meta_builtin_name(e->m_Text) == "has_hidden" && meta_builtin(e)))) {
            break;
        }
        if (aborted()) {
            return;
        }
        if (e->m_Kind == Expr::Kind::Call && int_method(e)) {
            break; // H7.1 `T.from_be(v)` / `T.from_le_bytes(b)` ..
        }
        if (aborted()) {
            return;
        }
        if (e->m_Kind == Expr::Kind::Call && simd_method(e)) {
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
            if (e->m_Kind == Expr::Kind::Call && !scopes.HasLocalRoot(e->m_Text)) {
                auto* found = find_function(e->m_Text, e->m_Span);
                if (aborted()) {
                    return;
                }
                if (!found) {
                    FailLookup(program, unit, e->m_Text, e->m_Span, MissingLookup::kFunction);
                    return;
                }
            }
            fail_nonthrowing(
                s, "E0901",
                "constant requires a scalar constant expression; function evaluation is "
                "not implemented",
                e->m_Span);
            return;
        }
        if (char_from_u32(*e)) {
            // The one checked u32 -> char entry (D535): a Cast to char?, null when the value
            // is a surrogate or above 0x10FFFF.
            if (e->m_Args.size() != 1) {
                fail_nonthrowing(s, "E0127", "char.from_u32 takes one u32", e->m_Span);
                return;
            }
            expression(e->m_Args[0], Type{"u32"});
            if (aborted()) {
                return;
            }
            if (const auto& value = e->m_Args[0]->m_Constant;
                value && (*value > 0x10ffff || (*value >= 0xd800 && *value <= 0xdfff))) {
                fail_nonthrowing(s, "E0501", "constant is not a Unicode scalar value", e->m_Span);
                return;
            }
            e->m_Kind = Expr::Kind::Cast;
            e->m_Text.clear();
            e->m_Type = Type::Compose(Type::Form::Optional, Type{"char"});
            e->m_CastType = e->m_Type;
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
                        s, diagnostic_rules::missing_unsafe, e->m_Span,
                        "StringView.from_utf8_unchecked requires an `unsafe { }` block",
                        "unsafe-operation",
                        "Verify the operation's safety requirements before introducing an unsafe "
                        "block."));
                return;
            }
            if (e->m_Args.size() != 1) {
                fail_nonthrowing(s, "E0127",
                                 "StringView.from_utf8_unchecked takes one Slice<u8>", e->m_Span);
                return;
            }
            expression(e->m_Args[0], Type::Compose(Type::Form::SharedReference,
                                                 Type::Array(Type{"u8"}, Type::k_Unsized)));
            if (aborted()) {
                return;
            }
            const Type sv_type = StringViewType(program, s, e->m_Span);
            if (aborted()) {
                return;
            }
            e->m_Kind = Expr::Kind::Cast;
            e->m_Text.clear();
            e->m_Type = sv_type;
            e->m_CastType = e->m_Type;
            // D776: the view keeps the slice's bytes and its loans (src/borrow/evaluate.cc).
            break;
        }
        if (e->m_Kind == Expr::Kind::Call) {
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
        if (e->m_Kind == Expr::Kind::Call && e->m_Text == "static_assert" && !scopes.HasLocalRoot(e->m_Text)) {
            // D670: a module item or block statement only, never a value.
            if (e.Get() != assert_statement) {
                fail_nonthrowing(
                    s, "E0102",
                    "static_assert is a module item or block statement, not an expression",
                    e->m_Span);
                return;
            }
            // c-raw-mem-ed4: keep the folded condition for LSP hover; lowering reads only
            // the `true` constant.
            static_assertion(e, true);
            break;
        }
        if (e->m_Kind == Expr::Kind::Call && e->m_Text == "assert" && !scopes.HasLocalRoot(e->m_Text) &&
            !functions.contains("assert")) {
            assertion(e);
            break;
        }
        if (raw_view_call(*e)) {
            raw_view(e);
            break;
        }
        if (e->m_Kind == Expr::Kind::Call) {
            refuse_capture(e->m_Text, e->m_Span);
            if (aborted()) {
                return;
            }
        }
        if (e->m_Kind == Expr::Kind::Call && e->m_Args.empty() && constant_receiver(e->m_Text)) {
            const auto dot = e->m_Text.find_last_of('.');
            auto object = make_expr();
            object->m_Kind = Expr::Kind::Name;
            object->m_Text = e->m_Text.substr(0, dot);
            object->m_ModuleSegments = e->m_ModuleSegments; // RF1.j `vk::E.V.raw()`
            e->m_ModuleSegments = 0;
            object->m_Span = e->m_Span;
            e->m_Text = e->m_Text.substr(dot + 1);
            e->m_Kind = Expr::Kind::MethodCall;
            e->m_Args.insert(e->m_Args.begin(), std::move(object));
        }
        if (e->m_Kind == Expr::Kind::Call && scopes.HasLocalRoot(e->m_Text) &&
            e->m_Text.find('.') != std::string::npos) {
            auto dot = e->m_Text.find_last_of('.');
            auto object = make_expr();
            object->m_Kind = Expr::Kind::Name;
            object->m_Text = e->m_Text.substr(0, dot);
            object->m_Span = e->m_Span;
            invalidate_hint(e.Get());
            e->m_Text = e->m_Text.substr(dot + 1);
            e->m_Kind = Expr::Kind::MethodCall;
            e->m_Args.insert(e->m_Args.begin(), std::move(object));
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
        bool instance = e->m_Kind == Expr::Kind::MethodCall;
        // A local with this name shadows the module function, but is not callable.
        for (auto i = scopes.ReverseBegin(); i != scopes.ReverseEnd(); ++i) {
            if (!instance && i->contains(e->m_Text)) {
                fail_nonthrowing(s, "E0102", "binding '" + e->m_Text + "' is not callable", e->m_Span);
                return;
            }
        }
        if (instance && (e->m_Text == "as_ptr" || e->m_Text == "as_mut_ptr")) {
            // H2.2c (D573): a view's data pointer, safe (no access). Slices only; an
            // array's first element is `&raw a[0]`.
            if (auto receiver_type = hint(e->m_Args[0]);
                receiver_type && receiver_type->Slice()) {
                const bool mut = e->m_Text == "as_mut_ptr";
                if (mut && receiver_type->m_Form != Type::Form::MutableReference) {
                    fail_nonthrowing(s, "E0102",
                                     "as_mut_ptr() needs a SliceMut<T>; use as_ptr()", e->m_Span);
                    return;
                }
                if (e->m_Args.size() != 1 || e->m_TypeArgs) {
                    fail_nonthrowing(s, "E0127", e->m_Text + "() takes no arguments", e->m_Span);
                    return;
                }
                array_base(e->m_Args[0]);
                if (aborted()) {
                    return;
                }
                e->m_Kind = Expr::Kind::PointerMethod;
                e->m_Type = Type::Compose(mut ? Type::Form::Pointer : Type::Form::ConstPointer,
                                        *receiver_type->m_Element->m_Element);
                e->m_IsPlace = false;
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
        if (instance && pointer_method_info(e->m_Text)) {
            auto receiver_type = hint(e->m_Args[0]);
            if (aborted()) {
                return;
            }
            if (receiver_type && receiver_type->Pointer()) {
                pointer_method(e);
                break;
            }
        }
        Function* function = nullptr;
        const auto builtin =
            instance ? array_method(hint(e->m_Args[0]).value_or(Type{}), e->m_Text) : std::nullopt;
        if (aborted()) {
            return;
        }
        if (builtin && e->m_TypeArgs) {
            fail_nonthrowing(s, "E0127",
                             "'" + e->m_Text + "' is not generic; drop the type arguments", e->m_Span);
            return;
        }
        if (builtin && e->m_Text == "slice") {
            // L1 (D-C205): one way to slice; the method is gone, no compat.
            fail_nonthrowing(s, "E0102",
                             "arrays and views have no method 'slice'; slice with `xs[a..b]`",
                             e->m_Span);
            return;
        }
        if (builtin && (e->m_Text == "bytes" || e->m_Text == "byte_len")) {
            // A StringView accessor: a Cast node (no new node kind), lowered as the view
            // itself (`bytes`) or its length field (`byte_len`).
            if (e->m_Args.size() != 1) {
                fail_nonthrowing(s, "E0127", e->m_Text + "() takes no arguments", e->m_Span);
                return;
            }
            expression(e->m_Args[0]);
            if (aborted()) {
                return;
            }
            dereference(e->m_Args[0]);
            if (aborted()) {
                return;
            }
            e->m_Kind = Expr::Kind::Cast;
            e->m_Type = *builtin;
            break;
        }
        if (builtin) {
            if (e->m_Args.size() != 1) {
                fail_nonthrowing(s, "E0127", "len() takes no arguments", e->m_Span);
                return;
            }
            array_base(e->m_Args[0]);
            if (aborted()) {
                return;
            }
            e->m_Kind = Expr::Kind::Length;
            e->m_Type = Type{"usize"};
            break;
        }
        const auto operator_method = operator_methods.find(e.Get());
        const bool from_operator = operator_method != operator_methods.end();
        if (from_operator) {
            function = operator_method->second; // c7: the operand types chose it
            // A scalar receiver (`2.0 * v`, D735) types an untyped literal left operand;
            // so does a flag set (`.a | .b`, L-6 D1045).
            const Type& self = function->m_Parameters[0].m_Type;
            const auto flag = flag_receivers.find(e.Get());
            expression(e->m_Args[0],
                       flag != flag_receivers.end() ? std::optional<Type>{flag->second}
                       : self.m_Form == Type::Form::Named && self.Numeric() ? std::optional<Type>{self}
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
                expression(e->m_Args[0]);
            }
            if (aborted()) {
                return;
            }
            // R9: a reference to an interface reference (`if let r = &mut self.hook` over
            // `(&mut I)?`) calls through the inner one: read it in place, no move.
            while (e->m_Args[0]->m_Type.Reference() && e->m_Args[0]->m_Type.m_Element &&
                   (e->m_Args[0]->m_Type.m_Element->InterfaceReference() ||
                    IsOwnedInterfaceType(*e->m_Args[0]->m_Type.m_Element))) {
                auto deref = make_expr();
                deref->m_Kind = Expr::Kind::Dereference;
                deref->m_Span = e->m_Args[0]->m_Span;
                deref->m_Type = *e->m_Args[0]->m_Type.m_Element;
                deref->m_IsPlace = true;
                deref->m_MutablePlace = e->m_Args[0]->m_Type.m_Form == Type::Form::MutableReference &&
                                       !through_shared(*e->m_Args[0]);
                deref->m_Args.push_back(std::move(e->m_Args[0]));
                e->m_Args[0] = std::move(deref);
            }
            const Field* callee = nullptr;
            for (size_t deref_steps = 0;; ++deref_steps) {
                if (deref_steps > 0) {
                    if (e->m_Text == "as_ptr" || e->m_Text == "as_mut_ptr") {
                        if (e->m_Args[0]->m_Type.Slice()) {
                            const bool mut = e->m_Text == "as_mut_ptr";
                            if (mut && e->m_Args[0]->m_Type.m_Form != Type::Form::MutableReference) {
                                fail_nonthrowing(
                                    s, "E0102", "as_mut_ptr() needs a SliceMut<T>; use as_ptr()",
                                    e->m_Span);
                                return;
                            }
                            if (e->m_Args.size() != 1 || e->m_TypeArgs) {
                                fail_nonthrowing(s, "E0127", e->m_Text + "() takes no arguments",
                                                 e->m_Span);
                                return;
                            }
                            array_place(e->m_Args[0]);
                            if (aborted()) {
                                return;
                            }
                            e->m_Kind = Expr::Kind::PointerMethod;
                            e->m_Type = Type::Compose(mut ? Type::Form::Pointer : Type::Form::ConstPointer,
                                                    *e->m_Args[0]->m_Type.m_Element->m_Element);
                            e->m_IsPlace = false;
                            break;
                        }
                    }
                    if (const auto post_builtin = array_method(e->m_Args[0]->m_Type, e->m_Text)) {
                        if (e->m_TypeArgs) {
                            fail_nonthrowing(
                                s, "E0127",
                                "'" + e->m_Text + "' is not generic; drop the type arguments",
                                e->m_Span);
                            return;
                        }
                        if (e->m_Text == "bytes" || e->m_Text == "byte_len") {
                            if (e->m_Args.size() != 1) {
                                fail_nonthrowing(s, "E0127", e->m_Text + "() takes no arguments",
                                                 e->m_Span);
                                return;
                            }
                            dereference(e->m_Args[0]);
                            if (aborted()) {
                                return;
                            }
                            e->m_Kind = Expr::Kind::Cast;
                            e->m_Type = *post_builtin;
                            break;
                        }
                        if (e->m_Text == "len") {
                            if (e->m_Args.size() != 1) {
                                fail_nonthrowing(s, "E0127", "len() takes no arguments", e->m_Span);
                                return;
                            }
                            array_place(e->m_Args[0]);
                            if (aborted()) {
                                return;
                            }
                            e->m_Kind = Expr::Kind::Length;
                            e->m_Type = Type{"usize"};
                            break;
                        }
                    }
                }
                if (IsOwnedInterfaceType(e->m_Args[0]->m_Type) && !e->m_Args[0]->m_Type.OwnedClosure()) {
                    const bool mut_recv = !e->m_Args[0]->m_IsPlace || e->m_Args[0]->m_MutablePlace ||
                                          index_places.contains(e->m_Args[0].Get());
                    const Type recv_ref =
                        Type::Compose(mut_recv ? Type::Form::MutableReference : Type::Form::SharedReference,
                                      *e->m_Args[0]->m_Type.m_Element);
                    function = dyn_method(recv_ref, e->m_Text, e->m_Span);
                    if (aborted()) {
                        return;
                    }
                    break;
                }
                function = method_or_field(e->m_Args[0]->m_Type, e->m_Text, e->m_Span, &callee, false);
                if (aborted()) {
                    return;
                }
                if (function || callee) {
                    break;
                }
                if (deref_steps >= max_deref_steps) {
                    fail_nonthrowing(s, "E0102",
                                     "deref recursion limit (" + std::to_string(max_deref_steps) +
                                         ") reached while looking up method '" + e->m_Text + "'",
                                     e->m_Span);
                    return;
                }
                const bool deref_ok = try_deref_step(e->m_Args[0], e->m_Span);
                if (aborted()) {
                    return;
                }
                const bool raw_ok =
                    deref_ok || try_raw_pointer_deref_step(e->m_Args[0], e->m_Span,
                                                           "method call '" + e->m_Text + "'");
                if (aborted()) {
                    return;
                }
                if (!raw_ok) {
                    function =
                        method_or_field(e->m_Args[0]->m_Type, e->m_Text, e->m_Span, &callee, true);
                    if (aborted()) {
                        return;
                    }
                    break;
                }
            }
            if (!function && !callee && e->m_Kind != Expr::Kind::MethodCall) {
                break;
            }
            if (callee) {
                // CI.3 (D-CI3-2): no method `f`, a fn-pointer field `f`: `v.f(x)` is
                // `(v.f)(x)` with the same checks (E0830 unsafe for C, arity, types).
                auto member = make_expr();
                member->m_Kind = Expr::Kind::Member;
                member->m_Text = e->m_Text;
                member->m_Span = e->m_Span;
                member->m_Args.push_back(std::move(e->m_Args[0]));
                member_of_checked_base(member);
                if (aborted()) {
                    return;
                }
                e->m_Args[0] = std::move(member);
                e->m_Kind = Expr::Kind::Call;
                e->m_Text.clear();
                fn_pointer_call(e, true);
                break;
            }
            if (function && !function->m_Receiver) {
                fail_nonthrowing(s, "E0102",
                                 "a factory/static method requires a type-qualified call", e->m_Span);
                return;
            }
        } else {
            function = find_function(e->m_Text, e->m_Span);
            if (aborted()) {
                return;
            }
            if (const auto* param = static_bound_param(e->m_Text);
                param && function && function->m_LinkName.starts_with("crux_bound$")) {
                e->m_CastType = param->m_Type; // R4-1: lowering picks T's fn per instance
            }
        }
        if (!function) {
            if (instance) {
                ProbeMember(program, unit, e->m_Args[0]->m_Type, e->m_Text);
            } else {
                ProbeName(program, unit, scopes, symbols_, e->m_Text);
            }
            FailLookup(program, unit, e->m_Text, e->m_Span, MissingLookup::kFunction);
            return;
        }
        const bool is_meta_std = program.BuiltinFamily(*function) == BuiltinFamily::Meta;
        const bool meta_field_builtin = is_meta_std && function->m_Name.starts_with("Field.");
        const bool meta_variant_builtin = is_meta_std && function->m_Name.starts_with("Variant.");
        const bool meta_method_builtin = is_meta_std && function->m_Name.starts_with("Method.");
        const bool meta_type_builtin = is_meta_std && function->m_Name.starts_with("Type.");
        if (instance && !e->m_Args.empty() && e->m_Args[0]->m_Kind == Expr::Kind::Name &&
            const_for_symbols.contains(e->m_Args[0]->m_Symbol)) {
            const ConstForHandle handle_kind = const_for_symbols.at(e->m_Args[0]->m_Symbol);
            if (handle_kind == ConstForHandle::Variant) {
                if (!meta_variant_builtin) {
                    fail_nonthrowing(
                        s, "E0805",
                        "only `meta::Variant` methods may be called on a `meta::variants` "
                        "loop handle",
                        e->m_Span);
                    return;
                }
                if (function->m_Name == "Variant.fields") {
                    fail_nonthrowing(
                        s, "E0805",
                        "'v.fields()' can only appear as the iterable of a `const for` statement",
                        e->m_Span);
                    return;
                }
            } else if (handle_kind == ConstForHandle::Method) {
                if (!meta_method_builtin) {
                    fail_nonthrowing(
                        s, "E0805",
                        "only `meta::Method` methods may be called on a `meta::methods` "
                        "loop handle",
                        e->m_Span);
                    return;
                }
                if (function->m_Name == "Method.match_fn0" ||
                    function->m_Name == "Method.match_fn1" ||
                    function->m_Name == "Method.match_fn2") {
                    fail_nonthrowing(
                        s, "E0805",
                        "'m.match_fn*()' can only appear as the iterable of a `const for` "
                        "statement",
                        e->m_Span);
                    return;
                }
            } else {
                if (!meta_field_builtin) {
                    fail_nonthrowing(
                        s, "E0805",
                        "only `meta::Field` methods may be called on a `const for` loop handle",
                        e->m_Span);
                    return;
                }
                const bool is_in_variant = function->m_Name == "Field.get_in" ||
                                           function->m_Name == "Field.get_mut_in" ||
                                           function->m_Name == "Field.get_if_in" ||
                                           function->m_Name == "Field.get_mut_if_in";
                const bool is_struct_place =
                    function->m_Name == "Field.get" || function->m_Name == "Field.get_mut" ||
                    function->m_Name == "Field.get_if" || function->m_Name == "Field.get_mut_if" ||
                    function->m_Name == "Field.offset";
                if (handle_kind == ConstForHandle::StructField && is_in_variant) {
                    fail_nonthrowing(
                        s, "E0805",
                        "`meta::" + function->m_Name +
                            "` is only valid on enum variant payload fields; use `get` / "
                            "`get_mut` for struct fields",
                        e->m_Span);
                    return;
                }
                if (handle_kind == ConstForHandle::VariantField && is_struct_place) {
                    fail_nonthrowing(
                        s, "E0805",
                        "`meta::" + function->m_Name +
                            "` is only valid on struct fields; use `get_in` / `get_mut_in` "
                            "for enum variant payload fields",
                        e->m_Span);
                    return;
                }
            }
        }
        if (meta_field_builtin) {
            if (!instance || e->m_Args.empty() || e->m_Args[0]->m_Kind != Expr::Kind::Name ||
                !const_for_symbols.contains(e->m_Args[0]->m_Symbol) ||
                (const_for_symbols.at(e->m_Args[0]->m_Symbol) != ConstForHandle::StructField &&
                 const_for_symbols.at(e->m_Args[0]->m_Symbol) != ConstForHandle::VariantField)) {
                fail_nonthrowing(
                    s, "E0805",
                    "`meta::Field` methods must be called directly on the `const for` loop handle",
                    e->m_Span);
                return;
            }
        } else if (meta_variant_builtin) {
            if (!instance || e->m_Args.empty() || e->m_Args[0]->m_Kind != Expr::Kind::Name ||
                !const_for_symbols.contains(e->m_Args[0]->m_Symbol) ||
                const_for_symbols.at(e->m_Args[0]->m_Symbol) != ConstForHandle::Variant) {
                fail_nonthrowing(
                    s, "E0805",
                    "`meta::Variant` methods must be called directly on the `const for` loop "
                    "handle",
                    e->m_Span);
                return;
            }
        } else if (meta_method_builtin) {
            if (!instance || e->m_Args.empty() || e->m_Args[0]->m_Kind != Expr::Kind::Name ||
                !const_for_symbols.contains(e->m_Args[0]->m_Symbol) ||
                const_for_symbols.at(e->m_Args[0]->m_Symbol) != ConstForHandle::Method) {
                fail_nonthrowing(
                    s, "E0805",
                    "`meta::Method` methods must be called directly on the `const for` loop handle",
                    e->m_Span);
                return;
            }
        } else if (meta_type_builtin) {
            // `Type.{annotation,has,name}` are `@runtime::builtin` methods handled inline.
        } else {
            refuse_builtin_reference(*function, e->m_Span);
            if (aborted()) {
                return;
            }
        }
        links_.IndexCall(*e, *function, instance);
        auto& f = *function;
        if (const auto info = FindDeprecation(f.m_Annotations)) {
            Span use_span = e->m_Span;
            if (instance && !e->m_Args.empty() && e->m_Args[0]->m_Span.m_End < e->m_Span.m_End) {
                const Span m = MemberAfter(s.m_Text, e->m_Args[0]->m_Span.m_End);
                if (m.m_End > m.m_Start) {
                    use_span = m;
                }
            } else if (!instance && f.m_MethodType && e->m_TypeArgs && e->m_TypeArgsOnType) {
                const Span m = links_.OnTypeMember(e->m_Span, f.m_Name.substr(f.m_Name.rfind('.') + 1));
                if (m.m_End > m.m_Start) {
                    use_span = m;
                }
            }
            EmitDeprecationWarning(program, unit, s, use_span, f.m_Name, *info, &f);
        }
        if (f.m_UnsafeFunction && unsafe_depth == 0) {
            record_stop(
                s, diagnostic_rules::error(
                       s, diagnostic_rules::missing_unsafe, e->m_Span,
                       "call to unsafe function '" + e->m_Text +
                           "' requires an `unsafe { }` block (the caller upholds its contract)",
                       "unsafe-operation",
                       "Verify the operation's safety requirements before introducing an unsafe "
                       "block."));
            return;
        }
        target_feature_use(f, e->m_Span, "call to");
        if (aborted()) {
            return;
        }
        e->m_LinkName = f.m_LinkName;
        e->m_DynInterface = f.m_DynInterface;
        e->m_DynSlot = f.m_DynSlot;
        e->m_BoundInterface = f.m_BoundInterface;
        e->m_BoundArguments = f.m_BoundArguments;
        e->m_BorrowSource = f.m_BorrowSource;
        e->m_BorrowField = f.m_BorrowField;
        e->m_BorrowCarried = f.m_BorrowCarried;
        e->m_BorrowSourcesMore = f.m_BorrowSourcesMore;
        e->m_FreshLoan = f.m_FreshLoan;
        e->m_CarriedView = f.m_CarriedView;
        e->m_StoreInto = f.m_StoreInto;
        e->m_StoreResult = f.m_StoreResult;
        e->m_ScopedSpawn = f.m_ScopedSpawn;
        if (!f.m_Parameters.empty() && f.m_Parameters.back().m_Params &&
            e->m_Args.size() + 1 >= f.m_Parameters.size()) {
            params_arguments(e, f);
            if (aborted()) {
                return;
            }
        } else if (!f.m_Parameters.empty() &&
                   program.IsLangItem(LangItem::Caller, f.m_Parameters.back().m_Type) &&
                   e->m_Args.size() + 1 == f.m_Parameters.size()) {
            e->m_Args.push_back(make_caller(e->m_Span, f.m_Parameters.back().m_Type));
        }
        if (f.m_CVariadic && e->m_Args.size() > f.m_Parameters.size()) {
            // H9.1a (spec 14): the fixed arguments as usual, the rest by E0870.
            for (size_t i = 0; i < f.m_Parameters.size(); ++i) {
                site_expression(e->m_Args[i], f.m_Parameters[i].m_Type, &f, i);
                if (aborted()) {
                    return;
                }
            }
            for (size_t i = f.m_Parameters.size(); i < e->m_Args.size(); ++i) {
                variadic_argument(e->m_Args[i]);
                if (aborted()) {
                    return;
                }
            }
            e->m_Type = f.m_Result;
            e->m_Kind = Expr::Kind::Call;
            e->m_Terminates = f.m_NeverResult;
            break;
        }
        if (e->m_Args.size() != f.m_Parameters.size()) {
            probe_arguments(e, instance);
            if (aborted()) {
                return;
            }
            fail_nonthrowing(
                s, "E0102",
                "wrong argument count for '" + e->m_Text + "'" +
                    (f.m_CVariadic
                         ? " (expected at least " + std::to_string(f.m_Parameters.size()) + ")"
                         : std::string()),
                e->m_Span);
            return;
        }
        Type result_type = f.m_Result;
        if (e->m_TypeArgs && f.m_Generics.empty()) {
            fail_nonthrowing(s, "E0102",
                             "'" + e->m_Text + "' is not generic; drop the type arguments",
                             GenericNameSpan(s, *e));
            return;
        }
        if (!f.m_Generics.empty()) {
            // D115: the body checked once at its definition; the call binds each type
            // parameter (explicit, expected type, arguments) and checks its bounds.
            const bool outer_operator = generic_operator;
            generic_operator = from_operator;
            result_type = generic_call(e, f, expected, instance);
            generic_operator = outer_operator;
            if (aborted()) {
                return;
            }
            if (meta_field_builtin && (f.m_Name == "Field.annotation" || f.m_Name == "Field.has") &&
                e->m_InstanceCall && e->m_InstanceCall->m_Args.size() >= 3) {
                validate_meta_annotation_type(e->m_InstanceCall->m_Args[2], e->m_Span);
                if (aborted()) {
                    return;
                }
            }
            if (meta_variant_builtin &&
                (f.m_Name == "Variant.annotation" || f.m_Name == "Variant.has") &&
                e->m_InstanceCall && e->m_InstanceCall->m_Args.size() >= 2) {
                validate_meta_annotation_type(e->m_InstanceCall->m_Args[1], e->m_Span);
                if (aborted()) {
                    return;
                }
            }
            if (meta_method_builtin &&
                (f.m_Name == "Method.annotation" || f.m_Name == "Method.has") && e->m_InstanceCall &&
                e->m_InstanceCall->m_Args.size() >= 2) {
                validate_meta_annotation_type(e->m_InstanceCall->m_Args[1], e->m_Span);
                if (aborted()) {
                    return;
                }
            }
            if (meta_method_builtin && f.m_Name == "Method.as_fn" && e->m_InstanceCall &&
                e->m_InstanceCall->m_Args.size() >= 2) {
                const Type& f_arg = e->m_InstanceCall->m_Args[1];
                if (!TypeMentionsParameter(f_arg) && f_arg.m_Form != Type::Form::FnPointer) {
                    fail_nonthrowing(
                        s, "E0102",
                        "`meta::Method.as_fn<F>()` requires a function pointer type `fn(..): R`",
                        e->m_Span);
                    return;
                }
            }
            if (meta_type_builtin && (f.m_Name == "Type.annotation" || f.m_Name == "Type.has") &&
                e->m_InstanceCall && e->m_InstanceCall->m_Args.size() >= 2) {
                validate_meta_annotation_type(e->m_InstanceCall->m_Args[1], e->m_Span);
                if (aborted()) {
                    return;
                }
            }
            const auto role = program.ReflectRole(*function);
            if (e->m_InstanceCall && e->m_InstanceCall->m_Args.size() >= 2 &&
                (role == ReflectRole::Annotation || role == ReflectRole::VariantAnnotation ||
                 role == ReflectRole::Has)) {
                if (role == ReflectRole::VariantAnnotation) {
                    const Type& enum_arg = e->m_InstanceCall->m_Args[0];
                    if (!TypeMentionsParameter(enum_arg) &&
                        !is_meta_enum(program, enum_arg)) {
                        fail_nonthrowing(
                            s, "E0102",
                            "type " + display_type(enum_arg) +
                                " is not an enum (expected an `enum`)",
                            e->m_Span);
                        return;
                    }
                }
                validate_meta_annotation_type(e->m_InstanceCall->m_Args[1], e->m_Span);
                if (aborted()) {
                    return;
                }
            }
            // R8.3 (S1): the closure literal `thread::scope` runs is a scope body (a closure
            // value from elsewhere is not: it may run under another scope). R8.7: the body is
            // the last argument (`Pool.scope` has the pool first).
            if (f.m_ScopeEntry && !e->m_Args.empty() &&
                e->m_Args.back()->m_Kind == Expr::Kind::Initializer &&
                e->m_Args.back()->m_Type.m_Form == Type::Form::Named) {
                if (const auto env = program.m_Structures->find(e->m_Args.back()->m_Type.m_Name.Str());
                    env != program.m_Structures->end() && env->second->m_Closure) {
                    auto& closure = *env->second->m_Closure;
                    const size_t expected_params =
                        (!closure.m_Parameters.empty() && closure.m_Parameters[0].m_Name == "$env")
                            ? 2
                            : 1;
                    if (closure.m_Parameters.size() == expected_params &&
                        closure.m_Parameters.back().m_Type.m_Form == Type::Form::SharedReference &&
                        closure.m_Parameters.back().m_Type.m_Element &&
                        closure.m_Parameters.back().m_Type.m_Element->m_Form == Type::Form::Named) {
                        closure.m_ScopeBody = true;
                    }
                }
            }
        } else {
            for (size_t i = 0; i < e->m_Args.size(); ++i) {
                if (instance && i == 0) {
                    receiver(e->m_Args[i], f.m_Parameters[i].m_Type);
                } else if (from_operator && f.m_Parameters[i].m_Type.Reference()) {
                    // `a == b` passes `b` as `&b` (ops::Eq takes `other: &Self`).
                    // An already borrowed `b: &V` takes no pointee hint.
                    const auto given = hint(e->m_Args[i]);
                    if (aborted()) {
                        return;
                    }
                    if (given && given->Reference()) {
                        expression(e->m_Args[i]);
                    } else {
                        expression(e->m_Args[i], *f.m_Parameters[i].m_Type.m_Element);
                    }
                    if (aborted()) {
                        return;
                    }
                    receiver(e->m_Args[i], f.m_Parameters[i].m_Type);
                } else {
                    site_expression(e->m_Args[i], f.m_Parameters[i].m_Type, &f, i);
                }
                if (aborted()) {
                    return;
                }
            }
        }
        if (unsafe_depth == 0 && e->m_Args.size() > 1 && !f.m_Parameters.empty() &&
            f.m_Parameters[0].m_Name == "self") {
            // D589: a safe write of a Linear value into a never-dropped Uninit would be a
            // safe forget (D584). Checked on the resolved function, so the method form
            // (`u.write(v)`) and the path form (`Uninit<T>.write(&mut u, v)`) both hit it.
            // SA.6 slice 3: keyed on the receiver's never-drop marker (the Uninit lang
            // item) and a by-value Linear argument, not on the name `Uninit.write`.
            const Type* base = &e->m_Args[0]->m_Type;
            while (base->Reference() || base->m_Form == Type::Form::Owner) {
                base = base->m_Element.get();
            }
            bool stores_linear = false;
            if (base->m_Traits && base->m_Traits->m_NeverDrops) {
                std::optional<std::unordered_set<std::string_view>> seen;
                stores_linear =
                    std::any_of(e->m_Args.begin() + 1, e->m_Args.end(), [&](const E& arg) {
                        return !arg->m_Type.Reference() && (holds_linear(arg->m_Type, seen) ||
                                                          arg->m_Type.ContainsReleasedLinear());
                    });
            }
            if (stores_linear) {
                std::string message = "'";
                message += f.m_Name;
                message += "' of a value that may hold a Linear value requires an "
                           "`unsafe { }` block (the ";
                message += "Uninit never drops it; assume_init must take it out)";
                record_stop(s, diagnostic_rules::error(
                                   s, diagnostic_rules::missing_unsafe, e->m_Span,
                                   std::move(message), "unsafe-operation",
                                   "Verify the operation's safety requirements before introducing "
                                   "an unsafe block."));
                return;
            }
        }
        if (!f.m_AsyncFunction && result_type.m_Form == Type::Form::Result &&
            !program.m_Enumerations->contains(result_type.m_Name)) {
            result_type = ResolveResultShape(program, unit, result_type, e->m_Span);
            if (aborted()) {
                return;
            }
        }
        e->m_Type = !f.m_AsyncFunction ? result_type
                  : f.m_Generics.empty() || !e->m_InstanceCall
                      ? EnsureAsyncOperation(program, unit, s, f)
                      : InstantiateAsyncOperation(program, unit, s, f, e->m_InstanceCall->m_Args, e->m_Span);
        if (aborted()) {
            return;
        }
        e->m_Kind = Expr::Kind::Call;
        // H2.1d: a call to a `never` fn has no value (void) and ends reachability.
        e->m_Terminates = f.m_NeverResult;
        if (meta_type_builtin && !e->m_Args.empty()) {
            const auto recv = program.m_Structures->find(e->m_Args[0]->m_Type.m_Name.Str());
            if (recv != program.m_Structures->end() && !recv->second->m_InstanceArgs.empty()) {
                const Type& target = recv->second->m_InstanceArgs[0];
                if (f.m_Name == "Type.name" && !TypeMentionsParameter(target)) {
                    fold_meta_type_query(e, f.m_Name, target, nullptr);
                } else if ((f.m_Name == "Type.annotation" || f.m_Name == "Type.has") &&
                           e->m_InstanceCall && e->m_InstanceCall->m_Args.size() >= 2) {
                    const Type& ann = e->m_InstanceCall->m_Args[1];
                    if (!TypeMentionsParameter(target) && !TypeMentionsParameter(ann) &&
                        user_annotations_checked) {
                        fold_meta_type_query(e, f.m_Name, target, &ann);
                    }
                }
            }
        }
        break;
    }
    case Expr::Kind::Cast: {
        expression(e->m_Args[0]);
        if (aborted()) {
            return;
        }
        e->m_Type = ResolveLocalType(program, unit, scopes, e->m_CastType, e->m_Span);
        if (aborted()) {
            return;
        }
        {
            // R6a.7 slice 3 (spec 14): no unchecked `as` into or out of a c enum, nor from
            // one into a closed enum: E.from_raw(v) / e.raw() (+ a validating match).
            const auto* from = DistinctStructure(program, e->m_Args[0]->m_Type);
            const auto* to = DistinctStructure(program, e->m_Type);
            if ((from && from->m_CEnum) || (to && to->m_CEnum)) {
                fail_nonthrowing(
                    s, "E0605",
                    "'as' does not convert a c enum; use " +
                        std::string(to && to->m_CEnum ? to->m_Name + ".from_raw(v)" : "e.raw()") +
                        " (a closed enum needs a validating match)",
                    e->m_Span);
                return;
            }
            const auto* from_backed = BackedEnumeration(program, e->m_Args[0]->m_Type);
            const auto* to_backed = BackedEnumeration(program, e->m_Type);
            if (from_backed || to_backed) {
                fail_nonthrowing(
                    s, "E0605",
                    "'as' does not convert an integer-backed enum; use " +
                        std::string(to_backed ? to_backed->m_Name + ".from_raw(v)" : "e.raw()"),
                    e->m_Span);
                return;
            }
        }
        if (IsOwnedInterfaceType(e->m_Type) && !e->m_Type.OwnedClosure()) {
            auto inner = std::move(e->m_Args[0]);
            if (inner->m_Type == e->m_Type) {
                e = std::move(inner);
                break;
            }
            if (inner->m_Type.m_Form != Type::Form::Owner) {
                fail_nonthrowing(s, "E0102",
                                 "converting to '" + display(e->m_Type) +
                                     "' requires an owned value ('new ... as " + display(e->m_Type) +
                                     "')",
                                 e->m_Span);
                return;
            }
            owned_interface_coercion(inner, e->m_Type);
            if (aborted()) {
                return;
            }
            e = std::move(inner);
            break;
        }
        if (e->m_Type.InterfaceReference() && !e->m_Type.m_Element->FnInterface()) {
            auto inner = std::move(e->m_Args[0]);
            coerce(inner, e->m_Type);
            if (aborted()) {
                return;
            }
            e = std::move(inner);
            break;
        }
        if (e->m_Type.Simd() || e->m_Args[0]->m_Type.Simd()) {
            // H7.3 (spec SIMD rule 4): `v as Simd<U, N>` converts lane by lane with the
            // scalar `as` rules (checked per lane); another lane count is no conversion.
            const auto& from = e->m_Args[0]->m_Type;
            if (!e->m_Type.Simd() || !from.Simd() || from.m_Length != e->m_Type.m_Length) {
                fail_nonthrowing(
                    s, "E0102",
                    "'as' converts a Simd only to a Simd of the same lane count; found `" +
                        display_type(from) + "` as `" + display_type(e->m_Type) +
                        "` (memory::bitcast reinterprets bits)",
                    e->m_Span);
                return;
            }
            break;
        }
        if (e->m_Type.Character()) {
            fail_nonthrowing(s, "E0102",
                             "'as char' is not a conversion; use char.from_u32(x): char?", e->m_Span);
            return;
        }
        if (e->m_Args[0]->m_Type.Character() && !e->m_Type.Integer()) {
            fail_nonthrowing(s, "E0102", "a char converts only to integer types with 'as'", e->m_Span);
            return;
        }
        if (!e->m_Type.Numeric() ||
            !(e->m_Args[0]->m_Type.Numeric() || e->m_Args[0]->m_Type.Character())) {
            fail_nonthrowing(s, "E0102", "'as' requires numeric types", e->m_Span);
            return;
        }
        if (e->m_Args[0]->m_Constant) {
            auto value = *e->m_Args[0]->m_Constant;
            if (e->m_Type.Floating()) {
                // D51: an integer that rounds to +-inf as f32 (|v| >= 2^128 - 2^103, only
                // u128 reaches it) is out of range, as f64 -> f32 overflow is.
                if (e->m_Type.m_Name == "f32" &&
                    (value >= F32OverflowInteger() || value <= -F32OverflowInteger())) {
                    fail_nonthrowing(s, "E0501", "constant integer-to-float cast is out of range",
                                     e->m_Span);
                    return;
                }
                e->m_FloatingConstant = IntegerToFloating(value, e->m_Type);
                if (e->m_Type.Half() && std::isinf(*e->m_FloatingConstant)) {
                    fail_nonthrowing(s, "E0501", "constant integer-to-float cast is out of range",
                                     e->m_Span);
                    return;
                }
            } else {
                if (value < Minimum(e->m_Type) || value > Maximum(e->m_Type)) {
                    fail_nonthrowing(s, "E0501", "constant checked cast is out of range", e->m_Span);
                    return;
                }
                e->m_Constant = value;
            }
        } else if (e->m_Args[0]->m_FloatingConstant) {
            double value = *e->m_Args[0]->m_FloatingConstant;
            if (e->m_Type.Integer()) {
                if (!FloatingInIntegerRange(value, e->m_Type)) {
                    fail_nonthrowing(s, "E0501",
                                     "constant float-to-integer cast is non-finite or out of range",
                                     e->m_Span);
                    return;
                }
                e->m_Constant = static_cast<Wide>(value);
            } else {
                const auto half = HalfMax(e->m_Type);
                if ((e->m_Type.m_Name == "f32" || half) && std::isfinite(value) &&
                    std::abs(value) >
                        half.value_or(static_cast<double>(std::numeric_limits<float>::max()))) {
                    fail_nonthrowing(s, "E0501", "constant floating cast is out of range", e->m_Span);
                    return;
                }
                e->m_FloatingConstant = RoundFloating(value, e->m_Type);
            }
        }
        break;
    }
    case Expr::Kind::Unary: {
        if (e->m_Text != "!" && operator_call(e, expected)) {
            break; // R4c c7: ops::Neg / ops::BitNot on a user type
        }
        if (aborted()) {
            return;
        }
        Type target;
        if (e->m_Text == "!") {
            target = Type{"bool"};
        } else if (expected && expected->Numeric()) {
            target = *expected;
        } else {
            const auto op_hint = hint(e->m_Args[0]);
            if (aborted()) {
                return;
            }
            target = op_hint.value_or(Type{IsFloatingLiteral(e->m_Args[0]) ? "f64" : "i32"});
        }
        if (e->m_Text == "-" && e->m_Args[0]->m_Kind == Expr::Kind::Integer &&
            e->m_Args[0]->m_Literal == Expr::Literal::Number && target.Integer()) {
            e->m_Type = target;
            e->m_Constant = integer(*e->m_Args[0], target, true);
            if (aborted()) {
                return;
            }
            e->m_Args[0]->m_Type = std::move(target);
            break;
        }
        expression(e->m_Args[0], target);
        if (aborted()) {
            return;
        }
        e->m_Type = e->m_Args[0]->m_Type;
        if (e->m_Type.Simd()) {
            // H7.3 (spec SIMD rule 3): lane-wise `-` (checked on integer lanes), `-%` and
            // `~` (integer lanes).
            const Type& lane = *e->m_Type.m_Element;
            if (e->m_Text == "!" || ((e->m_Text == "~" || e->m_Text == "-%") && !lane.Integer())) {
                fail_nonthrowing(s, "E0102",
                                 "operator '" + e->m_Text + "' does not apply to `" +
                                     display_type(e->m_Type) + "` lanes",
                                 e->m_Span);
                return;
            }
            break;
        }
        if (e->m_Text == "!" && e->m_Type.m_Name != "bool") {
            fail_nonthrowing(s, "E0102", "logical negation requires bool", e->m_Span);
            return;
        }
        if (e->m_Text != "!" && e->m_Text != "-%" && !e->m_Type.Numeric()) {
            fail_nonthrowing(s, "E0102", "numeric unary operator requires a number", e->m_Span);
            return;
        }
        if (e->m_Text == "~" && !e->m_Type.Integer()) {
            fail_nonthrowing(s, "E0102", "bitwise complement requires an integer", e->m_Span);
            return;
        }
        if (e->m_Text == "-%" && !e->m_Type.Integer()) {
            fail_nonthrowing(s, "E0102", "wrapping operator requires integers", e->m_Span);
            return;
        }
        if (e->m_Args[0]->m_FloatingConstant) {
            e->m_FloatingConstant = e->m_Text == "-" ? -*e->m_Args[0]->m_FloatingConstant
                                                  : *e->m_Args[0]->m_FloatingConstant;
        }
        if (e->m_Args[0]->m_Constant) {
            Wide v = *e->m_Args[0]->m_Constant;
            if (e->m_Text == "-" || e->m_Text == "-%") {
                v = fold(e->m_Text, 0, v, e->m_Type, e->m_Span);
                if (aborted()) {
                    return;
                }
            } else if (e->m_Text == "!") {
                v = !v;
            } else if (e->m_Text == "~") {
                v = e->m_Type.SignedInt() ? ~v : (~v) & Maximum(e->m_Type);
            }
            e->m_Constant = v;
        }
        break;
    }
    case Expr::Kind::Binary: {
        const auto& op = e->m_Text;
        if (op == "+" &&
            (e->m_Interpolation || text_operand(*e->m_Args[0]) || text_operand(*e->m_Args[1]))) {
            concatenate_text(e);
            break;
        }
        if (op == "??") {
            bool fallback_checked = false;
            if (e->m_Args[0]->m_Kind == Expr::Kind::Null) {
                auto payload = expected;
                if (!payload) {
                    expression(e->m_Args[1]);
                    if (aborted()) {
                        return;
                    }
                    fallback_checked = true;
                    payload = e->m_Args[1]->m_Type;
                }
                if (payload->m_Name == "void") {
                    fail_nonthrowing(s, "E0102", "null-default requires a payload value", e->m_Span);
                    return;
                }
                expression(e->m_Args[0], Type::Compose(Type::Form::Optional, *payload));
            } else {
                expression(e->m_Args[0]);
            }
            if (aborted()) {
                return;
            }
            if (e->m_Args[0]->m_Type.m_Form != Type::Form::Optional) {
                fail_nonthrowing(s, "E0102", "null-default left operand must be optional",
                                 e->m_Args[0]->m_Span);
                return;
            }
            e->m_Type = *e->m_Args[0]->m_Type.m_Element;
            if (!fallback_checked) {
                expression(e->m_Args[1], e->m_Type);
                if (aborted()) {
                    return;
                }
            }
            break;
        }
        if ((op == "==" || op == "!=") &&
            (e->m_Args[0]->m_Kind == Expr::Kind::Null || e->m_Args[1]->m_Kind == Expr::Kind::Null)) {
            size_t value_index = e->m_Args[0]->m_Kind == Expr::Kind::Null ? 1 : 0;
            expression(e->m_Args[value_index]);
            if (aborted()) {
                return;
            }
            if (e->m_Args[value_index]->m_Type.m_Form != Type::Form::Optional) {
                fail_nonthrowing(s, "E0102", "null comparison requires an optional value",
                                 e->m_Span);
                return;
            }
            auto value = std::move(e->m_Args[value_index]);
            invalidate_hint(e->m_Args[0].Get());
            invalidate_hint(e->m_Args[1].Get());
            e->m_Args.clear();
            e->m_Args.push_back(std::move(value));
            e->m_Kind = Expr::Kind::OptionalTest;
            e->m_Type = Type{"bool"};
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
        auto a = hint(e->m_Args[0]);
        if (aborted()) {
            return;
        }
        auto b = hint(e->m_Args[1]);
        if (aborted()) {
            return;
        }
        {
            // fix-distinct-eq nit: look through references like operator_call (`&D == &D`).
            auto pointee = a ? a : b;
            while (pointee && pointee->Reference()) {
                pointee = *pointee->m_Element;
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
        if (!compare && !logical && ((a && a->Pointer()) || (b && b->Pointer()))) {
            pointer_operator(e->m_Span);
            return;
        }
        Type fallback{IsFloatingLiteral(e->m_Args[0]) || IsFloatingLiteral(e->m_Args[1]) ? "f64"
                                                                                   : "i32"};
        // c7 slice 5 (D738): an operand with no hint (a generic call `sum(f, f)`, result
        // `T.Output`) beside an untyped number literal is checked first and types the
        // literal (`sum(f, f) != 4.0` with f: f32 compares f32), instead of the f64 / i32
        // literal fallback.
        std::array<bool, 2> checked{};
        if (!logical && !a && !b && !(!compare && expected && expected->Numeric())) {
            const auto number = [&](const E& x) {
                return IsFloatingLiteral(x) ||
                       (x->m_Kind == Expr::Kind::Integer && x->m_Literal == Expr::Literal::Number);
            };
            const bool first = number(e->m_Args[0]), second = number(e->m_Args[1]);
            // `1 + 2 == 3.0` and `id(2) == 2.0` have no hint only because their literals
            // default later; a pre-check would default them to i32 before the float literal
            // is seen (checkable_first).
            if (first != second && checkable_first(e->m_Args[first ? 1 : 0])) {
                const size_t other = first ? 1 : 0;
                expression(e->m_Args[other]);
                if (aborted()) {
                    return;
                }
                checked[other] = true;
                if (e->m_Args[other]->m_Type.Numeric()) {
                    (other == 0 ? a : b) = e->m_Args[other]->m_Type;
                }
            }
        }
        Type target = logical ? Type{"bool"}
                      : (!compare && expected && expected->Numeric())
                          ? *expected
                          : a.value_or(b.value_or(fallback));
        if (!logical && !shift && a && b && a->Integer() && b->Integer() &&
            (a->SignedInt() == b->SignedInt() || widens(*a, *b)) &&
            b->Bits() > target.Bits()) {
            target = *b;
        }
        if (!logical && !(a && a->Simd()) && b && b->Simd()) {
            target = *b; // `s * v`: the Simd operand sets the type
        }
        // H7.7f (D909 overruled): beside a Simd operand, the other operand is a Simd of
        // the same type or a scalar of its lane type, so an untyped literal takes the lane
        // type (`v * 2.0` on f32x4 = f32 2.0; a shift count too).
        const auto operand_target = [&](const std::optional<Type>& h) -> std::optional<Type> {
            if (target.Simd() && !(h && h->Simd())) {
                if (h && !logical && !compare && !(*h == *target.m_Element)) {
                    // Exactly the lane type: no implicit widening of the scalar either.
                    fail_nonthrowing(
                        s, "E0102",
                        "operator '" + op + "' broadcasts a scalar of the lane type `" +
                            display_type(*target.m_Element) +
                            "` only (no implicit conversion); found `" + display_type(*h) + "`",
                        e->m_Span);
                    return std::nullopt;
                }
                return *target.m_Element;
            }
            return shift ? std::optional<Type>{} : std::optional<Type>{target};
        };
        if (!checked[0]) {
            // A shifted Simd keeps the Simd target (operand_target gives a shift operand
            // none); a shifted scalar still gets the lane type, so simd_binary names it.
            const bool shifted_simd = shift && a && a->Simd();
            const std::optional<Type> lhs_target =
                target.Simd() && !shifted_simd ? operand_target(a) : std::optional<Type>{target};
            if (aborted()) {
                return;
            }
            expression(e->m_Args[0], lhs_target);
            if (aborted()) {
                return;
            }
        }
        if (!checked[1]) {
            const std::optional<Type> rhs_target = operand_target(b);
            if (aborted()) {
                return;
            }
            expression(e->m_Args[1], rhs_target);
            if (aborted()) {
                return;
            }
        }
        if (e->m_Args[0]->m_Type.Pointer() || e->m_Args[1]->m_Type.Pointer()) {
            // Pointer compare = address compare (icmp on ptr, unsigned order;
            // history.md#raw-memory Provenance lowering). Both sides were checked against one
            // pointer type.
            if (!compare) {
                pointer_operator(e->m_Span);
                return;
            }
            e->m_Type = Type{"bool"};
            break;
        }
        if (e->m_Args[0]->m_Type.Simd() || e->m_Args[1]->m_Type.Simd()) {
            simd_binary(e, logical, compare, shift);
            break;
        }
        // `("a" + "b") + ("c" + "d")`: an operand only shows it is text once checked (a
        // parenthesised `+` chain folds to one literal), so the D601 fold runs here too.
        if (op == "+" && (e->m_Args[0]->m_Type.StringView() || e->m_Args[1]->m_Type.StringView())) {
            concatenate_text(e);
            break;
        }
        // A generic call has no hint (`f.get<u64>(&p) != 7`: the result binds only when the
        // call is checked), so the fallback target typed the literal i32 and an optional
        // operand slipped through to lowering (E9000). Same rejection as the hinted path.
        if (!logical && target.Numeric() &&
            (e->m_Args[0]->m_Type.m_Form == Type::Form::Optional ||
             e->m_Args[1]->m_Type.m_Form == Type::Form::Optional)) {
            fail_nonthrowing(s, "E0102", "operator requires numeric operands", e->m_Span);
            return;
        }
        if (shift && !e->m_Args[1]->m_Type.Integer()) {
            fail_nonthrowing(s, "E0102", "shift count must be an integer", e->m_Args[1]->m_Span);
            return;
        }
        if (logical && target.m_Name != "bool") {
            fail_nonthrowing(s, "E0102", "logical operators require bool", e->m_Span);
            return;
        }
        const bool wrapping = op == "+%" || op == "-%" || op == "*%";
        // One E0102 per operator: a wrapping operator on a non-integer reports only the
        // wrapping message, not the generic numeric / integers ones as well.
        if (target.Character() && !logical) {
            if (!compare) {
                fail_nonthrowing(s, "E0102", "char has no arithmetic; convert with 'as u32'",
                                 e->m_Span);
                return;
            }
        } else if (wrapping && !target.Integer()) {
            fail_nonthrowing(s, "E0102", "wrapping operator requires integers", e->m_Span);
            return;
        } else if (!logical &&
                   !(compare && (op == "==" || op == "!=") && target.m_Name == "bool") &&
                   !target.Numeric()) {
            fail_nonthrowing(s, "E0102", "operator requires numeric operands", e->m_Span);
            return;
        } else if (target.Floating() && !compare && op != "+" && op != "-" && op != "*" &&
                   op != "/") {
            fail_nonthrowing(s, "E0102", "operator requires integers", e->m_Span);
            return;
        }
        e->m_Type = logical || compare ? Type{"bool"} : target;
        if (e->m_Args[0]->m_Constant && e->m_Args[1]->m_Constant) {
            // A char compare folds as its u32 scalars.
            e->m_Constant = fold(op, *e->m_Args[0]->m_Constant, *e->m_Args[1]->m_Constant,
                               target.Character() ? Type{"u32"} : target, e->m_Span);
            if (aborted()) {
                return;
            }
        }
        if (e->m_Args[0]->m_FloatingConstant && e->m_Args[1]->m_FloatingConstant) {
            double left = *e->m_Args[0]->m_FloatingConstant,
                   right = *e->m_Args[1]->m_FloatingConstant;
            if (compare) {
                if (op == "==") {
                    e->m_Constant = left == right;
                } else if (op == "!=") {
                    e->m_Constant = left != right;
                } else if (op == "<") {
                    e->m_Constant = left < right;
                } else if (op == "<=") {
                    e->m_Constant = left <= right;
                } else if (op == ">") {
                    e->m_Constant = left > right;
                } else {
                    e->m_Constant = left >= right;
                }
            } else {
                double value = op == "+"   ? left + right
                               : op == "-" ? left - right
                               : op == "*" ? left * right
                                           : left / right;
                e->m_FloatingConstant = RoundFloating(value, target);
            }
        }
        break;
    }
    }
    if (aborted()) {
        return;
    }
    if (e->m_Type.m_Form == Type::Form::Array && e->m_Type.m_Length == Type::k_Unsized && !unsized_allowed) {
        fail_nonthrowing(s, "E0102",
                         "a slice's elements cannot be used as one value; index or borrow it",
                         e->m_Span);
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
        dereference(e->m_Args[0]);
        if (aborted()) {
            return;
        }
        std::tie(f, index) = field(e->m_Args[0]->m_Type, e->m_Text, e->m_Span, false);
        if (aborted()) {
            return;
        }
        if (f) {
            break;
        }
        if (deref_steps >= max_deref_steps) {
            fail_nonthrowing(s, "E0102",
                             "deref recursion limit (" + std::to_string(max_deref_steps) +
                                 ") reached while looking up field '" + e->m_Text + "'",
                             e->m_Span);
            return;
        }
        const bool deref_ok = try_deref_step(e->m_Args[0], e->m_Span);
        if (aborted()) {
            return;
        }
        const bool raw_ok =
            deref_ok || try_raw_pointer_deref_step(e->m_Args[0], e->m_Span,
                                                   "field access '" + e->m_Text + "'");
        if (aborted()) {
            return;
        }
        if (!raw_ok) {
            std::tie(f, index) = field(e->m_Args[0]->m_Type, e->m_Text, e->m_Span, true);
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
    if (!e->m_Args[0]->m_IsPlace) {
        auto temporary = make_expr();
        temporary->m_Kind = Expr::Kind::Temporary;
        temporary->m_Span = e->m_Args[0]->m_Span;
        temporary->m_Type = e->m_Args[0]->m_Type;
        temporary->m_Symbol = symbols_.FreshId(temporary->m_Span);
        if (aborted() || temporary->m_Symbol < 0) {
            return;
        }
        temporary->m_IsPlace = true;
        temporary->m_Args.push_back(std::move(e->m_Args[0]));
        e->m_Args[0] = std::move(temporary);
    }
    if (!CUnionType(program, e->m_Args[0]->m_Type)) {
        e->m_BitWidth = layout::BitWidth(*f); // H3.3a: a bitfield place
    }
    links_.IndexMember(*e, *f);
    if (auto found = program.m_Structures->find(e->m_Args[0]->m_Type.m_Name);
        found != program.m_Structures->end() && !found->second->m_Tuple) {
        Span at = (!e->m_Args.empty() && e->m_Args[0]->m_Span.m_End < e->m_Span.m_End)
                      ? MemberAfter(s.m_Text, e->m_Args[0]->m_Span.m_End)
                      : Span{};
        if (at.m_End <= at.m_Start) {
            at = e->m_Span;
        }
        WarnFieldDeprecated(program, unit, s, *found->second, index, at);
    }
    // H3.1b3 (spec section 15 C unions): a member read / write / borrow is unsafe;
    // nothing tracks the active member.
    if (CUnionType(program, e->m_Args[0]->m_Type)) {
        if (unsafe_depth == 0) {
            fail_nonthrowing(s, "E0612",
                             "c union member '" + e->m_Text +
                                 "' access requires an `unsafe { }` block (no active member is "
                                 "tracked)",
                             e->m_Span);
            return;
        }
        e->m_UnionMember = true;
    }
    e->m_Type = f->m_Type;
    // H3.2a: a field of a packed record (or any place inside one) may sit below its
    // natural alignment.
    if (const auto* packed = PackedRecord(program, e->m_Args[0]->m_Type);
        packed || e->m_Args[0]->m_PackedAlign != 0) {
        const uint64_t natural = natural_alignment(f->m_Type);
        uint64_t align = natural;
        if (packed) {
            align = layout::FieldAlignment(natural, *packed, *f, *program.m_Target);
        }
        if (e->m_Args[0]->m_PackedAlign != 0) {
            align = std::min(align, e->m_Args[0]->m_PackedAlign);
        }
        e->m_PackedAlign = align < natural ? align : 0;
    }
    e->m_FieldIndices.push_back(index);
    e->m_IsPlace = e->m_Args[0]->m_IsPlace;
    e->m_MutablePlace = e->m_Args[0]->m_MutablePlace;
    raw_value_check(*e);
}
// Signature help (D234) re-analyzes the text with the call being typed closed, so the outer
// calls around it have too few arguments. In a probe analysis the arguments of a call with
// the wrong argument count are still checked (their errors dropped), so a nested call is
// indexed before the count error ends the declaration.
void Checker::probe_arguments(E& e, bool instance) {
    const DeprecatedSuppressGuard dep_guard(true);
    if (!program.m_Resolutions || !program.m_Resolutions->m_Probing || program.m_Units.empty() ||
        program.m_Units.front().get() != &unit) {
        return;
    }
    for (size_t i = instance ? 1 : 0; i < e->m_Args.size(); ++i) {
        // A Stop mid-argument (a match arm's scope, a loop, a slice base) must not leak
        // into the next argument.
        const Unwind restore(*this);
        (void)recover_nonthrowing(s, [&] { expression(e->m_Args[i]); });
        if (aborted()) {
            return;
        }
    }
}

}  // namespace Agni
