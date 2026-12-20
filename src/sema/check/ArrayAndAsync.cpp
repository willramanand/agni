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
    if (e->m_Type.Pointer()) {
        pointer_operator(e->m_Span);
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
        BorrowRoot borrow(borrowed_root, e->m_Args[0].Get());
        expression(e->m_Args[0]);
    }
    allow_unsized = false;
    if (aborted()) {
        return;
    }
    if (viewed_text(e->m_Args[0]->m_Type)) {
        text_slice(e, access);
        return;
    }
    const Type operand = e->m_Args[0]->m_Type;
    array_place(e->m_Args[0]);
    if (aborted()) {
        return;
    }
    if (!operand.Reference()) {
        refuse_packed_borrow(*e->m_Args[0], "a view (`slice`)");
        if (aborted()) {
            return;
        }
        if (foreign_root(*e->m_Args[0]) >= 0) {
            // The view is a safe reference to C storage (spec 14): same rule as `&g`.
            fail_nonthrowing(s, "E0601",
                             "a safe view of C storage cannot be formed; take `&raw` / `&raw mut` in "
                             "an `unsafe { }` block",
                             e->m_Span);
            return;
        }
    }
    const Type base = e->m_Args[0]->m_Type;
    bool mutable_view = false;
    if (operand.Reference()) {
        mutable_view =
            operand.m_Form == Type::Form::MutableReference &&
            !(expected && expected->Slice() && expected->m_Form == Type::Form::SharedReference);
    } else {
        mutable_view = expected && expected->Slice() &&
                       expected->m_Form == Type::Form::MutableReference && e->m_Args[0]->m_MutablePlace;
    }
    if (access >= 0) {
        mutable_view = access == 1;
        const bool writable = operand.Reference() ? operand.m_Form == Type::Form::MutableReference
                                                  : e->m_Args[0]->m_MutablePlace;
        if (mutable_view && !writable && !mutable_index(*e->m_Args[0])) {
            if (aborted()) {
                return;
            }
            fail_nonthrowing(s, "E0104", "an exclusive view requires a mutable place", e->m_Span);
            return;
        }
        if (aborted()) {
            return;
        }
    }
    check_index_operand(e->m_Args[1]);
    if (aborted()) {
        return;
    }
    if (e->m_Args.size() > 2) {
        check_index_operand(e->m_Args[2]);
        if (aborted()) {
            return;
        }
    }
    if (base.m_Length != Type::k_Unsized) {
        const auto length = static_cast<Wide>(base.m_Length);
        const auto& start = e->m_Args[1]->m_Constant;
        const WideConstant end =
            e->m_Args.size() > 2 ? e->m_Args[2]->m_Constant : WideConstant{length};
        if ((start && *start > length) || (end && *end > length) ||
            (start && end && *start > *end)) {
            fail_nonthrowing(s, "E0501",
                             "constant slice range is out of bounds for " + base.m_Name, e->m_Span);
            return;
        }
    }
    e->m_Kind = Expr::Kind::Subslice;
    e->m_Type = Type::Compose(mutable_view ? Type::Form::MutableReference : Type::Form::SharedReference,
                            Type::Array(*base.m_Element, Type::k_Unsized));
}
bool Checker::viewed_text(const Type& type) {
    const Type* viewed = &type;
    while (viewed->Reference() || viewed->m_Form == Type::Form::Owner) {
        viewed = viewed->m_Element.get();
    }
    return viewed->StringView();
}
// L1 slice 4 (D632, D-C267): `s[a..b]` on a `StringView` is a `StringView` of bytes
// `a..b`. Checked as the byte view `s.bytes()[a..b]` (a Cast, as `bytes()` is) cast back to
// text; the Subslice's `text` "utf8" makes lowering also check that both ends fall on a
// scalar boundary (else P0006, like an out-of-range bound). Text views are read-only.
void Checker::text_slice(E& e, int access) {
    if (access == 1) {
        fail_nonthrowing(s, "E0104",
                         "a `StringView` is read-only; `&mut s[a..b]` has no text form",
                         e->m_Span);
        return;
    }
    dereference(e->m_Args[0]);
    if (aborted()) {
        return;
    }
    const Type text = e->m_Args[0]->m_Type;
    auto bytes = make_expr();
    bytes->m_Kind = Expr::Kind::Cast;
    bytes->m_Span = e->m_Args[0]->m_Span;
    bytes->m_Type = Type::Compose(Type::Form::SharedReference, Type::Array(Type{"u8"}, Type::k_Unsized));
    bytes->m_Args.push_back(std::move(e->m_Args[0]));
    e->m_Args[0] = std::move(bytes);
    dereference_one(e->m_Args[0]);
    if (aborted()) {
        return;
    }
    check_index_operand(e->m_Args[1]);
    if (aborted()) {
        return;
    }
    if (e->m_Args.size() > 2) {
        check_index_operand(e->m_Args[2]);
        if (aborted()) {
            return;
        }
    }
    e->m_Kind = Expr::Kind::Subslice;
    e->m_Text = "utf8";
    e->m_Type = Type::Compose(Type::Form::SharedReference, Type::Array(Type{"u8"}, Type::k_Unsized));
    auto back = make_expr();
    back->m_Kind = Expr::Kind::Cast;
    back->m_Span = e->m_Span;
    back->m_Type = text;
    back->m_Args.push_back(std::move(e));
    e = std::move(back);
}
// R5.8a (D615-D617, D-C208): a call to a `params` fn. One trailing argument
// already a view (`Slice<T>`, or `T` unbound) or written `&arr` / `&[..]` passes through;
// a bare `T[N]` is refused (a borrow is written, spec 4); otherwise every trailing argument
// becomes an element of a caller temp array (`&[a, b, ..]`, typed in the Borrow case).
void Checker::params_arguments(E& e, const Function& f) {
    const size_t last = f.m_Parameters.size() - 1;
    const Type& view = f.m_Parameters[last].m_Type;
    const Type& element = *view.m_Element->m_Element;
    if (e->m_Args.size() == f.m_Parameters.size()) {
        auto& arg = e->m_Args[last];
        if (arg->m_Kind == Expr::Kind::Borrow && !arg->m_ParamsPack) {
            if (arg->m_Args[0]->m_Kind == Expr::Kind::ArrayLiteral) {
                // HX1.4 (L422): the pack is a shared view; a written `&mut [..]` would
                // silently turn shared, so it is refused.
                if (arg->m_Text == "&mut") {
                    fail_nonthrowing(
                        s, "E0102",
                        "a `params` argument list is a shared view; note: write `&[..]`",
                        arg->m_Span);
                    return;
                }
                arg->m_ParamsPack = true; // `f(&[a, b])`: the written element form
                return;
            }
            const auto told = hint(arg->m_Args[0]);
            if (aborted()) {
                return;
            }
            if (told && told->m_Form == Type::Form::Array && told->m_Length != Type::k_Unsized) {
                return; // `f(&arr)` (pass-through wins over a slice element, D616)
            }
        }
        const auto told = hint(arg);
        if (aborted()) {
            return;
        }
        if (told) {
            if (told->Slice() && (!element.Slice() || *told == view)) {
                return; // `f(view)`
            }
            if (told->m_Form == Type::Form::Array && told->m_Length != Type::k_Unsized &&
                element.m_Form != Type::Form::Array && arg->m_Kind != Expr::Kind::ArrayLiteral) {
                std::string message = "a fixed array is not a `params` view; note: write `&";
                message += arg->m_Kind == Expr::Kind::Name ? arg->m_Text : std::string("arr");
                message += "` to pass it";
                fail_nonthrowing(s, "E0102", message, arg->m_Span);
                return;
            }
        }
    }
    auto literal = make_expr();
    literal->m_Kind = Expr::Kind::ArrayLiteral;
    literal->m_Span = last < e->m_Args.size()
                        ? Span{e->m_Args[last]->m_Span.m_Start, e->m_Args.back()->m_Span.m_End}
                        : e->m_Span;
    for (size_t i = last; i < e->m_Args.size(); ++i) {
        literal->m_Args.push_back(std::move(e->m_Args[i]));
    }
    e->m_Args.resize(last);
    auto pack = make_expr();
    pack->m_Kind = Expr::Kind::Borrow;
    pack->m_Text = "&";
    pack->m_Span = literal->m_Span;
    pack->m_ParamsPack = true;
    pack->m_Args.push_back(std::move(literal));
    e->m_Args.push_back(std::move(pack));
}
// R5.8a (D615, D617, D619): `&[a, b, ..]` of a `params` call. Each element is checked
// against the view's element type like an array literal element (literal typing, no extra
// conversions); with no expected element (a generic `T` still unbound) the first element
// types the rest. The array is a caller temporary that lives for the call; the result is
// always a `Slice<T>` view of it.
void Checker::params_pack(E& e, const std::optional<Type>& expected) {
    auto& literal = e->m_Args[0];
    std::optional<Type> element;
    if (expected && expected->Slice()) {
        element = *expected->m_Element->m_Element;
    }
    for (auto& item : literal->m_Args) {
        expression(item, element);
        if (aborted()) {
            return;
        }
        if (!element) {
            element = item->m_Type;
        }
    }
    if (!element) {
        fail_nonthrowing(
            s, "E0102",
            "cannot infer the element type of an empty `params` argument list; write the "
            "type argument explicitly",
            e->m_Span);
        return;
    }
    literal->m_Type = Type::Array(*element, literal->m_Args.size());
    auto temporary = make_expr();
    temporary->m_Kind = Expr::Kind::Temporary;
    temporary->m_Span = literal->m_Span;
    temporary->m_Type = literal->m_Type;
    temporary->m_Symbol = symbols_.FreshId(temporary->m_Span);
    if (aborted() || temporary->m_Symbol < 0) {
        return;
    }
    temporary->m_IsPlace = true;
    temporary->m_Args.push_back(std::move(literal));
    e->m_Args[0] = std::move(temporary);
    e->m_Text = "&";
    e->m_Type = Type::Compose(Type::Form::SharedReference, Type::Array(*element, Type::k_Unsized));
}
void Checker::array_place(E& e) {
    for (size_t deref_steps = 0;; ++deref_steps) {
        dereference(e);
        if (aborted()) {
            return;
        }
        // H7.3: `v[i]` reads / writes lane i of a Simd (spec SIMD rule 2).
        if (e->m_Type.m_Form == Type::Form::Array || e->m_Type.Simd()) {
            break;
        }
        if (deref_steps >= max_deref_steps || !try_deref_step(e, e->m_Span)) {
            if (aborted()) {
                return;
            }
            fail_nonthrowing(s, "E0102",
                             "type '" + display_type(e->m_Type) + "' is not an array or slice",
                             e->m_Span);
            return;
        }
        if (aborted()) {
            return;
        }
    }
    if (!e->m_IsPlace) {
        auto temporary = make_expr();
        temporary->m_Kind = Expr::Kind::Temporary;
        temporary->m_Span = e->m_Span;
        temporary->m_Type = e->m_Type;
        temporary->m_Symbol = symbols_.FreshId(temporary->m_Span);
        if (aborted() || temporary->m_Symbol < 0) {
            return;
        }
        temporary->m_IsPlace = true;
        temporary->m_Args.push_back(std::move(e));
        e = std::move(temporary);
    }
}
// R4b b3 (spec 8): the variant of error enum `outer` declared `wraps inner` (exact nominal
// type), else -1. One step only: a chain (`outer` wraps W, W wraps `inner`) is E0305.
int Checker::direct_wrap(const Enumeration* enumeration, const Type& inner) {
    if (!enumeration) {
        return -1;
    }
    for (size_t v = 0; v < enumeration->m_Variants.size(); ++v) {
        const auto& variant = enumeration->m_Variants[v];
        if (variant.m_Wraps && variant.m_Fields[0].m_Type == inner) {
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
    for (const auto& variant : enumeration->m_Variants) {
        const auto* middle = variant.m_Wraps ? wrapping_enum(variant.m_Fields[0].m_Type) : nullptr;
        for (const auto& step : middle ? middle->m_Variants : std::vector<Variant>{}) {
            if (step.m_Wraps && step.m_Fields[0].m_Type == inner) {
                fail_nonthrowing(s, "E0305",
                                 "wrapping is one step only: `" + display_type(outer) + "." +
                                     variant.m_Name + "` wraps " +
                                     display_type(variant.m_Fields[0].m_Type) + ", which wraps " +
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
    if (type.m_Form != Type::Form::Named) {
        return nullptr;
    }
    auto found = program.m_Enumerations->find(type.m_Name);
    return found == program.m_Enumerations->end() ? nullptr : found->second;
}
// `return r;` / `=> r` with `r: Result<T, E>` in a `fails Outer` fn whose `Outer` wraps E
// (D-C211: any such expression, not only calls) = `return ok(try r);` (void T: `try r;
// return ok();`), so the wrap is the one `try` lowers.
bool Checker::wrap_return(Stmt& st) {
    if (!st.m_Expr || result.m_Form != Type::Form::Result ||
        (st.m_Expr->m_Kind == Expr::Kind::Call && (st.m_Expr->m_Text == "ok" || st.m_Expr->m_Text == "err"))) {
        return false;
    }
    const auto given = hint(st.m_Expr);
    if (aborted() || !given || given->m_Form != Type::Form::Result || *given->m_Element != *result.m_Element ||
        *given->m_Error == *result.m_Error) {
        return false;
    }
    const int wrap = wrap_variant(*result.m_Error, *given->m_Error, st.m_Expr->m_Span);
    if (aborted() || wrap < 0) {
        return false;
    }
    const auto span = st.m_Expr->m_Span;
    auto attempt = make_expr();
    attempt->m_Kind = Expr::Kind::Try;
    attempt->m_Text = "$return";
    attempt->m_Span = span;
    attempt->m_Args.push_back(std::move(st.m_Expr));
    auto made = make_expr();
    made->m_Kind = Expr::Kind::Call;
    made->m_Text = "ok";
    made->m_Span = span;
    if (result.m_Element->m_Name != "void" || result.m_Element->m_Form != Type::Form::Named) {
        made->m_Args.push_back(std::move(attempt));
        st.m_Expr = std::move(made);
        return false;
    }
    auto first = MakeStmt();
    first->m_Kind = Stmt::Kind::Expression;
    first->m_Span = span;
    first->m_Expr = std::move(attempt);
    auto last = MakeStmt();
    last->m_Kind = Stmt::Kind::Return;
    last->m_Span = st.m_Span;
    last->m_Expr = std::move(made);
    st.m_Kind = Stmt::Kind::Block;
    st.m_Statements.push_back(std::move(first));
    st.m_Statements.push_back(std::move(last));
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
        (cast_site.returned && (callee->m_BorrowSource == argument ||
                                (callee->m_BorrowSourcesMore &&
                                 std::ranges::find(*callee->m_BorrowSourcesMore, argument) !=
                                     callee->m_BorrowSourcesMore->end())));
    cast_site = {e.Get(), &e, callee, returned};
    expression(e, type);
}
void Checker::check_move(Expr& move) {
    const auto& value = *move.m_Args[0];
    if (!value.m_Type.Copyable() && !value.m_IsPlace) {
        fail_nonthrowing(s, "E0106", "move requires an existing noncopyable place", move.m_Span);
        return;
    }
    move.m_Type = value.m_Type;
    move.m_Constant = value.m_Constant;
    move.m_FloatingConstant = value.m_FloatingConstant;
    record_partial_move(value);
}
// L-DX.2: only the value delivered to the caller moves. Check first, so a call named
// ok or err stays a call and a copyable projection of an owner stays a copy.
void Checker::move_return_value(E& e) {
    VisitReturnMoveTargets(e, [&](E& leaf) {
        if (aborted() || !leaf->m_IsPlace || leaf->m_Type.Copyable() || !ReturnMovePlace(*leaf)) {
            return;
        }
        auto move = make_expr();
        move->m_Kind = Expr::Kind::Move;
        move->m_Text = "move";
        move->m_Span = leaf->m_Span;
        move->m_Args.push_back(std::move(leaf));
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
    if (f.m_Result.ContainsBorrow()) {
        fail_nonthrowing(
            s, "E0901",
            "an `async fn` returning a borrow is not implemented yet; return an owned value",
            f.m_Span);
        return;
    }
    EnsureAsyncOperation(program, unit, s, f); // the transform lays out every async fn's frame, called or not
}
// L10.6b: resolve an Operation type (`async fn` frame, generic instance, or
// `std::task::Operation` impl) into its Output type, poll link_name, and optional InstanceCall.
void Checker::resolve_operation(const Type& op, Span expr_span, Span err_span, const char* construct,
                       Type& out_type, InternedString& out_link,
                       std::shared_ptr<const InstanceCall>& out_call) {
    if (op.m_Form == Type::Form::Named) {
        if (auto found = program.m_Structures->find(op.m_Name);
            found != program.m_Structures->end() && found->second->m_AsyncFn) {
            out_type = found->second->m_AsyncFn->m_Result;
            // R9 step 4: the poll the state machine calls (lowering await_binding).
            if (const auto* poll = found->second->m_AsyncFn->m_AsyncPoll) {
                out_link = poll->m_LinkName;
            }
            return;
        }
        if (auto found = program.m_Structures->find(op.m_Name);
            found != program.m_Structures->end() && found->second->m_InstanceOf &&
            found->second->m_InstanceOf->m_AsyncFn) {
            // R9 s5: an instance of a generic async fn's operation (`await run<B>(t)`):
            // its result with the instance's args bound, polled by the template's poll
            // instantiated with them (the instantiator lays that frame out per instance).
            const auto& instance = *found->second;
            const Function& async_fn = *instance.m_InstanceOf->m_AsyncFn;
            Bindings bound;
            for (const auto& argument : instance.m_InstanceArgs) {
                bound.emplace_back(argument);
            }
            Type made = substitute(async_fn, async_fn.m_Result, bound);
            if (aborted()) {
                return;
            }
            if (made.m_Form == Type::Form::Result && !program.m_Enumerations->contains(made.m_Name)) {
                made = ResolveResultShape(program, unit, made, expr_span);
                if (aborted()) {
                    return;
                }
            }
            out_type = std::move(made);
            if (const auto* poll = async_fn.m_AsyncPoll) {
                auto call = std::make_shared<InstanceCall>();
                call->m_Generic = poll;
                call->m_Args = instance.m_InstanceArgs;
                if (!TypeMentionsParameter(op)) {
                    out_link = InstanceLinkName(poll->m_LinkName, call->m_Args);
                }
                out_call = std::move(call);
                {
                    const EffectCaptureScope fx_scope(program);
                    if (auto effect = fx_scope.Recorder()) {
                        effect->FunctionArgs(SummaryEffect::AsyncPoll, *poll, out_call->m_Args, !TypeMentionsParameter(op));
                    }
                }
            }
            return;
        }
        if (const auto* operation = program.LangInterface(LangItem::Operation);
            operation && SatisfiesInterface(program, op, operation)) {
            if (auto leaf = program.m_Structures->find(op.m_Name);
                leaf != program.m_Structures->end()) {
                const auto& structure = *leaf->second;
                const auto* methods = structure.m_InterfaceMethods.get();
                out_link =
                    methods && methods->contains("poll")
                        ? methods->at("poll").first->m_LinkName
                        : "crux_fn_" + structure.m_ModuleName + '$' + structure.m_Name + ".poll";
                // RF2.d.6 (Rhift F-046): a concrete instance (`await GenOp<Tag> { .. }`)
                // polls its template's `poll` instantiated with the instance's args, like
                // a bound call on the instance (D479).
                // R9 s5 (Rhift F-046 rest): in a generic body (`await GenOp<B> { .. }`) the
                // args are parametric; each instance's clone substitutes them.
                const Function* poll = nullptr;
                const bool concrete = !TypeMentionsParameter(op);
                if (structure.m_InstanceOf) {
                    const std::string key = ConformanceKey(program, op);
                    if (auto met =
                            program.m_ConformanceMethods.find({operation, key, "", "poll"});
                        met != program.m_ConformanceMethods.end()) {
                        poll = met->second.first;
                    }
                    if (!poll) {
                        poll = find_method(op, "poll", expr_span);
                        if (aborted()) {
                            return;
                        }
                    }
                }
                if (poll && !poll->m_LinkName.empty() &&
                    poll->m_Generics.size() == structure.m_InstanceArgs.size()) {
                    auto call = std::make_shared<InstanceCall>();
                    call->m_Generic = poll;
                    call->m_Args = structure.m_InstanceArgs;
                    if (concrete) {
                        out_link = InstanceLinkName(poll->m_LinkName, call->m_Args);
                    }
                    out_call = std::move(call);
                    {
                        const EffectCaptureScope fx_scope(program);
                        if (auto effect = fx_scope.Recorder()) {
                            effect->FunctionArgs(SummaryEffect::OperationPoll, *poll, out_call->m_Args, concrete);
                        }
                    }
                } else if (structure.m_InstanceOf || !structure.m_Generics.empty()) {
                    fail_nonthrowing(
                        s, "E0901",
                        "awaiting an instance of a generic operation type is not "
                        "implemented yet; bind it in a non-generic leaf",
                        expr_span);
                    return;
                }
            }
            GenericParam bound;
            bound.m_Name = "O";
            bound.m_Interfaces.push_back({&unit, operation});
            Type parameter{"O"};
            parameter.m_Form = Type::Form::Parameter;
            out_type = project_associated(program, bound, op,
                                          projection_type(parameter, "Output", false));
            return;
        }
    }
    if (op.m_Form == Type::Form::Parameter) {
        if (const auto* operation = program.LangInterface(LangItem::Operation);
            operation && SatisfiesInterface(program, op, operation)) {
            GenericParam bound;
            bound.m_Name = "O";
            bound.m_Interfaces.push_back({&unit, operation});
            Type parameter{"O"};
            parameter.m_Form = Type::Form::Parameter;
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
    cond->m_Kind = Expr::Kind::Call;
    cond->m_Text = "$async_let";
    cond->m_Span = span;
    cond->m_Type = std::move(out_type);
    cond->m_LinkName = out_link;
    cond->m_InstanceCall = std::move(out_call);
    if (const auto* cx = program.LangStruct(LangItem::Context); cx && program.m_Structures) {
        std::string key = cx->m_Type.m_Name.Str();
        const auto tail = key.rfind(cx->m_Name);
        if (tail != std::string::npos) {
            key.replace(tail, cx->m_Name.size(), "CancelScope");
        } else {
            key = "CancelScope";
        }
        if (auto cs_it = program.m_Structures->find(key); cs_it != program.m_Structures->end()) {
            const Structure& cs_struct = *cs_it->second;
            const Function* fn_new = nullptr;
            const Function* fn_scope = nullptr;
            for (const auto& u : program.m_Units) {
                if (u->m_Module.m_Name != cs_struct.m_ModuleName) {
                    continue;
                }
                for (const auto& f : u->m_Module.m_Functions) {
                    if (f.m_Name == "CancelScope.new") {
                        fn_new = &f;
                    } else if (f.m_Name == "CancelScope.scope") {
                        fn_scope = &f;
                    }
                }
                break;
            }
            if (fn_new && fn_scope) {
                auto call_new = make_expr();
                call_new->m_Kind = Expr::Kind::Call;
                call_new->m_Span = span;
                call_new->m_Type = fn_new->m_Result;
                call_new->m_LinkName = fn_new->m_LinkName;
                cond->m_Args.push_back(std::move(call_new));

                auto call_scope = make_expr();
                call_scope->m_Kind = Expr::Kind::Call;
                call_scope->m_Span = span;
                call_scope->m_Type = fn_scope->m_Result;
                call_scope->m_LinkName = fn_scope->m_LinkName;
                cond->m_Args.push_back(std::move(call_scope));
            }
        }
    }
    return cond;
}
// `await op`: only in an `async fn` (E0920); `op` is an `async fn` call's operation or a
// value whose type implements std::task::Operation (E0921); the result is the operation's
// (`R fails E` stays a result: `try await`).
void Checker::await_expression(E& e) {
    if (!current_function || !current_function->m_AsyncFunction) {
        fail_nonthrowing(
            s, "E0920",
            "`await` is allowed only in an `async fn`; a sync caller runs the operation "
            "with an executor (`task::block_on(op)`)",
            e->m_Span);
        return;
    }
    const bool saved_allow_al = allow_async_let_await;
    struct AllowGuard {
        bool& flag;
        bool saved;
        ~AllowGuard() { flag = saved; }
    } allow_guard{allow_async_let_await, saved_allow_al};
    allow_async_let_await = e->m_Args[0] && e->m_Args[0]->m_Kind == Expr::Kind::Name;
    expression(e->m_Args[0]);
    allow_async_let_await = saved_allow_al;
    if (aborted()) {
        return;
    }
    const Type op = e->m_Args[0]->m_Type;
    resolve_operation(op, e->m_Span, e->m_Args[0]->m_Span, "await", e->m_Type, e->m_LinkName,
                      e->m_InstanceCall);
    if (aborted()) {
        return;
    }
    if (e->m_Args[0]->m_Kind == Expr::Kind::Name && async_let_polls.contains(e->m_Args[0]->m_Symbol)) {
        auto move = make_expr();
        move->m_Kind = Expr::Kind::Move;
        move->m_Text = "move";
        move->m_Span = e->m_Args[0]->m_Span;
        move->m_Args.push_back(std::move(e->m_Args[0]));
        check_move(*move);
        if (aborted()) {
            return;
        }
        e->m_Args[0] = std::move(move);
    }
}

}  // namespace Agni
