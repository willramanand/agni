#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Agni {

void Checker::array_base(E& e) {
    allow_unsized = true;
    expression(e);
    allow_unsized = false;
    if (aborted()) {
        return;
    }
    if (e->type.pointer()) {
        pointer_operator(e->span);
        return;
    }
    array_place(e);
}
// Spec 15 Raw memory rule 10: no pointer operators (`p + n`, `p[i]`); one spelling.
void Checker::pointer_operator(Span span) {
    fail_nonthrowing(s, "E0830",
                     "raw pointers have no operators; note: use `p.add(n)` (unsafe) to offset and "
                     "`*p` in `unsafe { }` to access",
                     span);
}
// `base.slice(start, end)`. A view operand keeps its mutability unless a Slice is expected
// (shared reborrow); an array place gives a Slice unless a SliceMut is expected and the place
// is mutable. Statically bad ranges on fixed arrays are E0501, others panic at run time.
// L1 (D632): `xs[a..b]` (args base, start [, end]; no end = the length). `access`: -1 =
// from the expected type, 0 = `&xs[..]` (shared), 1 = `&mut xs[..]` (exclusive).
void Checker::subslice(E& e, const std::optional<Type>& expected, int access) {
    allow_unsized = true;
    {
        BorrowRoot borrow(borrowed_root, e->args[0].get());
        expression(e->args[0]);
    }
    allow_unsized = false;
    if (aborted()) {
        return;
    }
    if (viewed_text(e->args[0]->type)) {
        text_slice(e, access);
        return;
    }
    const Type operand = e->args[0]->type;
    array_place(e->args[0]);
    if (aborted()) {
        return;
    }
    if (!operand.reference()) {
        refuse_packed_borrow(*e->args[0], "a view (`slice`)");
        if (aborted()) {
            return;
        }
        if (foreign_root(*e->args[0]) >= 0) {
            // The view is a safe reference to C storage (spec 14): same rule as `&g`.
            fail_nonthrowing(s, "E0601",
                             "a safe view of C storage cannot be formed; take `&raw` / `&raw mut` in "
                             "an `unsafe { }` block",
                             e->span);
            return;
        }
    }
    const Type base = e->args[0]->type;
    bool mutable_view = false;
    if (operand.reference()) {
        mutable_view =
            operand.form == Type::MutableReference &&
            !(expected && expected->slice() && expected->form == Type::SharedReference);
    } else {
        mutable_view = expected && expected->slice() &&
                       expected->form == Type::MutableReference && e->args[0]->mutable_place;
    }
    if (access >= 0) {
        mutable_view = access == 1;
        const bool writable = operand.reference() ? operand.form == Type::MutableReference
                                                  : e->args[0]->mutable_place;
        if (mutable_view && !writable && !mutable_index(*e->args[0])) {
            if (aborted()) {
                return;
            }
            fail_nonthrowing(s, "E0104", "an exclusive view requires a mutable place", e->span);
            return;
        }
        if (aborted()) {
            return;
        }
    }
    check_index_operand(e->args[1]);
    if (aborted()) {
        return;
    }
    if (e->args.size() > 2) {
        check_index_operand(e->args[2]);
        if (aborted()) {
            return;
        }
    }
    if (base.length != Type::unsized) {
        const auto length = static_cast<Wide>(base.length);
        const auto& start = e->args[1]->constant;
        const WideConstant end =
            e->args.size() > 2 ? e->args[2]->constant : WideConstant{length};
        if ((start && *start > length) || (end && *end > length) ||
            (start && end && *start > *end)) {
            fail_nonthrowing(s, "E0501",
                             "constant slice range is out of bounds for " + base.name, e->span);
            return;
        }
    }
    e->kind = Expr::Subslice;
    e->type = Type::compose(mutable_view ? Type::MutableReference : Type::SharedReference,
                            Type::array(*base.element, Type::unsized));
}
bool Checker::viewed_text(const Type& type) {
    const Type* viewed = &type;
    while (viewed->reference() || viewed->form == Type::Owner) {
        viewed = viewed->element.get();
    }
    return viewed->string_view();
}
// L1 slice 4 (D632, D-C267): `s[a..b]` on a `StringView` is a `StringView` of bytes
// `a..b`. Checked as the byte view `s.bytes()[a..b]` (a Cast, as `bytes()` is) cast back to
// text; the Subslice's `text` "utf8" makes lowering also check that both ends fall on a
// scalar boundary (else P0006, like an out-of-range bound). Text views are read-only.
void Checker::text_slice(E& e, int access) {
    if (access == 1) {
        fail_nonthrowing(s, "E0104",
                         "a `StringView` is read-only; `&mut s[a..b]` has no text form",
                         e->span);
        return;
    }
    dereference(e->args[0]);
    if (aborted()) {
        return;
    }
    const Type text = e->args[0]->type;
    auto bytes = make_expr();
    bytes->kind = Expr::Cast;
    bytes->span = e->args[0]->span;
    bytes->type = Type::compose(Type::SharedReference, Type::array(Type{"u8"}, Type::unsized));
    bytes->args.push_back(std::move(e->args[0]));
    e->args[0] = std::move(bytes);
    dereference_one(e->args[0]);
    if (aborted()) {
        return;
    }
    check_index_operand(e->args[1]);
    if (aborted()) {
        return;
    }
    if (e->args.size() > 2) {
        check_index_operand(e->args[2]);
        if (aborted()) {
            return;
        }
    }
    e->kind = Expr::Subslice;
    e->text = "utf8";
    e->type = Type::compose(Type::SharedReference, Type::array(Type{"u8"}, Type::unsized));
    auto back = make_expr();
    back->kind = Expr::Cast;
    back->span = e->span;
    back->type = text;
    back->args.push_back(std::move(e));
    e = std::move(back);
}
// R5.8a (D615-D617, D-C208): a call to a `params` fn. One trailing argument
// already a view (`Slice<T>`, or `T` unbound) or written `&arr` / `&[..]` passes through;
// a bare `T[N]` is refused (a borrow is written, spec 4); otherwise every trailing argument
// becomes an element of a caller temp array (`&[a, b, ..]`, typed in the Borrow case).
void Checker::params_arguments(E& e, const Function& f) {
    const size_t last = f.parameters.size() - 1;
    const Type& view = f.parameters[last].type;
    const Type& element = *view.element->element;
    if (e->args.size() == f.parameters.size()) {
        auto& arg = e->args[last];
        if (arg->kind == Expr::Borrow && !arg->params_pack) {
            if (arg->args[0]->kind == Expr::ArrayLiteral) {
                // HX1.4 (L422): the pack is a shared view; a written `&mut [..]` would
                // silently turn shared, so it is refused.
                if (arg->text == "&mut") {
                    fail_nonthrowing(
                        s, "E0102",
                        "a `params` argument list is a shared view; note: write `&[..]`",
                        arg->span);
                    return;
                }
                arg->params_pack = true; // `f(&[a, b])`: the written element form
                return;
            }
            const auto told = hint(arg->args[0]);
            if (aborted()) {
                return;
            }
            if (told && told->form == Type::Array && told->length != Type::unsized) {
                return; // `f(&arr)` (pass-through wins over a slice element, D616)
            }
        }
        const auto told = hint(arg);
        if (aborted()) {
            return;
        }
        if (told) {
            if (told->slice() && (!element.slice() || *told == view)) {
                return; // `f(view)`
            }
            if (told->form == Type::Array && told->length != Type::unsized &&
                element.form != Type::Array && arg->kind != Expr::ArrayLiteral) {
                std::string message = "a fixed array is not a `params` view; note: write `&";
                message += arg->kind == Expr::Name ? arg->text : std::string("arr");
                message += "` to pass it";
                fail_nonthrowing(s, "E0102", message, arg->span);
                return;
            }
        }
    }
    auto literal = make_expr();
    literal->kind = Expr::ArrayLiteral;
    literal->span = last < e->args.size()
                        ? Span{e->args[last]->span.m_Start, e->args.back()->span.m_End}
                        : e->span;
    for (size_t i = last; i < e->args.size(); ++i) {
        literal->args.push_back(std::move(e->args[i]));
    }
    e->args.resize(last);
    auto pack = make_expr();
    pack->kind = Expr::Borrow;
    pack->text = "&";
    pack->span = literal->span;
    pack->params_pack = true;
    pack->args.push_back(std::move(literal));
    e->args.push_back(std::move(pack));
}
// R5.8a (D615, D617, D619): `&[a, b, ..]` of a `params` call. Each element is checked
// against the view's element type like an array literal element (literal typing, no extra
// conversions); with no expected element (a generic `T` still unbound) the first element
// types the rest. The array is a caller temporary that lives for the call; the result is
// always a `Slice<T>` view of it.
void Checker::params_pack(E& e, const std::optional<Type>& expected) {
    auto& literal = e->args[0];
    std::optional<Type> element;
    if (expected && expected->slice()) {
        element = *expected->element->element;
    }
    for (auto& item : literal->args) {
        expression(item, element);
        if (aborted()) {
            return;
        }
        if (!element) {
            element = item->type;
        }
    }
    if (!element) {
        fail_nonthrowing(
            s, "E0102",
            "cannot infer the element type of an empty `params` argument list; write the "
            "type argument explicitly",
            e->span);
        return;
    }
    literal->type = Type::array(*element, literal->args.size());
    auto temporary = make_expr();
    temporary->kind = Expr::Temporary;
    temporary->span = literal->span;
    temporary->type = literal->type;
    temporary->symbol = symbols_.FreshId(temporary->span);
    if (aborted() || temporary->symbol < 0) {
        return;
    }
    temporary->is_place = true;
    temporary->args.push_back(std::move(literal));
    e->args[0] = std::move(temporary);
    e->text = "&";
    e->type = Type::compose(Type::SharedReference, Type::array(*element, Type::unsized));
}
void Checker::array_place(E& e) {
    for (size_t deref_steps = 0;; ++deref_steps) {
        dereference(e);
        if (aborted()) {
            return;
        }
        // H7.3: `v[i]` reads / writes lane i of a Simd (spec SIMD rule 2).
        if (e->type.form == Type::Array || e->type.simd()) {
            break;
        }
        if (deref_steps >= max_deref_steps || !try_deref_step(e, e->span)) {
            if (aborted()) {
                return;
            }
            fail_nonthrowing(s, "E0102",
                             "type '" + display_type(e->type) + "' is not an array or slice",
                             e->span);
            return;
        }
        if (aborted()) {
            return;
        }
    }
    if (!e->is_place) {
        auto temporary = make_expr();
        temporary->kind = Expr::Temporary;
        temporary->span = e->span;
        temporary->type = e->type;
        temporary->symbol = symbols_.FreshId(temporary->span);
        if (aborted() || temporary->symbol < 0) {
            return;
        }
        temporary->is_place = true;
        temporary->args.push_back(std::move(e));
        e = std::move(temporary);
    }
}
// R4b b3 (spec 8): the variant of error enum `outer` declared `wraps inner` (exact nominal
// type), else -1. One step only: a chain (`outer` wraps W, W wraps `inner`) is E0305.
int Checker::direct_wrap(const Enumeration* enumeration, const Type& inner) {
    if (!enumeration) {
        return -1;
    }
    for (size_t v = 0; v < enumeration->variants.size(); ++v) {
        const auto& variant = enumeration->variants[v];
        if (variant.wraps && variant.fields[0].type == inner) {
            return static_cast<int>(v);
        }
    }
    return -1;
}
int Checker::wrap_variant(const Type& outer, const Type& inner, Span span) {
    const auto* enumeration = wrapping_enum(outer);
    const auto direct = direct_wrap(enumeration, inner);
    if (!enumeration || direct >= 0) {
        return direct;
    }
    for (const auto& variant : enumeration->variants) {
        const auto* middle = variant.wraps ? wrapping_enum(variant.fields[0].type) : nullptr;
        for (const auto& step : middle ? middle->variants : std::vector<Variant>{}) {
            if (step.wraps && step.fields[0].type == inner) {
                fail_nonthrowing(s, "E0305",
                                 "wrapping is one step only: `" + display_type(outer) + "." +
                                     variant.name + "` wraps " +
                                     display_type(variant.fields[0].type) + ", which wraps " +
                                     display_type(inner) +
                                     "; map the error explicitly (.map_error)",
                                 span);
                return -1;
            }
        }
    }
    return -1;
}
const Enumeration* Checker::wrapping_enum(const Type& type) const {
    if (type.form != Type::Named) {
        return nullptr;
    }
    auto found = program.enumerations->find(type.name);
    return found == program.enumerations->end() ? nullptr : found->second;
}
// `return r;` / `=> r` with `r: Result<T, E>` in a `fails Outer` fn whose `Outer` wraps E
// (D-C211: any such expression, not only calls) = `return ok(try r);` (void T: `try r;
// return ok();`), so the wrap is the one `try` lowers.
bool Checker::wrap_return(Stmt& st) {
    if (!st.expr || result.form != Type::Result ||
        (st.expr->kind == Expr::Call && (st.expr->text == "ok" || st.expr->text == "err"))) {
        return false;
    }
    const auto given = hint(st.expr);
    if (aborted() || !given || given->form != Type::Result || *given->element != *result.element ||
        *given->error == *result.error) {
        return false;
    }
    const int wrap = wrap_variant(*result.error, *given->error, st.expr->span);
    if (aborted() || wrap < 0) {
        return false;
    }
    const auto span = st.expr->span;
    auto attempt = make_expr();
    attempt->kind = Expr::Try;
    attempt->text = "$return";
    attempt->span = span;
    attempt->args.push_back(std::move(st.expr));
    auto made = make_expr();
    made->kind = Expr::Call;
    made->text = "ok";
    made->span = span;
    if (result.element->name != "void" || result.element->form != Type::Named) {
        made->args.push_back(std::move(attempt));
        st.expr = std::move(made);
        return false;
    }
    auto first = make_stmt();
    first->kind = Stmt::Expression;
    first->span = span;
    first->expr = std::move(attempt);
    auto last = make_stmt();
    last->kind = Stmt::Return;
    last->span = st.span;
    last->expr = std::move(made);
    st.kind = Stmt::Block;
    st.statements.push_back(std::move(first));
    st.statements.push_back(std::move(last));
    return true;
}
void Checker::site_expression(E& e, const Type& type, const Function* callee,
                     size_t argument) {
    struct Restore {
        ConversionSite& site;
        ConversionSite outer;
        ~Restore() {
            site = outer;
        }
    } restore{cast_site, cast_site};
    // Follow only the declared input(s) of a returned call through nested
    // calls. Other arguments can still borrow a local for the call.
    const bool returned =
        !callee ||
        (cast_site.returned && (callee->borrow_source == argument ||
                                (callee->borrow_sources_more &&
                                 std::ranges::find(*callee->borrow_sources_more, argument) !=
                                     callee->borrow_sources_more->end())));
    cast_site = {e.get(), &e, callee, returned};
    expression(e, type);
}
void Checker::check_move(Expr& move) {
    const auto& value = *move.args[0];
    if (!value.type.copyable() && !value.is_place) {
        fail_nonthrowing(s, "E0106", "move requires an existing noncopyable place", move.span);
        return;
    }
    move.type = value.type;
    move.constant = value.constant;
    move.floating_constant = value.floating_constant;
    record_partial_move(value);
}
// L-DX.2: only the value delivered to the caller moves. Check first, so a call named
// ok or err stays a call and a copyable projection of an owner stays a copy.
void Checker::move_return_value(E& e) {
    visit_return_move_targets(e, [&](E& leaf) {
        if (aborted() || !leaf->is_place || leaf->type.copyable() || !return_move_place(*leaf)) {
            return;
        }
        auto move = make_expr();
        move->kind = Expr::Move;
        move->text = "move";
        move->span = leaf->span;
        move->args.push_back(std::move(leaf));
        check_move(*move);
        if (aborted()) {
            return;
        }
        leaf = std::move(move);
    });
}
// R9 step 3 (docs/history.md#async 2.1): what an `async fn` may declare before the
// transform handles it; its body checks like a sync body with `result` = the declared one.
void Checker::async_signature(const Function& f) {
    if (f.result.contains_borrow()) {
        fail_nonthrowing(
            s, "E0901",
            "an `async fn` returning a borrow is not implemented yet; return an owned value",
            f.span);
        return;
    }
    EnsureAsyncOperation(program, unit, s, f); // the transform lays out every async fn's frame, called or not
}
// L10.6b: resolve an Operation type (`async fn` frame, generic instance, or
// `std::task::Operation` impl) into its Output type, poll link_name, and optional InstanceCall.
void Checker::resolve_operation(const Type& op, Span expr_span, Span err_span, const char* construct,
                       Type& out_type, InternedString& out_link,
                       std::shared_ptr<const InstanceCall>& out_call) {
    if (op.form == Type::Named) {
        if (auto found = program.structures->find(op.name);
            found != program.structures->end() && found->second->async_fn) {
            out_type = found->second->async_fn->result;
            // R9 step 4: the poll the state machine calls (lowering await_binding).
            if (const auto* poll = found->second->async_fn->async_poll) {
                out_link = poll->link_name;
            }
            return;
        }
        if (auto found = program.structures->find(op.name);
            found != program.structures->end() && found->second->instance_of &&
            found->second->instance_of->async_fn) {
            // R9 s5: an instance of a generic async fn's operation (`await run<B>(t)`):
            // its result with the instance's args bound, polled by the template's poll
            // instantiated with them (the instantiator lays that frame out per instance).
            const auto& instance = *found->second;
            const Function& async_fn = *instance.instance_of->async_fn;
            Bindings bound;
            for (const auto& argument : instance.instance_args) {
                bound.emplace_back(argument);
            }
            Type made = substitute(async_fn, async_fn.result, bound);
            if (aborted()) {
                return;
            }
            if (made.form == Type::Result && !program.enumerations->contains(made.name)) {
                made = ResolveResultShape(program, unit, made, expr_span);
                if (aborted()) {
                    return;
                }
            }
            out_type = std::move(made);
            if (const auto* poll = async_fn.async_poll) {
                auto call = std::make_shared<InstanceCall>();
                call->generic = poll;
                call->args = instance.instance_args;
                if (!TypeMentionsParameter(op)) {
                    out_link = instance_link_name(poll->link_name, call->args);
                }
                out_call = std::move(call);
                {
                    const EffectCaptureScope fx_scope(program);
                    if (auto effect = fx_scope.Recorder()) {
                        effect->FunctionArgs(SummaryEffect::kAsyncPoll, *poll, out_call->args, !TypeMentionsParameter(op));
                    }
                }
            }
            return;
        }
        if (const auto* operation = program.lang_interface(LangItem::Operation);
            operation && SatisfiesInterface(program, op, operation)) {
            if (auto leaf = program.structures->find(op.name);
                leaf != program.structures->end()) {
                const auto& structure = *leaf->second;
                const auto* methods = structure.interface_methods.get();
                out_link =
                    methods && methods->contains("poll")
                        ? methods->at("poll").first->link_name
                        : "crux_fn_" + structure.module_name + '$' + structure.name + ".poll";
                // RF2.d.6 (Rhift F-046): a concrete instance (`await GenOp<Tag> { .. }`)
                // polls its template's `poll` instantiated with the instance's args, like
                // a bound call on the instance (D479).
                // R9 s5 (Rhift F-046 rest): in a generic body (`await GenOp<B> { .. }`) the
                // args are parametric; each instance's clone substitutes them.
                const Function* poll = nullptr;
                const bool concrete = !TypeMentionsParameter(op);
                if (structure.instance_of) {
                    const std::string key = ConformanceKey(program, op);
                    if (auto met =
                            program.conformance_methods.find({operation, key, "", "poll"});
                        met != program.conformance_methods.end()) {
                        poll = met->second.first;
                    }
                    if (!poll) {
                        poll = find_method(op, "poll", expr_span);
                        if (aborted()) {
                            return;
                        }
                    }
                }
                if (poll && !poll->link_name.empty() &&
                    poll->generics.size() == structure.instance_args.size()) {
                    auto call = std::make_shared<InstanceCall>();
                    call->generic = poll;
                    call->args = structure.instance_args;
                    if (concrete) {
                        out_link = instance_link_name(poll->link_name, call->args);
                    }
                    out_call = std::move(call);
                    {
                        const EffectCaptureScope fx_scope(program);
                        if (auto effect = fx_scope.Recorder()) {
                            effect->FunctionArgs(SummaryEffect::kOperationPoll, *poll, out_call->args, concrete);
                        }
                    }
                } else if (structure.instance_of || !structure.generics.empty()) {
                    fail_nonthrowing(
                        s, "E0901",
                        "awaiting an instance of a generic operation type is not "
                        "implemented yet; bind it in a non-generic leaf",
                        expr_span);
                    return;
                }
            }
            GenericParam bound;
            bound.name = "O";
            bound.interfaces.push_back({&unit, operation});
            Type parameter{"O"};
            parameter.form = Type::Parameter;
            out_type = project_associated(program, bound, op,
                                          projection_type(parameter, "Output", false));
            return;
        }
    }
    if (op.form == Type::Parameter) {
        if (const auto* operation = program.lang_interface(LangItem::Operation);
            operation && SatisfiesInterface(program, op, operation)) {
            GenericParam bound;
            bound.name = "O";
            bound.interfaces.push_back({&unit, operation});
            Type parameter{"O"};
            parameter.form = Type::Parameter;
            out_type = project_associated(program, bound, op,
                                          projection_type(parameter, "Output", false));
            return;
        }
    }
    fail_nonthrowing(s, "E0921",
                     std::string("`") + construct +
                         "` needs an operation (an `async fn` call or a std::task::Operation value), "
                         "found " +
                         display(op),
                     err_span);
}
E Checker::make_async_let_condition(Type out_type, InternedString out_link,
                           std::shared_ptr<const InstanceCall> out_call, Span span) {
    auto cond = make_expr();
    cond->kind = Expr::Call;
    cond->text = "$async_let";
    cond->span = span;
    cond->type = std::move(out_type);
    cond->link_name = out_link;
    cond->instance_call = std::move(out_call);
    if (const auto* cx = program.lang_struct(LangItem::Context); cx && program.structures) {
        std::string key = cx->type.name.str();
        const auto tail = key.rfind(cx->name);
        if (tail != std::string::npos) {
            key.replace(tail, cx->name.size(), "CancelScope");
        } else {
            key = "CancelScope";
        }
        if (auto cs_it = program.structures->find(key); cs_it != program.structures->end()) {
            const Structure& cs_struct = *cs_it->second;
            const Function* fn_new = nullptr;
            const Function* fn_scope = nullptr;
            for (const auto& u : program.units) {
                if (u->module.name != cs_struct.module_name) {
                    continue;
                }
                for (const auto& f : u->module.functions) {
                    if (f.name == "CancelScope.new") {
                        fn_new = &f;
                    } else if (f.name == "CancelScope.scope") {
                        fn_scope = &f;
                    }
                }
                break;
            }
            if (fn_new && fn_scope) {
                auto call_new = make_expr();
                call_new->kind = Expr::Call;
                call_new->span = span;
                call_new->type = fn_new->result;
                call_new->link_name = fn_new->link_name;
                cond->args.push_back(std::move(call_new));

                auto call_scope = make_expr();
                call_scope->kind = Expr::Call;
                call_scope->span = span;
                call_scope->type = fn_scope->result;
                call_scope->link_name = fn_scope->link_name;
                cond->args.push_back(std::move(call_scope));
            }
        }
    }
    return cond;
}
// `await op`: only in an `async fn` (E0920); `op` is an `async fn` call's operation or a
// value whose type implements std::task::Operation (E0921); the result is the operation's
// (`R fails E` stays a result: `try await`).
void Checker::await_expression(E& e) {
    if (!current_function || !current_function->async_function) {
        fail_nonthrowing(
            s, "E0920",
            "`await` is allowed only in an `async fn`; a sync caller runs the operation "
            "with an executor (`task::block_on(op)`)",
            e->span);
        return;
    }
    const bool saved_allow_al = allow_async_let_await;
    struct AllowGuard {
        bool& flag;
        bool saved;
        ~AllowGuard() { flag = saved; }
    } allow_guard{allow_async_let_await, saved_allow_al};
    allow_async_let_await = e->args[0] && e->args[0]->kind == Expr::Name;
    expression(e->args[0]);
    allow_async_let_await = saved_allow_al;
    if (aborted()) {
        return;
    }
    const Type op = e->args[0]->type;
    resolve_operation(op, e->span, e->args[0]->span, "await", e->type, e->link_name,
                      e->instance_call);
    if (aborted()) {
        return;
    }
    if (e->args[0]->kind == Expr::Name && async_let_polls.contains(e->args[0]->symbol)) {
        auto move = make_expr();
        move->kind = Expr::Move;
        move->text = "move";
        move->span = e->args[0]->span;
        move->args.push_back(std::move(e->args[0]));
        check_move(*move);
        if (aborted()) {
            return;
        }
        e->args[0] = std::move(move);
    }
}

}  // namespace Agni
