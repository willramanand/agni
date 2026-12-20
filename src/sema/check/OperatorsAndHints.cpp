#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace crux {

namespace {
static E synthesize_caller(Span span, const Type& caller_type, const Function* current_function) {
    auto call = make_expr();
    call->kind = Expr::PointerMethod;
    call->text = "caller_location";
    call->type = caller_type;
    call->span = span;
    call->link_name = current_function ? current_function->name : "<top>";
    call->is_place = false;
    return call;
}
}  // namespace

void Checker::invalidate_hint(const Expr* e) const {
    if (!hint_cache[0].empty()) {
        hint_cache[0].erase(e);
    }
    if (!hint_cache[1].empty()) {
        hint_cache[1].erase(e);
    }
}
void Checker::invalidate_hint_tree(const Expr& e) const {
    invalidate_hint(&e);
    for (const auto& arg : e.args) {
        if (arg) {
            invalidate_hint_tree(*arg);
        }
    }
}
E Checker::make_expr() const {
    auto out = crux::make_expr();
    // Evict any stale cache entry from a previously freed Expr at this same address.
    invalidate_hint(out.get());
    return out;
}
E Checker::make_caller(Span span, const Type& caller_type) const {
    auto out = synthesize_caller(span, caller_type, current_function);
    invalidate_hint_tree(*out);
    return out;
}
E Checker::clone_constant(const Expr& e, Span span) const {
    auto out = clone_constant_expr(e, span);
    invalidate_hint_tree(*out);
    return out;
}
void Checker::clear_hint_cache() {
    hint_cache[0].clear();
    hint_cache[1].clear();
}
void Checker::array_base(E& e) {
    allow_unsized = true;
    expression(e);
    allow_unsized = false;
    if (e->type.pointer()) {
        pointer_operator(e->span);
    }
    array_place(e);
}
// Spec 15 Raw memory rule 10: no pointer operators (`p + n`, `p[i]`); one spelling.
void Checker::pointer_operator(Span span) {
    s.fail("E0830",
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
    if (viewed_text(e->args[0]->type)) {
        text_slice(e, access);
        return;
    }
    const Type operand = e->args[0]->type;
    array_place(e->args[0]);
    if (!operand.reference()) {
        refuse_packed_borrow(*e->args[0], "a view (`slice`)");
        if (foreign_root(*e->args[0]) >= 0) {
            // The view is a safe reference to C storage (spec 14): same rule as `&g`.
            s.fail("E0601",
                   "a safe view of C storage cannot be formed; take `&raw` / `&raw mut` in "
                   "an `unsafe { }` block",
                   e->span);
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
            s.fail("E0104", "an exclusive view requires a mutable place", e->span);
        }
    }
    check_index_operand(e->args[1]);
    if (e->args.size() > 2) {
        check_index_operand(e->args[2]);
    }
    if (base.length != Type::unsized) {
        const auto length = static_cast<Wide>(base.length);
        const auto& start = e->args[1]->constant;
        const WideConstant end =
            e->args.size() > 2 ? e->args[2]->constant : WideConstant{length};
        if ((start && *start > length) || (end && *end > length) ||
            (start && end && *start > *end)) {
            s.fail("E0501", "constant slice range is out of bounds for " + base.name, e->span);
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
        s.fail("E0104", "a `StringView` is read-only; `&mut s[a..b]` has no text form",
               e->span);
    }
    dereference(e->args[0]);
    const Type text = e->args[0]->type;
    auto bytes = make_expr();
    bytes->kind = Expr::Cast;
    bytes->span = e->args[0]->span;
    bytes->type = Type::compose(Type::SharedReference, Type::array(Type{"u8"}, Type::unsized));
    bytes->args.push_back(std::move(e->args[0]));
    e->args[0] = std::move(bytes);
    dereference_one(e->args[0]);
    check_index_operand(e->args[1]);
    if (e->args.size() > 2) {
        check_index_operand(e->args[2]);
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
                    s.fail("E0102",
                           "a `params` argument list is a shared view; note: write `&[..]`",
                           arg->span);
                }
                arg->params_pack = true; // `f(&[a, b])`: the written element form
                return;
            }
            if (const auto told = hint(arg->args[0]);
                told && told->form == Type::Array && told->length != Type::unsized) {
                return; // `f(&arr)` (pass-through wins over a slice element, D616)
            }
        }
        if (const auto told = hint(arg)) {
            if (told->slice() && (!element.slice() || *told == view)) {
                return; // `f(view)`
            }
            if (told->form == Type::Array && told->length != Type::unsized &&
                element.form != Type::Array && arg->kind != Expr::ArrayLiteral) {
                std::string message = "a fixed array is not a `params` view; note: write `&";
                message += arg->kind == Expr::Name ? arg->text : std::string("arr");
                message += "` to pass it";
                s.fail("E0102", message, arg->span);
            }
        }
    }
    auto literal = make_expr();
    literal->kind = Expr::ArrayLiteral;
    literal->span = last < e->args.size()
                        ? Span{e->args[last]->span.start, e->args.back()->span.end}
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
        if (!element) {
            element = item->type;
        }
    }
    if (!element) {
        s.fail("E0102",
               "cannot infer the element type of an empty `params` argument list; write the "
               "type argument explicitly",
               e->span);
    }
    literal->type = Type::array(*element, literal->args.size());
    auto temporary = make_expr();
    temporary->kind = Expr::Temporary;
    temporary->span = literal->span;
    temporary->type = literal->type;
    temporary->symbol = symbols_.FreshId(temporary->span);
    temporary->is_place = true;
    temporary->args.push_back(std::move(literal));
    e->args[0] = std::move(temporary);
    e->text = "&";
    e->type = Type::compose(Type::SharedReference, Type::array(*element, Type::unsized));
}
void Checker::array_place(E& e) {
    for (size_t deref_steps = 0;; ++deref_steps) {
        dereference(e);
        // H7.3: `v[i]` reads / writes lane i of a Simd (spec SIMD rule 2).
        if (e->type.form == Type::Array || e->type.simd()) {
            break;
        }
        if (deref_steps >= max_deref_steps || !try_deref_step(e, e->span)) {
            s.fail("E0102", "type '" + display_type(e->type) + "' is not an array or slice",
                   e->span);
        }
    }
    if (!e->is_place) {
        auto temporary = make_expr();
        temporary->kind = Expr::Temporary;
        temporary->span = e->span;
        temporary->type = e->type;
        temporary->symbol = symbols_.FreshId(temporary->span);
        temporary->is_place = true;
        temporary->args.push_back(std::move(e));
        e = std::move(temporary);
    }
}
// A generic method's result binds only at the checked call (D468): no hint when it
// mentions the method's parameters.
// A method of a generic struct (D476) whose only generics are the owner's: the receiver's
// instance binds them, so `u.as_mut_ptr().cast<U>()` chains (h2-4a-checks).
std::optional<Type> Checker::method_hint(const Function* f, const std::optional<Type>& receiver,
                                const TypeArguments* type_args) {
    if (!f) {
        return {};
    }
    if (!f->generics.empty() && NeedsSubstitution(f->result)) {
        if (!receiver || f->parameters.empty()) {
            return {};
        }
        size_t method_params = 0;
        for (size_t gi = f->owner_generics; gi < f->generics.size(); ++gi) {
            if (!f->generics[gi].name.starts_with("$Fn")) {
                ++method_params;
            }
        }
        const bool explicit_method_args =
            type_args && !type_args->empty() &&
            (type_args->size() == method_params ||
             type_args->size() == f->generics.size() - f->owner_generics);
        if (f->generics.size() != f->owner_generics && !explicit_method_args) {
            return {};
        }
        Type pattern = f->parameters[0].type, told = *receiver;
        while (pattern.reference() || pattern.form == Type::Owner) {
            pattern = *pattern.element;
        }
        while (told.reference() || told.form == Type::Owner) {
            told = *told.element;
        }
        Bindings bound(f->generics.size());
        if (!unify(*f, pattern, told, bound)) {
            return {};
        }
        if (explicit_method_args) {
            for (size_t i = 0; i < method_params; ++i) {
                const auto& w = (*type_args)[i];
                if (w.value) {
                    return {};
                }
                bound[f->owner_generics + i] = ResolveLocalType(program, unit, scopes, w.type, w.span);
            }
        }
        if (mentions_unbound(*f, f->result, bound)) {
            return {};
        }
        return substitute(*f, f->result, bound);
    }
    return f->result;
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
                s.fail("E0305",
                       "wrapping is one step only: `" + display_type(outer) + "." +
                           variant.name + "` wraps " + display_type(variant.fields[0].type) +
                           ", which wraps " + display_type(inner) +
                           "; map the error explicitly (.map_error)",
                       span);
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
    if (!given || given->form != Type::Result || *given->element != *result.element ||
        *given->error == *result.error ||
        wrap_variant(*result.error, *given->error, st.expr->span) < 0) {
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
        s.fail("E0106", "move requires an existing noncopyable place", move.span);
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
        if (!leaf->is_place || leaf->type.copyable() || !return_move_place(*leaf)) {
            return;
        }
        auto move = make_expr();
        move->kind = Expr::Move;
        move->text = "move";
        move->span = leaf->span;
        move->args.push_back(std::move(leaf));
        check_move(*move);
        leaf = std::move(move);
    });
}
// R9 step 3 (docs/history.md#async 2.1): what an `async fn` may declare before the
// transform handles it; its body checks like a sync body with `result` = the declared one.
void Checker::async_signature(const Function& f) {
    if (f.result.contains_borrow()) {
        s.fail("E0901",
               "an `async fn` returning a borrow is not implemented yet; return an owned value",
               f.span);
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
            if (made.form == Type::Result && !program.enumerations->contains(made.name)) {
                made = ResolveResultShape(program, unit, made, expr_span);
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
                    s.fail("E0901",
                           "awaiting an instance of a generic operation type is not "
                           "implemented yet; bind it in a non-generic leaf",
                           expr_span);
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
    s.fail("E0921",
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
        s.fail("E0920",
               "`await` is allowed only in an `async fn`; a sync caller runs the operation "
               "with an executor (`task::block_on(op)`)",
               e->span);
    }
    const bool saved_allow_al = allow_async_let_await;
    allow_async_let_await = e->args[0] && e->args[0]->kind == Expr::Name;
    try {
        expression(e->args[0]);
    } catch (...) {
        allow_async_let_await = saved_allow_al;
        throw;
    }
    allow_async_let_await = saved_allow_al;
    const Type op = e->args[0]->type;
    resolve_operation(op, e->span, e->args[0]->span, "await", e->type, e->link_name,
                      e->instance_call);
    if (e->args[0]->kind == Expr::Name && async_let_polls.contains(e->args[0]->symbol)) {
        auto move = make_expr();
        move->kind = Expr::Move;
        move->text = "move";
        move->span = e->args[0]->span;
        move->args.push_back(std::move(e->args[0]));
        check_move(*move);
        e->args[0] = std::move(move);
    }
}
bool Checker::user_operand(const Type& t) const {
    // D780: the StringView lang item keeps its built-in text operators (`+` fold, slicing).
    // A scalar name is reserved (E0101), so it skips the two program-wide map lookups (P2 a2:
    // every `i32 + i32` paid them, a cache-missing walk that grows with the program).
    return t.form == Type::Named && !t.bits() && !t.string_view() &&
           (program.structures->contains(t.name) || program.enumerations->contains(t.name));
}
// A Binary / Unary whose left (only) operand is a user struct / enum becomes a call of its
// std::ops conformance method (`a * b` -> `Vec3.Mul<f32>.mul(a, b)`): the left type selects
// the conformances, the right operand's type picks among them. Returns false when the
// operator stays built in. `!=` = `!a.eq(&b)`.
// Search visible statement methods even when a private implementation was
// rejected before registration, so the call retains its E0111 diagnostic.
// Compare the resolved interface, including aliases and re-exports.
std::vector<Function*> Checker::statement_operator_methods(const Type& left, const Interface* interface,
                                                  std::string_view method, const E& operand,
                                                  Span span) {
    if (!interface) {
        return {};
    }
    const bool floating = IsFloatingLiteral(operand);
    const bool integral = !floating && operand->kind == Expr::Integer &&
                          operand->literal == Expr::Literal::Number;
    const auto& homes = reexport_homes();
    std::vector<Function*> found;
    const auto* ci = program.check_index ? program.check_index->BodyDeclarations() : nullptr;
    for (auto* home : homes) {
        auto visit_fn = [&](Function& g) {
            // An untyped literal left operand (`2.0 * v`) takes any scalar of its kind.
            const bool fits = g.method_type && (*g.method_type == left ||
                                                (floating && g.method_type->floating()) ||
                                                (integral && g.method_type->integer()));
            if (!g.conformance_statement || !fits || g.parameters.size() != 2) {
                return;
            }
            auto* owner = FindDeclaringUnit(program, *home);
            const auto implements = [&](size_t index) {
                if (!owner || index >= home->statement_records.size()) {
                    return false;
                }
                const auto& written = home->statement_records[index].interface_type;
                return FindWrittenInterface(program, *owner, written) == interface;
            };
            if ((implements(*g.conformance_statement) ||
                 std::ranges::any_of(g.also_implements, implements)) &&
                std::ranges::find(found, &g) == found.end()) {
                // As impl_method: a private statement method of another module is E0111,
                // a poisoned one silences the call (D201).
                if (home != &module && !g.public_symbol) {
                    s.fail("E0111",
                           "method '" + g.name + "' is private to module " + home->name, span);
                }
                note_import_use(home);
                found.push_back(usable(&g));
            }
        };
        if (ci) {
            for (Function* g : ci->ImplementationsNamed(home, method)) {
                if (DeclarationIndex::IsDeclaredFunction(*home, g)) {
                    visit_fn(*g);
                }
            }
        } else {
            for (auto& g : home->functions) {
                if (g.conformance_statement &&
                    std::string_view(g.name).substr(g.name.rfind('.') + 1) == method) {
                    visit_fn(g);
                }
            }
        }
    }
    return found;
}
// L-6 (D1045): the element enum `E` of an expected `std::flags::Flags<E>`, else null.
const Type* Checker::flags_element(const Type& type) const {
    if (type.form != Type::Named) {
        return nullptr;
    }
    const auto found = program.structures->find(type.name);
    if (found == program.structures->end()) {
        return nullptr;
    }
    const Structure& structure = *found->second;
    if (!program.is_lang_item(LangItem::Flags, &structure) ||
        structure.instance_args.size() != 1) {
        return nullptr;
    }
    return &structure.instance_args[0];
}
// L-6 (D1045, D1046): where a `Flags<E>` is expected, the variant literal `.v` / `E.v` of
// a fieldless enum `E` is the one-bit set `{ bits: 1 << index }` (index = declaration
// order, at most 32 variants). The node becomes that initializer; false = not a flags use.
bool Checker::flag_literal(E& e, const Type& expected) {
    const Type* element = flags_element(expected);
    if (!element) {
        return false;
    }
    const auto variant = variant_named(e->text, e->span, *element, e.get());
    if (!variant || variant->first->type != *element) {
        return false; // not a variant of E: the ordinary path reports it
    }
    const Enumeration& enumeration = *variant->first;
    // A bad element enum is reported once per enum (not per literal x variant); the
    // literal then becomes the empty set so no shift by >= 64 is ever computed.
    const auto payload = std::ranges::find_if(enumeration.variants,
                                              [](const auto& v) { return !v.fields.empty(); });
    const bool backed = enumeration.has_backing_int();
    const bool too_many = enumeration.variants.size() > 32;
    const bool bad = backed || payload != enumeration.variants.end() || too_many;
    if (bad && flag_enums_reported.insert(&enumeration).second) {
        if (backed) {
            s.fail("E0102",
                   "Flags<" + display_type(*element) +
                       "> requires an unbacked fieldless enum; '" + enumeration.name +
                       "' has explicit backing type '" + display_type(*enumeration.repr_type) +
                       "'",
                   e->span);
        } else if (payload != enumeration.variants.end()) {
            s.fail("E0102",
                   "Flags<" + display_type(*element) + "> needs a fieldless enum; variant '" +
                       payload->name + "' has a payload",
                   e->span);
        } else {
            s.fail("E0102",
                   "Flags<" + display_type(*element) + "> holds at most 32 variants; " +
                       display_type(*element) + " has " +
                       std::to_string(enumeration.variants.size()),
                   e->span);
        }
    }
    links_.IndexVariant(e->text, e->span, enumeration, variant->second);
    auto bits = make_expr();
    bits->kind = Expr::Integer;
    bits->literal = Expr::Literal::Number;
    bits->text = bad ? "0" : std::to_string(uint64_t{1} << variant->second);
    bits->span = e->span;
    e->kind = Expr::Initializer;
    e->text.clear();
    e->field_names = {"bits"};
    e->field_indices.clear();
    e->args.clear();
    e->args.push_back(std::move(bits));
    expression(e, expected);
    return true;
}
std::optional<std::pair<LangItem, std::string_view>>
Checker::operator_interface_method(std::string_view op, bool is_unary, bool allow_comparison) {
    if (is_unary) {
        if (op == "-") {
            return std::pair<LangItem, std::string_view>{LangItem::Neg, "neg"};
        }
        if (op == "~") {
            return std::pair<LangItem, std::string_view>{LangItem::BitNot, "bitnot"};
        }
        return std::nullopt;
    }
    static constexpr std::array<
        std::pair<std::string_view, std::pair<LangItem, std::string_view>>, 16>
        table{{{"+", {LangItem::Add, "add"}},
               {"-", {LangItem::Sub, "sub"}},
               {"*", {LangItem::Mul, "mul"}},
               {"/", {LangItem::Div, "div"}},
               {"%", {LangItem::Rem, "rem"}},
               {"&", {LangItem::BitAnd, "bitand"}},
               {"|", {LangItem::BitOr, "bitor"}},
               {"^", {LangItem::BitXor, "bitxor"}},
               {"<<", {LangItem::Shl, "shl"}},
               {">>", {LangItem::Shr, "shr"}},
               {"==", {LangItem::Eq, "eq"}},
               {"!=", {LangItem::Eq, "eq"}},
               {"<", {LangItem::Order, "compare"}},
               {"<=", {LangItem::Order, "compare"}},
               {">", {LangItem::Order, "compare"}},
               {">=", {LangItem::Order, "compare"}}}};
    const size_t limit = allow_comparison ? table.size() : 10;
    for (size_t i = 0; i < limit; ++i) {
        if (table[i].first == op) {
            return table[i].second;
        }
    }
    return std::nullopt;
}
bool Checker::operator_call(E& e, ExpectedType expected) {
    const bool is_unary = e->kind == Expr::Unary;
    // L-6 (D1045): `.a | .b` (or `E.a | E.b`) where a `Flags<E>` is expected: the left
    // variant literal is a one-bit set, so the operator is the set's (no hint: `.a` alone
    // has no type).
    const Type* flag_element = !is_unary && expected ? flags_element(*expected) : nullptr;
    bool flag_left =
        flag_element && e->args[0]->kind == Expr::Variant && e->args[0]->args.empty();
    auto left = flag_left ? std::optional<Type>(*expected) : hint(e->args[0]);
    if (flag_element && left && *left == *flag_element) {
        flag_left = true; // `E.a | ..`: checked as the one-bit set too
        left = *expected;
    }
    // RF2.d.6 (Rhift F-031): `.a | .b | .c` = `(.a | .b) | .c`; the untyped left chain
    // checks as the expected set too (its own left variant then does).
    if (flag_element && !left && e->args[0]->kind == Expr::Binary) {
        flag_left = true;
        left = *expected;
    }
    // A borrowed operand (`a: &V`, `a == b`) selects the conformances of the pointee;
    // `receiver` re-borrows / copies it out of the reference.
    while (left && left->reference()) {
        left = *left->element;
    }
    // H3.1c (D706): a `distinct D: T` keeps its built-in `==` / `!=` (and refusal of every
    // other operator) through `distinct_compare`; it never dispatches to std::ops.
    // c7 slice 3: a type parameter (`a + b`, a: T) dispatches through its bounds; the
    // instance turns a scalar receiver back into the built-in operator (instances.cpp).
    const bool parameter = left && left->form == Type::Parameter;
    // c7 slice 3: a scalar left operand with a user-type right one (`2.0 * v`) dispatches to
    // the scalar's statement conformance `f32 impl ops::Mul<V>;` (D735).
    if (!left && !is_unary &&
        (IsFloatingLiteral(e->args[0]) ||
         (e->args[0]->kind == Expr::Integer && e->args[0]->literal == Expr::Literal::Number))) {
        left = Type{IsFloatingLiteral(e->args[0]) ? "f64" : "i32"}; // an untyped literal
    }
    const std::string_view text = e->text;
    const bool comparison = text == "==" || text == "!=" || text == "<" || text == "<=" ||
                            text == ">" || text == ">="; // Eq / Order take no Rhs
    const bool scalar_left =
        !is_unary && !comparison && left && !parameter && left->form == Type::Named &&
        (left->numeric() || left->name == "bool" || left->character()) && [&] {
            auto right = hint(e->args[1]);
            while (right && right->reference()) {
                right = *right->element;
            }
            return right && user_operand(*right) && !DistinctStructure(program, *right);
        }();
    const bool sv_eq = !is_unary && (text == "==" || text == "!=") && left &&
                       left->string_view() && program.lang_interface(LangItem::Eq) != nullptr;
    if (!left || (!parameter && !scalar_left && !sv_eq && !user_operand(*left)) ||
        DistinctStructure(program, *left) ||
        ((text == "==" || text == "!=") && BackedEnumeration(program, *left))) {
        return false;
    }
    const std::string op = e->text;
    const auto entry = operator_interface_method(op, is_unary, true);
    if (!entry) {
        s.fail("E0102",
               "operator '" + op + "' cannot be overloaded (spec 11 Operators); " +
                   display_type(*left) + " has no built-in '" + op + "'",
               e->span);
    }
    const auto [role, method] = *entry;
    const auto interface_name = lang_item_spec(role).name();
    const Interface* interface = program.lang_interface(role);
    const auto key = ConformanceKey(program, *left);
    std::vector<Function*> candidates;
    if (parameter) {
        if (interface && SatisfiesInterface(program, *left, interface)) {
            candidates.push_back(bound_method(*left, std::string(method), e->span));
        }
    } else if (scalar_left) {
        candidates = statement_operator_methods(*left, interface, method, e->args[0], e->span);
    } else if (interface) {
        const bool conditional = program.conformance_conditions.contains({interface, key});
        bool excluded = false;
        for (auto it = program.conformance_methods.lower_bound({interface, key, "", ""});
             it != program.conformance_methods.end() && std::get<0>(it->first) == interface &&
             std::get<1>(it->first) == key;
             ++it) {
            if (std::get<3>(it->first) == method) {
                if (conditional &&
                    !SatisfiesInterface(program, *left, interface, &std::get<2>(it->first))) {
                    excluded = true;
                    continue;
                }
                candidates.push_back(it->second.first);
            }
        }
        // R5c.1 slice 3 (D-C294): a conditional conformance answers only the instances
        // meeting its head.
        if (excluded && candidates.empty()) {
            std::string message = "operator '";
            message += op;
            message += "' needs ";
            message += display_type(*left);
            message += " to implement ops::";
            message += interface_name;
            message += "; its conformance holds only when the type arguments meet its bounds";
            s.fail("E0414", message, e->span);
        }
    }
    const std::string what = "ops::" + std::string(interface_name);
    if (candidates.empty()) {
        s.fail("E0102",
               "operator '" + op + "' needs " + display_type(*left) + " to implement " + what +
                   " (spec 11 Operators)",
               e->span);
    }
    // Spec 11: concrete comparisons also require equality with Self (D732).
    const bool ordering = role == LangItem::Order;
    if (const Interface* eq = program.lang_interface(LangItem::Eq);
        ordering && eq && !SatisfiesBound(program, *left, eq, {})) {
        s.fail("E0102",
               display_type(*left) + " implements ops::Order but not ops::Eq; Order requires Eq"
                                     " (spec 11 Operators)",
               e->span);
    }
    Function* chosen = candidates.size() == 1 ? candidates[0] : nullptr;
    if (!chosen) {
        // Several `Mul<A>` conformances: the right operand's type picks one; an untyped
        // literal picks the only integer / floating right operand type.
        auto right = hint(e->args[1]);
        while (right && right->reference()) {
            right = *right->element;
        }
        const bool floating = IsFloatingLiteral(e->args[1]);
        const bool integral = !floating && e->args[1]->kind == Expr::Integer &&
                              e->args[1]->literal == Expr::Literal::Number;
        for (auto* f : candidates) {
            const Type& param = f->parameters[1].type;
            Type want = param.reference() ? *param.element : param;
            if (role == LangItem::Eq && TypeMentionsParameter(want)) {
                if (const auto* args = instance_parts(*left).second) {
                    want = substitute_type_params(program, f->generics, *args, want);
                }
            }
            const bool fits = right      ? *right == want
                              : floating ? want.floating()
                              : integral ? want.integer()
                                         : false;
            if (fits) {
                if (chosen) {
                    std::string message = "operator '" + op;
                    message += "': the right operand fits several ";
                    message += what;
                    message += " conformances of ";
                    message += display_type(*left);
                    message += "; give it a type";
                    s.fail("E0102", message, e->args[1]->span);
                }
                chosen = f;
            }
        }
        if (!chosen) {
            s.fail("E0102",
                   "operator '" + op + "': no " + what + " conformance of " +
                       display_type(*left) + " takes this right operand" +
                       (right ? " (" + display_type(*right) + ")" : std::string()),
                   e->args[1]->span);
        }
    }
    if (e->args[0]->kind == Expr::PlaceValue && !left->copyable()) {
        s.fail("E0102",
               "compound assignment '" + op + "=' needs a copyable " + display_type(*left) +
                   " (spec 11 Operators); write `a = a " + op + " b`",
               e->span);
    }
    auto call = make_expr();
    call->kind = Expr::MethodCall;
    call->text = std::string(method);
    call->span = e->span;
    call->args = std::move(e->args);
    operator_methods[call.get()] = chosen;
    if (flag_left) {
        flag_receivers[call.get()] = *left;
    }
    invalidate_hint(e.get());
    if (op == "!=") {
        e->args.clear();
        e->kind = Expr::Unary;
        e->text = "!";
        e->args.push_back(std::move(call));
    } else if (ordering) {
        // `a < b` = `a.compare(&b).is_lt()` (std::ops Ordering methods).
        e->args.clear();
        e->kind = Expr::MethodCall;
        e->text = op == "<" ? "is_lt" : op == "<=" ? "is_le" : op == ">" ? "is_gt" : "is_ge";
        e->args.push_back(std::move(call));
    } else {
        e = std::move(call);
    }
    expression_value(e, expected);
    return true;
}
Function* Checker::index_method(const Type& base, LangItem role, std::string_view method,
                       const E& index) {
    const Interface* interface = program.lang_interface(role);
    if (!interface) {
        return nullptr;
    }
    std::vector<Function*> candidates;
    if (base.form == Type::Parameter) {
        if (SatisfiesInterface(program, base, interface)) {
            candidates.push_back(bound_method(base, std::string(method), index->span));
        }
    } else {
        const auto key = ConformanceKey(program, base);
        for (auto it = program.conformance_methods.lower_bound({interface, key, "", ""});
             it != program.conformance_methods.end() && std::get<0>(it->first) == interface &&
             std::get<1>(it->first) == key;
             ++it) {
            if (std::get<3>(it->first) == method) {
                candidates.push_back(it->second.first);
            }
        }
    }
    if (candidates.size() <= 1) {
        return candidates.empty() ? nullptr : candidates[0];
    }
    // `Index<usize>` + `Index<Key>`: the index operand's type picks; an untyped integer
    // literal picks `usize` (else the only integer Idx).
    auto given = hint(index);
    // `-1` is a unary minus over a literal: still a literal, and only a signed Idx takes it.
    const Expr* operand = index.get();
    const bool negated =
        operand->kind == Expr::Unary && operand->text == "-" && operand->args.size() == 1;
    if (negated) {
        operand = operand->args[0].get();
    }
    const bool literal =
        !given && operand->kind == Expr::Integer && operand->literal == Expr::Literal::Number;
    Function* chosen = nullptr;
    Function* widened = nullptr;
    Function* integral = nullptr;
    for (auto* f : candidates) {
        const Type& want = f->parameters[1].type;
        if (given && *given == want) {
            chosen = f;
        }
        if (given && !widened && index_widens(*given, want)) {
            widened = f;
        }
        if (literal && want.integer() && (!negated || want.signed_int())) {
            if (want.name == (negated ? "isize" : "usize")) {
                chosen = f;
            }
            integral = integral ? integral : f;
        }
    }
    if (!chosen && widened) {
        chosen = widened;
    }
    if (!chosen && literal) {
        chosen = integral;
    }
    if (!chosen) {
        s.fail("E0102",
               "indexing: no ops::" + interface->name + " conformance of " +
                   display_type(base) + " takes this index" +
                   (given ? " (" + display_type(*given) + ")" : std::string()),
               index->span);
    }
    return chosen;
}
bool Checker::index_operator(E& e, const std::optional<Type>& expected) {
    auto base = hint(e->args[0]);
    if (!base && e->args[0]->kind != Expr::ArrayLiteral &&
        e->args[0]->kind != Expr::ArrayRepeat && e->args[0]->kind != Expr::Null) {
        {
            const bool prev_unsized = allow_unsized;
            allow_unsized = true;
            PlaceMark operand{place_operands, e->args[0].get()};
            expression(e->args[0]);
            allow_unsized = prev_unsized;
        }
        e->args[0]->prechecked = true;
        base = e->args[0]->type;
    }
    Function* read = nullptr;
    for (size_t deref_steps = 0;; ++deref_steps) {
        while (base && (base->reference() || base->form == Type::Owner)) {
            base = *base->element;
        }
        if (!base || (base->form != Type::Parameter &&
                      (!user_operand(*base) || DistinctStructure(program, *base)))) {
            return false;
        }
        read = index_method(*base, LangItem::Index, "index", e->args[1]);
        if (read) {
            break;
        }
        if (deref_steps >= max_deref_steps ||
            !lookup_deref_fn(*base, LangItem::Deref, "deref", e->span)) {
            s.fail("E0102",
                   "indexing needs " + display_type(*base) +
                       " to implement ops::Index (spec 11 Operators)",
                   e->span);
        }
        if (!e->args[0]->prechecked) {
            {
                const bool prev_unsized = allow_unsized;
                allow_unsized = true;
                PlaceMark operand{place_operands, e->args[0].get()};
                expression(e->args[0]);
                allow_unsized = prev_unsized;
            }
            e->args[0]->prechecked = true;
        }
        if (!try_deref_step(e->args[0], e->span)) {
            return false;
        }
        e->args[0]->prechecked = true;
        base = e->args[0]->type;
    }
    Function* write = index_method(*base, LangItem::IndexMut, "index_mut", e->args[1]);
    if (write && base->form != Type::Parameter && read->result.element &&
        write->result.element && *read->result.element != *write->result.element) {
        s.fail("E0102",
               display_type(*base) + ": the ops::IndexMut Output must be the ops::Index one",
               e->span);
    }
    auto call = make_expr();
    call->kind = Expr::MethodCall;
    call->text = "index";
    call->span = e->span;
    call->args = std::move(e->args);
    if (read->parameters.size() == 2 && read->parameters[1].type == Type{"usize"}) {
        check_index_operand(call->args[1]);
        call->args[1]->prechecked = true;
    }
    operator_methods[call.get()] = read;
    // The Index node itself becomes the Dereference, so place marks on it stay valid.
    e->args.clear();
    e->kind = Expr::Dereference;
    e->args.push_back(std::move(call));
    index_places[e.get()] = write;
    expression_value(e, expected);
    return true;
}
// A mutable use of `place` (assignment target, `&mut`, `&mut self` receiver): switch the
// `*a.index(i)` it projects from (field / built-in element of it) to `*a.index_mut(i)`.
// False when there is none or the base is not mutable (the caller reports E0104).
bool Checker::mutable_index(Expr& place) {
    if ((place.kind == Expr::Member || place.kind == Expr::Index) && !place.args.empty() &&
        place.args[0] && !place.args[0]->type.reference()) {
        if (!mutable_index(*place.args[0])) {
            return false;
        }
        place.mutable_place = place.args[0]->mutable_place;
        return true;
    }
    const auto found = index_places.find(&place);
    if (found == index_places.end() || place.mutable_place || place.args.empty()) {
        return false;
    }
    Function* write = found->second;
    Expr& call = *place.args[0];
    const bool is_deref = call.text == "deref";
    if (!write) {
        auto base = call.args.empty() ? Type{} : call.args[0]->type;
        while (base.reference()) {
            base = *base.element;
        }
        s.fail("E0104",
               is_deref ? ("this dereference needs mutable access: " + display_type(base) +
                           " implements read-only deref without mutable deref")
                        : ("this `a[i]` needs mutable access: " + display_type(base) +
                           " implements ops::Index but not ops::IndexMut (spec 11 Operators)"),
               place.span);
    }
    if (call.args.empty() || call.args[0]->kind != Expr::Borrow || call.args[0]->args.empty()) {
        return false;
    }
    Expr& borrow = *call.args[0];
    Expr& base = *borrow.args[0];
    if (!base.mutable_place && !mutable_index(base)) {
        return false;
    }
    if (!base.mutable_place) {
        return false;
    }
    borrow.text = "&mut";
    borrow.type = Type::compose(Type::MutableReference, *borrow.type.element);
    call.text = is_deref ? "deref_mut" : "index_mut";
    call.operands_first = true;
    call.link_name = write->link_name;
    // HX1.4 (L324): conformance (E0413) gives index_mut exactly the owner's generics, so a
    // count unlike index's is a checker bug: raise it instead of linking the generic body.
    if (call.instance_call && write->generics.size() != call.instance_call->args.size()) {
        throw std::logic_error("internal error: index_mut type parameters differ from index");
    }
    if (call.instance_call) {
        // A generic owner (`ArrayList<T>`): index_mut binds the same owner args as index.
        auto instance = std::make_shared<InstanceCall>(*call.instance_call);
        instance->generic = write;
        bool concrete = true;
        for (const auto& argument : instance->args) {
            concrete = concrete && !NeedsSubstitution(argument);
        }
        if (concrete) {
            call.link_name = instance_link_name(write->link_name, instance->args);
        }
        call.instance_call = std::move(instance);
        {
            const EffectCaptureScope fx_scope(program);
            if (auto effect = fx_scope.Recorder()) {
                effect->FunctionArgs(SummaryEffect::kWriteInstance, *write, call.instance_call->args, concrete);
            }
        }
    }
    call.bound_interface = write->bound_interface;
    call.bound_arguments = write->bound_arguments;
    call.borrow_source = write->borrow_source;
    call.borrow_field = write->borrow_field;
    call.borrow_carried = write->borrow_carried;
    call.borrow_sources_more = write->borrow_sources_more;
    call.type = Type::compose(Type::MutableReference, *call.type.element);
    operator_methods[&call] = write;
    place.mutable_place = true;
    links_.RefreshDerefNotes(&call);
    return true;
}
Function* Checker::lookup_deref_fn(const Type& base, LangItem role, std::string_view method, Span span,
                          bool fail_ambiguous) {
    const Interface* interface = program.lang_interface(role);
    if (!interface) {
        return nullptr;
    }
    std::vector<Function*> candidates;
    if (base.form == Type::Parameter) {
        if (SatisfiesInterface(program, base, interface)) {
            candidates.push_back(bound_method(base, std::string(method), span, nullptr, false));
        }
    } else {
        const auto key = ConformanceKey(program, base);
        for (auto it = program.conformance_methods.lower_bound({interface, key, "", ""});
             it != program.conformance_methods.end() && std::get<0>(it->first) == interface &&
             std::get<1>(it->first) == key;
             ++it) {
            if (std::get<3>(it->first) == method && it->second.first) {
                candidates.push_back(it->second.first);
            }
        }
    }
    if (candidates.size() > 1) {
        if (!fail_ambiguous) {
            return nullptr;
        }
        s.fail("E0416",
               "ambiguous " + interface->name + " conformance on " + display_type(base), span);
    }
    return candidates.empty() ? nullptr : candidates[0];
}

bool Checker::try_raw_pointer_deref_step(E& expr, Span span, const std::string& context) {
    while (expr->type.reference() && expr->type.element && expr->type.element->pointer()) {
        dereference_one(expr);
    }
    if (!expr->type.pointer() || !expr->type.element) {
        return false;
    }
    if (expr->type.element->form == Type::Named && expr->type.element->name == "void") {
        return false;
    }
    if (unsafe_depth == 0) {
        diagnostic_rules::require_unsafe(
            s,
            "dereferencing a raw pointer for " + context +
                " requires an `unsafe { }` block (the pointer must be valid, aligned and "
                "point to a live value)",
            span);
    }
    if (const auto opaque = program.structures->find(expr->type.element->name);
        expr->type.element->form == Type::Named && opaque != program.structures->end() &&
        opaque->second->c_opaque) {
        s.fail("E0607",
               "dereferencing needs a sized pointee; c opaque type '" + opaque->second->name +
                   "' has no size or value",
               span);
    }
    auto deref = make_expr();
    deref->kind = Expr::Dereference;
    deref->span = expr->span;
    deref->type = *expr->type.element;
    deref->is_place = true;
    deref->mutable_place = (expr->type.form == Type::Pointer);
    deref->args.push_back(std::move(expr));
    expr = std::move(deref);
    return true;
}

bool Checker::try_deref_step(E& receiver_expr, Span span) {
    Type base = receiver_expr->type;
    while (base.reference() || base.form == Type::Owner) {
        base = *base.element;
    }
    Function* read = lookup_deref_fn(base, LangItem::Deref, "deref", span);
    if (!read) {
        return false;
    }
    Function* write = lookup_deref_fn(base, LangItem::DerefMut, "deref_mut", span);
    auto call = make_expr();
    call->kind = Expr::MethodCall;
    call->text = "deref";
    call->span = receiver_expr->span;
    call->args.push_back(std::move(receiver_expr));
    operator_methods[call.get()] = read;
    links_.RecordSyntheticCall(call.get());
    expression(call);
    if (!call->type.reference() || !call->type.element) {
        s.fail("E0102", "deref method must return a reference", span);
    }
    if (write) {
        std::optional<Type> write_result;
        if (write->generics.empty()) {
            write_result = write->result;
        } else {
            write_result = method_hint(write, base);
        }
        const bool mismatched_generics =
            call->instance_call && write->generics.size() != call->instance_call->args.size();
        if (mismatched_generics ||
            (base.form != Type::Parameter &&
             (!write_result || write_result->form != Type::MutableReference ||
              !write_result->element || *write_result->element != *call->type.element))) {
            s.fail("E0102",
                   display_type(base) +
                       ": the ops::DerefMut Target must match ops::Deref Target",
                   span);
        }
    }
    const Expr* call_ptr = call.get();
    auto deref = make_expr();
    deref->kind = Expr::Dereference;
    deref->span = call->span;
    deref->type = *call->type.element;
    deref->is_place = true;
    deref->mutable_place = false;
    deref->args.push_back(std::move(call));
    index_places[deref.get()] = write;
    links_.RecordDeref(*deref, call_ptr, base);
    receiver_expr = std::move(deref);
    return true;
}

// Whether `place` projects from a `*a.index_mut(i)` (c7 slice 4): the write evaluates its
// right side first (Stmt::value_first).
bool Checker::through_index_mut(const Expr* place) {
    while (place && !place->args.empty()) {
        if (place->kind == Expr::Dereference && place->args[0]->kind == Expr::Call &&
            place->args[0]->operands_first) {
            return true;
        }
        if (place->kind != Expr::Member && place->kind != Expr::Index &&
            place->kind != Expr::Dereference) {
            return false;
        }
        place = place->args[0].get();
    }
    return false;
}
// RF2.d.3 (F-037, D1070): a call to a generic fn whose result is a bare type parameter
// (`memory::replace<T>(..): T`) checks against the whole expected optional: `T` may be the
// optional itself (`replace(&mut s.item, null)` on a `Token?` field), so peeling `T?` to `T`
// first would bind `T` to the payload and clash with the arguments.
bool Checker::returns_bare_parameter(const E& e) {
    if (e->kind != Expr::Call || e->type_args || e->text.empty() || scopes.HasLocalRoot(e->text)) {
        return false;
    }
    const auto fn_it = functions.find(e->text);
    const auto* f = fn_it != functions.end() ? fn_it->second : nullptr;
    if (!f && e->text.find('.') != std::string::npos) {
        f = find_function(e->text, e->span);
    }
    if (!f || f->generics.empty() || f->result.form != Type::Parameter ||
        !parameter_index(*f, f->result)) {
        return false;
    }
    // Only when an argument already says `T` is an optional (`&mut s.item` with an optional
    // field); `replace(&mut map_value, move v)` with expected `V?` still wraps the `V`.
    for (size_t i = 0; i < f->parameters.size() && i < e->args.size(); ++i) {
        const auto& p = f->parameters[i].type;
        const bool direct = p.form == Type::Parameter && p.name == f->result.name;
        const bool through = p.reference() && p.element && p.element->form == Type::Parameter &&
                             p.element->name == f->result.name;
        if (!direct && !through) {
            continue;
        }
        auto argument = hint(e->args[i]);
        if (argument && through && argument->reference() && argument->element) {
            argument = *argument->element;
        } else if (through) {
            argument.reset();
        }
        if (argument) {
            return argument->form == Type::Optional;
        }
    }
    return false;
}
std::optional<Type> Checker::deref_step_hint(Type cur, Span span) {
    while (cur.reference() || cur.form == Type::Owner) {
        if (!cur.element) {
            return {};
        }
        cur = *cur.element;
    }
    Function* read = lookup_deref_fn(cur, LangItem::Deref, "deref", span, false);
    if (!read) {
        return {};
    }
    auto res = method_hint(read, cur);
    if (!res || !res->reference() || !res->element) {
        return {};
    }
    return *res->element;
}
std::optional<Type> Checker::method_call_hint(Type cur, const std::string& method,
                                     const TypeArguments* type_args, Span span) {
    for (size_t step = 0;; ++step) {
        if (cur.pointer() && pointer_method_info(method)) {
            return pointer_method_type(cur, method, type_args);
        }
        if (auto builtin = array_method(cur, method)) {
            return builtin;
        }
        if (auto atomic = atomic_method_type(cur, method, span)) {
            return atomic;
        }
        if (IsIntegerReceiver(cur)) {
            if (const auto* bits = FindIntegerMethod(method)) {
                return bits->ResultType(cur);
            }
        }
        if (const auto* math = FindFloatMethod(cur, method)) {
            return float_method_type(cur, *math);
        }
        if (const auto* lanes = FindSimdMethod(cur, method)) {
            return lanes->ResultType(cur);
        }
        if (method == "eq") {
            Type base = cur;
            while (base.reference() && base.element) {
                base = *base.element;
            }
            if (BackedEnumeration(program, base) && !enum_method(base, "eq", span) &&
                !impl_method(base, "eq", span, true)) {
                return Type{"bool"};
            }
        }
        const Field* callee = nullptr;
        if (auto f = method_or_field(cur, method, span, &callee, false)) {
            return method_hint(f, cur, type_args);
        }
        if (callee) {
            return *callee->type.element; // D-CI3-2: a call through a fn-pointer field
        }
        if (step >= max_deref_steps) {
            break;
        }
        auto next = deref_step_hint(cur, span);
        if (!next) {
            break;
        }
        cur = *next;
    }
    return {};
}
std::optional<Type> Checker::member_field_hint(Type cur, const std::string& name, Span span) {
    for (size_t step = 0;; ++step) {
        while (cur.reference() || cur.form == Type::Owner) {
            cur = *cur.element;
        }
        // A generic call's hint keeps its unsubstituted result (`&T`): the field is
        // known only once the call is checked, so no hint here.
        if (cur.form == Type::Parameter) {
            return {};
        }
        if (const auto [member, _] = field(cur, name, span, false); member) {
            return member->type;
        }
        if (step >= max_deref_steps) {
            break;
        }
        auto next = deref_step_hint(cur, span);
        if (!next) {
            break;
        }
        cur = *next;
    }
    return {};
}
std::optional<Type> Checker::hint(const E& e) {
    const size_t idx = infer_hint ? 1 : 0;
    if (const auto hit = hint_cache[idx].find(e.get()); hit != hint_cache[idx].end()) {
        return hit->second;
    }
    auto out = hint_uncached(e);
    hint_cache[idx].insert_or_assign(e.get(), out);
    return out;
}
std::optional<Type> Checker::hint_uncached(const E& e) {
    const DeprecatedSuppressGuard dep_guard(true);
    validate_qualification(e);
    if (e->kind == Expr::Try) {
        if (e->args[0]->kind == Expr::New) {
            return hint(e->args[0]); // `try new T {..}`: the owner (RF1.l)
        }
        auto inner = hint(e->args[0]);
        return inner && inner->form == Type::Result ? std::optional<Type>{*inner->element}
                                                    : std::optional<Type>{};
    }
    if (e->kind == Expr::Initializer && e->text == "$tuple") {
        return {};
    }
    if ((e->kind == Expr::Name || e->kind == Expr::Initializer || e->kind == Expr::Variant) &&
        !e->text.starts_with('.')) {
        const auto dot = e->text.find_last_of('.');
        Module* owner = nullptr;
        const bool bare_generic =
            dot != std::string::npos && dot != 0 && !(e->type_args && e->type_args_on_type) &&
            FindTemplate(program, unit, e->text.substr(0, dot), &owner).second;
        if (bare_generic) {
            return {}; // the instance comes from the expected type
        }
        if (e->kind == Expr::Name && dot != std::string::npos &&
            c_enum_member(e->text, {}).first) {
            return ResolveType(program, unit, Type{e->text.substr(0, dot)}, e->span);
        }
        if (auto variant = variant_named(e->text, e->span, {}, e.get())) {
            return variant->first->type;
        }
    }
    if (e->kind == Expr::New) {
        // HX1.4: `new fn [..]` has no written type to read; its owner forms when checked.
        if (e->args[0]->kind == Expr::Name && e->args[0]->text.starts_with("$closure")) {
            return std::nullopt;
        }
        auto value = literal_type(*e->args[0], {});
        return Type::compose(Type::Owner, std::move(value));
    }
    if (e->kind == Expr::PlaceValue || e->kind == Expr::Temporary) {
        return e->type;
    }
    if (e->kind == Expr::Move) {
        return hint(e->args[0]);
    }
    if (e->kind == Expr::Borrow || e->kind == Expr::Dereference) {
        auto inner = hint(e->args[0]);
        if (!inner) {
            return {};
        }
        if (e->kind == Expr::Borrow) {
            return Type::compose(
                e->text == "&mut" ? Type::MutableReference : Type::SharedReference, *inner);
        }
        return inner->reference() || inner->pointer() || inner->form == Type::Owner
                   ? std::optional<Type>{*inner->element}
                   : std::optional<Type>{};
    }
    if (e->kind == Expr::Boolean) {
        return Type{"bool"};
    }
    if (const auto selected = vendor_row(*e)) {
        return vendor_type(selected->owner, selected->row.result, e->span);
    }
    if (const auto* row = fast_math_role(*e)) {
        Type t = fast_math_type(e); // H7.8 `fast::sin(v).reduce_add()`
        if (row->name == "sin_cos") {
            return program.navigating ? Type::tuple({t, t})
                                      : MakeTuple(program, &unit, {t, t}, e->span);
        }
        return t;
    }
    if (char_from_u32(*e)) {
        return Type::compose(Type::Optional, Type{"char"});
    }
    if (auto found = int_static(*e)) {
        return found->first;
    }
    if (auto found = simd_static(*e)) {
        return found->first;
    }
    if (auto converted = distinct_conversion_type(*e)) {
        return converted;
    }
    if (e->kind == Expr::Call) {
        // H2.3a: layout queries are usize, so `size_of<S>() == 24` types the literal.
        if (const auto query = memory_intrinsic_name(e->text);
            query && (*query == "size_of" || *query == "align_of" || *query == "offset_of")) {
            return Type{"usize"};
        } else if (query && *query == "type_name") {
            return StringViewType(program, s, e->span);
        } else if (query && *query == "type_id") {
            return LangItemType(program, LangItem::TypeId, s, e->span);
        } else if (query && *query == "black_box") {
            if (e->type_args && e->type_args->size() == 1 && !(*e->type_args)[0].value) {
                return ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
            }
            if (!e->args.empty()) {
                return hint(e->args[0]);
            }
        }
    }
    if (retype_primitive(*e)) {
        return StringViewType(program, s, e->span);
    }
    if (e->kind == Expr::Integer && e->literal == Expr::Literal::Text) {
        return StringViewType(program, s, e->span);
    }
    if (e->kind == Expr::Integer && e->literal == Expr::Literal::Bytes) {
        return embed_bytes_type();
    }
    if (e->kind == Expr::Integer && e->literal == Expr::Literal::DirEntries) {
        return embed_dir_type(program, unit, e->span);
    }
    if (e->kind == Expr::Integer && e->literal == Expr::Literal::CText) {
        return LangItemType(program, LangItem::CStr, s, e->span);
    }
    if (e->kind == Expr::Integer && e->literal == Expr::Literal::WText) {
        return LangItemType(program, LangItem::WStr, s, e->span);
    }
    if (e->kind == Expr::Integer && e->literal != Expr::Literal::Number) {
        return Type{e->literal == Expr::Literal::Char ? "char" : "u8"};
    }
    if (e->kind == Expr::Name) {
        if (e->dyn_slot == Expr::fn_pointer_slot) {
            return e->type;
        }
        // D747: a capturing literal's type is its env ref struct, made when it is checked.
        if (capturing_closure(e->text, e->span)) {
            return std::nullopt;
        }
        if (associated_constant(*e, false)) {
            return e->type;
        }
        if (auto* named = named_function_value(e->text, e->span)) {
            refuse_builtin_reference(*named, e->span);
            if (ClosureNeedsInference(*named) || !named->generics.empty()) {
                return std::nullopt; // D-C369: typed where it is checked
            }
            return function_pointer_of(*named, e->span);
        }
        if (qualified_value_end(e->text) != std::string::npos) {
            return std::nullopt; // `m::C.x`: typed where it is checked (Name case)
        }
        if (!scopes.HasLocalRoot(e->text) && !e->type_args) {
            if (const GenericParam* p = ConstParameter(program, e->text)) {
                return *p->const_type;
            }
        }
        if (e->text.find('.') != std::string::npos && scopes.HasLocalRoot(e->text)) {
            auto dot = e->text.find('.');
            auto root_expr = make_expr();
            root_expr->kind = Expr::Name;
            root_expr->text = e->text.substr(0, dot);
            root_expr->span = e->span;
            auto base = hint_uncached(root_expr);
            auto begin = dot + 1;
            while (base) {
                dot = e->text.find('.', begin);
                const auto member_name = e->text.substr(begin, dot - begin);
                base = member_field_hint(*base, member_name, e->span);
                if (!base || dot == std::string::npos) {
                    return base;
                }
                begin = dot + 1;
            }
            return {};
        }
        return lookup(e->text, e->span).type;
    }
    if (e->kind == Expr::Call &&
        (e->text.empty() || (e->text.find('.') == std::string::npos && scopes.HasLocalRoot(e->text)))) {
        // R4d d2: a call through a fn pointer has the pointer's result type.
        std::optional<Type> callee;
        if (e->text.empty()) {
            callee = hint(e->args[0]);
        } else {
            callee = lookup(e->text, e->span).type;
        }
        return callee && callee->fn_pointer() ? std::optional<Type>{*callee->element}
                                              : std::optional<Type>{};
    }
    if (e->kind == Expr::Call) {
        auto dot = e->text.find_last_of('.');
        if (dot != std::string::npos && scopes.HasLocalRoot(e->text)) {
            auto object = make_expr();
            object->kind = Expr::Name;
            object->text = e->text.substr(0, dot);
            object->span = e->span;
            auto type = hint_uncached(object);
            const auto method = e->text.substr(dot + 1);
            if (type) {
                return method_call_hint(*type, method, e->type_args.get(), e->span);
            }
            return {};
        }
        if (static_eq_candidate(e)) {
            const Type d = ResolveType(program, unit,
                                        Type{e->text.substr(0, e->text.size() - 3)}, e->span);
            if (BackedEnumeration(program, d) && !enum_method(d, "eq", e->span) &&
                !impl_method(d, "eq", e->span, true)) {
                return Type{"bool"};
            }
        }
        auto f = find_function(e->text, e->span);
        if (f && f->async_function && !f->generics.empty()) {
            // R9 s5: a generic async fn's call is its operation's instance, known only once
            // the checked call binds the parameters.
            return std::nullopt;
        }
        // A generic result binds only at the checked call. Shape hints (`T?` vs a payload)
        // keep the unsubstituted result, but while inferring an outer generic call or when the
        // callee takes explicit `f<..>` arguments we substitute them here.
        if (f && !f->generics.empty() && NeedsSubstitution(f->result)) {
            size_t explicit_generics = 0;
            for (const auto& gp : f->generics) {
                if (!gp.name.starts_with("$Fn")) {
                    ++explicit_generics;
                }
            }
            if (e->type_args &&
                (e->type_args->size() == explicit_generics ||
                 e->type_args->size() == f->generics.size()) &&
                !e->type_args_on_type && f->owner_generics == 0) {
                const bool bind_all = e->type_args->size() == f->generics.size();
                Bindings explicit_bound(f->generics.size());
                bool all = true;
                size_t arg_i = 0;
                for (size_t i = 0; i < explicit_bound.size() && arg_i < e->type_args->size();
                     ++i) {
                    if (!bind_all && f->generics[i].name.starts_with("$Fn")) {
                        continue;
                    }
                    const auto& w = (*e->type_args)[arg_i++];
                    if (w.value) {
                        all = false;
                        break;
                    }
                    explicit_bound[i] = ResolveLocalType(program, unit, scopes, w.type, w.span);
                }
                if (all) {
                    return substitute(*f, f->result, explicit_bound);
                }
            }
            if (!infer_hint) {
                if (f->result.form != Type::Parameter) {
                    return f->result;
                }
                // R8 carry: a bare-parameter result named by an explicit argument
                // (`transmute<const u16*>(x)`) is that type, so a pointer / builtin method
                // on the call result dispatches like one on a local.
                const auto index = parameter_index(*f, f->result);
                if (index && e->type_args && !e->type_args_on_type && f->owner_generics == 0 &&
                    *index < e->type_args->size() && !projection_parts(f->result)) {
                    const auto& w = (*e->type_args)[*index];
                    if (!w.value) {
                        return ResolveLocalType(program, unit, scopes, w.type, w.span);
                    }
                }
            }
        } else if (f) {
            // R9 step 4: an async fn call is its operation (`block_on(run())`).
            return f->async_function ? EnsureAsyncOperation(program, unit, s, *f) : f->result;
        }
    }
    if (e->kind == Expr::MethodCall) {
        auto type = hint(e->args[0]);
        if (type) {
            return method_call_hint(*type, e->text, e->type_args.get(), e->span);
        }
        return {};
    }
    if (e->kind == Expr::Cast) {
        return ResolveLocalType(program, unit, scopes, e->cast_type, e->span);
    }
    if (e->kind == Expr::Initializer && !e->text.empty()) {
        // A generic literal's hint carries its args (`Holder<u8> { .. }` as a generic
        // call's argument); a bare template literal has no hint of its own.
        Module* owner = nullptr;
        if (!e->type_args && (FindTemplate(program, unit, e->text, &owner).first ||
                              FindGenericAlias(program, unit, e->text, &owner))) {
            return {};
        }
        return literal_type(*e, std::nullopt);
    }
    if (e->kind == Expr::Member) {
        if (auto base = hint(e->args[0])) {
            return member_field_hint(*base, e->text, e->span);
        }
    }
    if (e->kind == Expr::Length) {
        return Type{"usize"};
    }
    if (e->kind == Expr::RawAddress) {
        auto place = hint(e->args[0]);
        return place ? std::optional<Type>{Type::compose(
                           e->text == "&raw mut" ? Type::Pointer : Type::ConstPointer, *place)}
                     : std::nullopt;
    }
    if (e->kind == Expr::Subslice || e->kind == Expr::PointerMethod) {
        return e->type;
    }
    if (e->kind == Expr::Index) {
        const auto written = hint(e->args[0]);
        auto base = written;
        while (base && (base->reference() || base->form == Type::Owner)) {
            base = *base->element;
        }
        if (e->range_index) { // L1: `xs[a..b]` is a view (`&mut` only from a `&mut` base)
            if (base && base->string_view()) {
                return *base; // slice 4: text slices are text
            }
            return base && base->form == Type::Array
                       ? std::optional<Type>{Type::compose(
                             written->form == Type::MutableReference ? Type::MutableReference
                                                                     : Type::SharedReference,
                             Type::array(*base->element, Type::unsized))}
                       : std::nullopt;
        }
        if (base && base->form == Type::Named && user_operand(*base) &&
            !DistinctStructure(program, *base)) {
            // c7 slice 4: `a[i]` on a user type is its ops::Index Output.
            // A generic owner's index (`ArrayList<T>.index`) binds T from the receiver.
            if (Function* read = index_method(*base, LangItem::Index, "index", e->args[1])) {
                if (auto output = method_hint(read, *base); output && output->element) {
                    return *output->element;
                }
            }
            return {};
        }
        return base && (base->form == Type::Array || base->simd())
                   ? std::optional<Type>{*base->element}
                   : std::optional<Type>{};
    }
    if (e->kind == Expr::Unary) {
        if (e->text == "!") {
            return Type{"bool"};
        }
        auto operand = hint(e->args[0]);
        if (auto output = operator_hint(e->text, operand, std::nullopt, nullptr)) {
            return output;
        }
        return operand;
    }
    if (e->kind == Expr::Binary) {
        auto op = e->text;
        if (op == "??") {
            auto left = hint(e->args[0]);
            return left && left->form == Type::Optional ? std::optional<Type>{*left->element}
                                                        : hint(e->args[1]);
        }
        if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=" ||
            op == "&&" || op == "||") {
            return Type{"bool"};
        }
        auto a = hint(e->args[0]), b = hint(e->args[1]);
        if (auto output = operator_hint(op, a, b, &e->args[1])) {
            return output;
        }
        if (a && b && (widens(*a, *b) || widens(*b, *a))) {
            return widens(*a, *b) ? b : a; // D935: the operand the other widens into
        }
        if (b && b->simd() && !(a && a->simd())) {
            return b; // H7.7f: `s * v` is a Simd
        }
        return a ? a : b;
    }
    return {};
}
// c7 slice 5 (D738): the hint of an operator on a user type is its std::ops method's result
// (the conformance's Output, `v * 2.0` with `Mul<f32>.Output = W` -> W), not the left type.
// The same choice as operator_call (left type's conformances, right operand picks among
// several), without its diagnostics: no / several fits -> no hint. A scalar left with a
// user right (`k * v`) takes the statement method's result.
std::optional<Type> Checker::operator_hint(std::string_view op, std::optional<Type> left,
                                  std::optional<Type> right, const E* rhs) {
    const auto strip = [](std::optional<Type>& t) {
        while (t && t->reference()) {
            t = *t->element;
        }
    };
    strip(left);
    strip(right);
    const auto entry = operator_interface_method(op, rhs == nullptr, false);
    if (!entry || !left || DistinctStructure(program, *left)) {
        return {};
    }
    const auto [role, method] = *entry;
    const Interface* interface = program.lang_interface(role);
    if (rhs && right && user_operand(*right) && !DistinctStructure(program, *right) &&
        left->form == Type::Named && (left->numeric() || left->name == "bool")) {
        auto found = statement_operator_methods(*left, interface, method, *rhs, (*rhs)->span);
        return found.size() == 1 ? std::optional<Type>{found[0]->result} : std::nullopt;
    }
    if (!interface || !user_operand(*left)) {
        return {};
    }
    const auto key = ConformanceKey(program, *left);
    std::vector<Function*> candidates;
    for (auto it = program.conformance_methods.lower_bound({interface, key, "", ""});
         it != program.conformance_methods.end() && std::get<0>(it->first) == interface &&
         std::get<1>(it->first) == key;
         ++it) {
        if (std::get<3>(it->first) == method) {
            candidates.push_back(it->second.first);
        }
    }
    if (candidates.size() > 1 && rhs) {
        const bool floating = IsFloatingLiteral(*rhs);
        const bool integral = !floating && (*rhs)->kind == Expr::Integer &&
                              (*rhs)->literal == Expr::Literal::Number;
        std::erase_if(candidates, [&](Function* f) {
            const Type& param = f->parameters[1].type;
            const Type& want = param.reference() ? *param.element : param;
            return !(right      ? *right == want
                     : floating ? want.floating()
                     : integral ? want.integer()
                                : false);
        });
    }
    return candidates.size() == 1 ? std::optional<Type>{candidates[0]->result} : std::nullopt;
}
Wide Checker::fold(const std::string& op, Wide a, Wide b, Type t, Span span) {
    Wide v = 0, low = minimum(t), high = maximum(t);
    auto invalid = [&] {
        s.fail("E0501", "invalid constant arithmetic: '" + op + "' for " + t.name, span);
    };
    if (op == "+%" || op == "-%" || op == "*%") {
        // D49: modulo 2^bits, then reinterpreted as signed; never E0501. Unsigned 256-bit
        // host arithmetic wraps mod 2^256, which 2^bits divides, so the low bits are exact.
        using Bits = unsigned _BitInt(256);
        const Bits x = static_cast<Bits>(a), y = static_cast<Bits>(b);
        const Bits r = (op == "+%"   ? x + y
                        : op == "-%" ? x - y
                                     : x * y) &
                       ((Bits{1} << t.bits()) - 1);
        return t.signed_int() && r > static_cast<Bits>(high)
                   ? static_cast<Wide>(r) - (Wide{1} << t.bits())
                   : static_cast<Wide>(r);
    }
    if (op == "+") {
        v = a + b;
    } else if (op == "-") {
        v = a - b;
    } else if (op == "*") {
        // Bound magnitudes before multiplication (invalid() does not return): a product that
        // passes is within the type's range, so the 256-bit host Wide never overflows (D44).
        Wide aa = a < 0 ? -a : a, bb = b < 0 ? -b : b, limit = (a < 0) != (b < 0) ? -low : high;
        if (bb && aa > limit / bb) {
            invalid();
        }
        v = a * b;
    } else if (op == "/" || op == "%") {
        if (b == 0 || (a == low && b == -1 && t.signed_int())) {
            invalid();
        }
        v = op == "/" ? a / b : a % b;
    } else if (op == "<<" || op == ">>") {
        if (b < 0 || b >= t.bits()) {
            invalid();
        }
        Wide mask = (Wide{1} << t.bits()) - 1;
        if (op == "<<") {
            v = ((a & mask) << static_cast<int>(b)) & mask;
            if (t.signed_int() && v > high) {
                v -= Wide{1} << t.bits();
            }
        } else {
            v = a >> static_cast<int>(b);
        }
    } else if (op == "&") {
        v = a & b;
    } else if (op == "|") {
        v = a | b;
    } else if (op == "^") {
        v = a ^ b;
    } else if (op == "==") {
        return a == b;
    } else if (op == "!=") {
        return a != b;
    } else if (op == "<") {
        return a < b;
    } else if (op == "<=") {
        return a <= b;
    } else if (op == ">") {
        return a > b;
    } else if (op == ">=") {
        return a >= b;
    } else if (op == "&&") {
        return a && b;
    } else if (op == "||") {
        return a || b;
    }
    if (v < low || v > high) {
        invalid();
    }
    return v;
}
bool Checker::text_operand(const Expr& e) {
    return (e.kind == Expr::Integer && e.literal == Expr::Literal::Text) ||
           (e.kind == Expr::Binary && e.interpolation);
}
// D601 / D607 (history.md#string-format Typing): `+` on text and `$"..."` fold to one static
// literal when every operand is constant text. Runtime text has no allocation-free value:
// `+` refuses it for good (D601); interpolation waits for R5 handlers (D600, D562).
void Checker::concatenate_text(E& e) {
    const Type view = StringViewType(program, s, e->span);
    if (e->interpolation && !e->link_name.empty()) {
        s.fail("E0901",
               "interpolation alignment and format need a handler target such as "
               "`buf.try_write($\"...\")`",
               {e->field_indices[0], e->field_indices[1]});
    }
    for (auto& operand : e->args) {
        if (e->interpolation) {
            expression(operand);
        } else {
            expression(operand, view);
        }
        if (operand->kind == Expr::Integer && operand->literal == Expr::Literal::Text) {
            continue;
        }
        if (e->interpolation) {
            s.fail("E0901",
                   "runtime interpolation needs a handler target such as "
                   "`buf.try_write($\"...\")`; $\"...\" folds only when every hole is "
                   "constant text",
                   operand->span);
        }
        s.fail("E0102",
               "'+' joins only constant text; runtime text needs $\"{a}{b}\" into a "
               "target or String.append",
               operand->span);
    }
    // Grow the longer side in place: a long left chain folds in linear time, and a deep
    // `$"{...}"` nest moves its inner text up instead of copying it per level.
    auto& left = e->args[0]->text;
    auto& right = e->args[1]->text;
    std::string folded;
    if (left.size() >= right.size()) {
        left += right;
        folded = std::move(left);
    } else {
        right.insert(0, left);
        folded = std::move(right);
    }
    e->args.clear();
    e->kind = Expr::Integer;
    e->literal = Expr::Literal::Text;
    e->text = std::move(folded);
    e->interpolation = false;
    e->type = view;
}
// A syntactic copy of a receiver path (`buf`, `self.buf`, `*p`), else nullptr: the handler
// lowering names the receiver once per step, so only side-effect-free paths qualify.
E Checker::receiver_path(const Expr& e) const {
    if (e.kind != Expr::Name && e.kind != Expr::Member && e.kind != Expr::Dereference) {
        return nullptr;
    }
    auto copy = make_expr();
    copy->kind = e.kind;
    copy->text = e.text;
    copy->span = e.span;
    copy->parenthesized = e.parenthesized;
    copy->module_segments = e.module_segments;
    for (const auto& arg : e.args) {
        auto part = receiver_path(*arg);
        if (!part) {
            return nullptr;
        }
        copy->args.push_back(std::move(part));
    }
    return copy;
}
E Checker::handler_number(uint64_t value, Span span) const {
    auto e = make_expr();
    e->kind = Expr::Integer;
    e->text = std::to_string(value);
    e->span = span;
    return e;
}
E Checker::handler_cast(E value, const char* type) const {
    auto cast = make_expr();
    cast->kind = Expr::Cast;
    cast->span = value->span;
    cast->cast_type = Type{type};
    cast->args.push_back(std::move(value));
    return cast;
}
Checker::HoleFormat Checker::hole_format(const Expr& join) {
    HoleFormat out;
    if (join.link_name.empty()) {
        return out;
    }
    const Span span = {join.field_indices[0], join.field_indices[1]};
    std::string_view text = join.link_name;
    const auto colon = text.find(':');
    auto align = text.substr(0, colon);
    if (!align.empty()) {
        align.remove_prefix(1); // the ','
        while (!align.empty() && (align.front() == ' ' || align.front() == '\t')) {
            align.remove_prefix(1);
        }
        while (!align.empty() && (align.back() == ' ' || align.back() == '\t')) {
            align.remove_suffix(1);
        }
        bool negative = false;
        if (!align.empty() && (align.front() == '-' || align.front() == '+')) {
            negative = align.front() == '-';
            align.remove_prefix(1);
        }
        uint64_t magnitude = 0;
        const auto [end, error] =
            std::from_chars(align.data(), align.data() + align.size(), magnitude);
        if (align.empty() || error != std::errc{} || end != align.data() + align.size() ||
            magnitude > 999999999) {
            s.fail("E0125",
                   "interpolation alignment must be an integer literal within +-999999999",
                   span);
        }
        out.align =
            negative ? -static_cast<int64_t>(magnitude) : static_cast<int64_t>(magnitude);
    }
    if (colon == std::string_view::npos) {
        return out;
    }
    const auto format = text.substr(colon + 1);
    if (format.empty() || std::string_view("DXxBF").find(format[0]) == std::string_view::npos) {
        if (!format.empty() &&
            std::string_view("EeG").find(format[0]) != std::string_view::npos) {
            s.fail("E0901",
                   "float format specifiers `E e G` are not implemented yet; floats take "
                   "`F[n]` or no specifier",
                   span);
        }
        s.fail("E0125",
               "unknown format specifier; integers take `D`, `X`, `x` or `B`, floats `F`",
               span);
    }
    out.spec = format[0];
    const auto digits = format.substr(1);
    out.has_digits = !digits.empty();
    if (!digits.empty()) {
        const auto [end, error] =
            std::from_chars(digits.data(), digits.data() + digits.size(), out.digits);
        if (error != std::errc{} || end != digits.data() + digits.size() ||
            out.digits > 999999999) {
            s.fail("E0125", "format precision must be a decimal number from 0 to 999999999",
                   span);
        }
    }
    return out;
}
// R5.9a (history.md#string-format Handlers, D608 / D610 / D842): `buf.try_write($"a{x,4:X}b")`
// on a `std::fmt::Buffer` becomes `buf.fmt_finish(buf.fmt_begin(), buf.fmt_literal("a"),
// buf.fmt_unsigned(..), ..)`, a call whose `Slice<bool>` of steps all run left to right before
// the receiver borrow (operands_first): every hole runs once even after an overflow. SA.6 slice
// 2 (D-C295): std's `fmt::Handler` marker interface; null while std::fmt is not loaded (then no
// type is a handler).
const Interface* Checker::handler_marker() const {
    return program.lang_interface(LangItem::Handler);
}
const Interface* Checker::describe_interface() const {
    return program.lang_interface(LangItem::Describe);
}
bool Checker::interpolation_handler(E& e) {
    // `buf.try_write(..)` / `s.write(..)` on a local parses as a dotted Call (args = the
    // arguments); `self.buf.try_write(..)` / `(*p).write(..)` as a MethodCall (args[0] =
    // receiver); `String.format(..)` as a qualified Call on `std::string::String`.
    // The receiver probe runs on a copy; `e` is rewritten only once the target is confirmed,
    // so unrelated calls keep their original AST shape.
    if (e->type_args && !e->type_args->empty()) {
        return false;
    }
    const auto dot = e->text.find_last_of('.');
    const bool dotted = e->kind == Expr::Call;
    if (dot == std::string::npos && dotted) {
        return false;
    }
    const std::string_view method =
        dotted ? std::string_view(e->text).substr(dot + 1) : std::string_view(e->text);
    const bool is_try_write = method == "try_write";
    const bool is_write = method == "write";
    const bool is_format = dotted && method == "format";
    if (!is_try_write && !is_write && !is_format) {
        return false;
    }
    const auto is_std_string_name = [&](const std::string& type_name) {
        if (auto member = FindModuleMember(program, unit, type_name)) {
            return member->first->name == "std.string" && member->second == "String";
        }
        if (const auto* sym = FindImportedSymbol(unit, type_name)) {
            return sym->kind == Unit::ImportedSymbol::Structure && sym->name == "String" &&
                   program.units[sym->unit]->module.name == "std.string";
        }
        return unit.module.name == "std.string" && type_name == "String";
    };
    const auto dotted_receiver = [&] {
        auto receiver = make_expr();
        receiver->kind = Expr::Name;
        receiver->text = e->text.substr(0, dot);
        receiver->span = e->span;
        return receiver;
    };
    const Span span = e->span;
    std::string format_tmp;
    std::string format_type_prefix;
    E receiver;
    E chain;
    if (is_format) {
        if (e->args.size() != 1 || !text_operand(*e->args[0]) || scopes.HasLocalRoot(e->text)) {
            return false;
        }
        format_type_prefix = e->text.substr(0, dot);
        if (!is_std_string_name(format_type_prefix)) {
            return false;
        }
        format_tmp = "$fmt" + std::to_string(print_handlers++);
        receiver = make_expr();
        receiver->kind = Expr::Name;
        receiver->text = format_tmp;
        receiver->span = span;
        chain = std::move(e->args[0]);
    } else if (dotted) {
        if (e->args.size() != 1 || !text_operand(*e->args[0]) || !scopes.HasLocalRoot(e->text)) {
            return false;
        }
        E probe = dotted_receiver();
        expression(probe);
        const Type* target = &probe->type;
        while (target->reference() || target->form == Type::Owner) {
            target = target->element.get();
        }
        const auto* marker = handler_marker();
        if (target->form != Type::Named || !marker || !satisfies(*target, marker)) {
            return false;
        }
        if (is_write && !is_owned_string_type(*target)) {
            return false;
        }
        receiver = dotted_receiver();
        chain = std::move(e->args[0]);
    } else {
        if (e->args.size() != 2 || !text_operand(*e->args[1])) {
            return false;
        }
        E probe = receiver_path(*e->args[0]);
        if (!probe) {
            return false;
        }
        expression(probe);
        const Type* target = &probe->type;
        while (target->reference() || target->form == Type::Owner) {
            target = target->element.get();
        }
        const auto* marker = handler_marker();
        if (target->form != Type::Named || !marker || !satisfies(*target, marker)) {
            return false;
        }
        if (is_write && !is_owned_string_type(*target)) {
            return false;
        }
        receiver = std::move(e->args[0]);
        chain = std::move(e->args[1]);
    }
    // The left spine of the `+` chain, last piece first: each join's right operand with
    // the join's `,alignment:format`, then the leading text segment.
    std::vector<std::pair<E, HoleFormat>> pieces;
    E* node = &chain;
    while ((*node)->kind == Expr::Binary && (*node)->interpolation) {
        pieces.emplace_back(std::move((*node)->args[1]), hole_format(**node));
        node = &(*node)->args[0];
    }
    pieces.emplace_back(std::move(*node), HoleFormat{});
    std::reverse(pieces.begin(), pieces.end());
    const auto step = [&](const char* step_method) {
        auto call = make_expr();
        call->kind = Expr::MethodCall;
        call->text = step_method;
        call->span = span;
        call->args.push_back(receiver_path(*receiver));
        return call;
    };
    auto finish = step("fmt_finish");
    finish->operands_first = true;
    finish->args.push_back(step("fmt_begin"));
    for (auto& [value, format] : pieces) {
        const bool literal = value->kind == Expr::Integer &&
                             value->literal == Expr::Literal::Text && format.align == 0 &&
                             format.spec == 0;
        if (literal) {
            if (!value->text.empty()) {
                auto call = step("fmt_literal");
                call->args.push_back(std::move(value));
                finish->args.push_back(std::move(call));
            }
            continue;
        }
        const Span at = value->span;
        expression(value);
        value->prechecked = true;
        const Type type = value->type;
        const auto align = [&](Expr& call) {
            auto number = handler_number(
                static_cast<uint64_t>(format.align < 0 ? -format.align : format.align), at);
            if (format.align < 0) {
                auto negate = make_expr();
                negate->kind = Expr::Unary;
                negate->text = "-";
                negate->span = at;
                negate->args.push_back(std::move(number));
                number = std::move(negate);
            }
            call.args.push_back(std::move(number));
        };
        if (type.form == Type::Named && type.integer()) {
            if (type.bits() > 64) {
                s.fail("E0901", "128-bit interpolation holes are not implemented yet", at);
            }
            if (format.spec == 'F') {
                s.fail("E0125",
                       "`F` formats float holes; integer holes take `D`, `X`, `x` or `B`", at);
            }
            const char spec = format.spec ? format.spec : 'D';
            // Signed: std prints `X` / `x` / `B` as the two's-complement bits of the
            // hole's own width (.NET), so the width travels along.
            const bool signed_hole = type.signed_int();
            auto call = step(signed_hole ? "fmt_signed" : "fmt_unsigned");
            call->args.push_back(handler_cast(std::move(value), signed_hole ? "i64" : "u64"));
            if (signed_hole) {
                call->args.push_back(handler_number(static_cast<uint64_t>(type.bits()), at));
            }
            align(*call);
            call->args.push_back(handler_number(static_cast<unsigned char>(spec), at));
            call->args.push_back(handler_number(format.digits, at));
            finish->args.push_back(std::move(call));
            continue;
        }
        // R5.9b (D1115 / D1116): `{v}` = shortest round trip, `{v:F3}` = fixed, `F` alone
        // = `F2` (.NET); f32 travels as its exact f64 with its width, for its own digits.
        if (type.form == Type::Named && type.floating()) {
            if (format.spec != 0 && format.spec != 'F') {
                s.fail("E0125",
                       "float holes take `F[n]` or no specifier; `D`, `X`, `x` and `B` "
                       "format integers",
                       at);
            }
            const bool single = type == Type{"f32"};
            auto call = step("fmt_float");
            call->args.push_back(single ? handler_cast(std::move(value), "f64")
                                        : std::move(value));
            call->args.push_back(handler_number(single ? 32 : 64, at));
            align(*call);
            call->args.push_back(handler_number(static_cast<unsigned char>(format.spec), at));
            call->args.push_back(handler_number(
                format.spec == 'F' && !format.has_digits ? 2 : format.digits, at));
            finish->args.push_back(std::move(call));
            continue;
        }
        // SA.7 (D-C304): a named type conforming to `fmt::Describe` (`String`, `io::Error`,
        // user error types) formats as its `description()` text; no name match. A type
        // parameter bounded by it (`T: fmt::Describe`) qualifies and lowers to the bound call.
        const bool nameable = type.form == Type::Named || type.form == Type::Parameter;
        const auto* describe = nameable ? describe_interface() : nullptr;
        const bool described = describe && satisfies(type, describe);
        const bool text = type.string_view() || described;
        if (format.spec != 0 && (text || type == Type{"bool"} || type.character())) {
            s.fail("E0125",
                   "format specifiers apply to integer and float holes only; bool, char "
                   "and text holes take an alignment alone",
                   at);
        }
        if (text) {
            if (described) {
                auto view = make_expr();
                view->kind = Expr::MethodCall;
                view->text = "description";
                view->span = at;
                view->args.push_back(std::move(value));
                value = std::move(view);
            }
            auto call = step("fmt_text");
            call->args.push_back(std::move(value));
            align(*call);
            finish->args.push_back(std::move(call));
            continue;
        }
        if (type == Type{"bool"} || type.character()) {
            auto call = step(type.character() ? "fmt_char" : "fmt_bool");
            call->args.push_back(std::move(value));
            align(*call);
            finish->args.push_back(std::move(call));
            continue;
        }
        if (value->kind == Expr::Name && value->text == "$e") {
            s.fail("E0107",
                   "main's error type cannot be printed: 'fails E' needs an integer, bool, "
                   "char, text or a type conforming to 'fmt::Describe'",
                   at);
        }
        s.fail("E0102",
               "this hole type cannot be formatted: holes take integers, floats, bool, "
               "char, StringView or a type conforming to 'fmt::Describe'",
               at);
    }
    // The steps travel as one `Slice<bool>` view of a caller temp array (the R5.8a pack
    // form; std spells no `params`, which tools/fmt-cx does not parse yet).
    auto literal = make_expr();
    literal->kind = Expr::ArrayLiteral;
    literal->span = span;
    for (size_t i = 1; i < finish->args.size(); ++i) {
        literal->args.push_back(std::move(finish->args[i]));
    }
    finish->args.resize(1);
    auto pack = make_expr();
    pack->kind = Expr::Borrow;
    pack->text = "&";
    pack->span = span;
    pack->params_pack = true;
    pack->args.push_back(std::move(literal));
    finish->args.push_back(std::move(pack));
    if (is_try_write) {
        e = std::move(finish);
        return true;
    }
    const auto make_builtin_assert = [&](bool holds, const std::string& link_msg) {
        auto cond = make_expr();
        cond->kind = Expr::Boolean;
        cond->text = holds ? "true" : "false";
        cond->span = span;
        cond->type = Type{"bool"};
        cond->constant = Wide{holds ? 1 : 0};
        cond->prechecked = true;
        auto check = make_expr();
        check->kind = Expr::PointerMethod;
        check->text = "assert";
        check->link_name = link_msg;
        check->span = span;
        check->type = Type{"void"};
        check->prechecked = true;
        check->args.push_back(std::move(cond));
        return check;
    };
    const auto wrap_panic_on_err = [&](E attempt, const char* oom_msg) {
        auto ok_arm = make_match_arm();
        ok_arm->span = span;
        ok_arm->variant = ".ok";
        ok_arm->positional = true;
        ok_arm->expr = make_builtin_assert(true, oom_msg);

        auto err_arm = make_match_arm();
        err_arm->span = span;
        err_arm->wildcard = true;
        err_arm->expr =
            make_builtin_assert(false, std::string("P0009: assertion failed: ") + oom_msg);

        auto checked = make_expr();
        checked->kind = Expr::Match;
        checked->span = span;
        checked->args.push_back(std::move(attempt));
        checked->arms.push_back(std::move(ok_arm));
        checked->arms.push_back(std::move(err_arm));
        return checked;
    };
    if (is_write) {
        e = wrap_panic_on_err(std::move(finish), "String.write: out of memory");
        return true;
    }
    // `String.format($"...")`: `{ var $fmtN = String.new(); <checked write>; move $fmtN }`
    // packaged in a single-arm wildcard match so value/expression contexts accept it uniformly.
    auto init = make_expr();
    init->kind = Expr::Call;
    init->text = format_type_prefix + ".new";
    init->module_segments = e->module_segments;
    init->span = span;
    auto binding = make_stmt();
    binding->kind = Stmt::Binding;
    binding->span = span;
    binding->name = format_tmp;
    binding->mutable_binding = true;
    binding->expr = std::move(init);
    auto write_stmt = make_stmt();
    write_stmt->kind = Stmt::Expression;
    write_stmt->span = span;
    write_stmt->expr = wrap_panic_on_err(std::move(finish), "String.format: out of memory");
    auto body = make_stmt();
    body->kind = Stmt::Block;
    body->span = span;
    body->statements.push_back(std::move(binding));
    body->statements.push_back(std::move(write_stmt));
    auto out_name = make_expr();
    out_name->kind = Expr::Name;
    out_name->text = format_tmp;
    out_name->span = span;
    auto moved = make_expr();
    moved->kind = Expr::Move;
    moved->text = "move";
    moved->span = span;
    moved->args.push_back(std::move(out_name));
    auto arm = make_match_arm();
    arm->span = span;
    arm->wildcard = true;
    arm->body = std::move(body);
    arm->expr = std::move(moved);
    auto outer = make_expr();
    outer->kind = Expr::Match;
    outer->span = span;
    outer->args.push_back(handler_number(0, span));
    outer->arms.push_back(std::move(arm));
    e = std::move(outer);
    return true;
}
// Only name the operand type once expression checking has resolved it. A missing
// enclosing failure contract is diagnosed before inspecting the operand.
void Checker::reject_try(diagnostic_rules::Rule rule, const Expr& attempt,
                             std::string message, std::string note,
                             const Expr* operand) {
    auto diagnostic = diagnostic_rules::error(s, rule, attempt.span, std::move(message),
                                              attempt.kind == Expr::New   ? "try-new"
                                              : attempt.text == "$return" ? "return"
                                                                          : "try",
                                              std::move(note));
    auto& origins = diagnostic.facts->origin;
    if (operand) {
        const auto& t = operand->type;
        origins.push_back(
            {"expression", s.locate(operand->span),
             t.form == Type::Result
                 ? "this expression fails with " + display_diagnostic_type(program, *t.error)
                 : "this expression has type " + display_diagnostic_type(program, t)});
    }
    if (current_function && current_function->body) {
        Span signature{current_function->span.start, current_function->body->span.start};
        if (signature.start < signature.end && signature.end <= s.text.size()) {
            origins.push_back({"contract", s.locate(signature),
                               result.form == Type::Result
                                   ? "the enclosing function returns " +
                                         display_diagnostic_type(program, result)
                                   : "this function has no failure contract"});
        }
    }
    s.fail(std::move(diagnostic));
}

}  // namespace crux
