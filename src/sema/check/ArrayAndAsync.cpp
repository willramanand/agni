#include "sema/CheckerInternal.hpp"
#include "sema/check/CallDefaults.hpp"
#include "sema/inference/NumericPolicy.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Agni
{

void Checker::ArrayBase(E& e)
{
    m_AllowUnsized = true;
    Expression(e);
    m_AllowUnsized = false;
    if (Aborted())
    {
        return;
    }
    if (e->m_Type.Pointer())
    {
        PointerOperator(e->m_Span);
        return;
    }
    ArrayPlace(e);
}
// Spec 15 Raw memory rule 10: no pointer operators (`p + n`, `p[i]`); one spelling.
void Checker::PointerOperator(Span span)
{
    FailNonthrowing(m_S, "E0830",
                    "raw pointers have no operators; note: use `p.add(n)` (unsafe) to offset and "
                    "`*p` in `unsafe { }` to access",
                    span);
}
// `base.slice(start, end)`. A view operand keeps its mutability unless a Slice is expected
// (shared reborrow); an array place gives a Slice unless a SliceMut is expected and the place
// is mutable. Statically bad ranges on fixed arrays are E0501, others panic at run time.
// L1 (D632): `xs[a..b]` (args base, start [, end]; no end = the length). `access`: -1 =
// from the expected type, 0 = `&xs[..]` (shared), 1 = `&mut xs[..]` (exclusive).
void Checker::Subslice(E& e, const std::optional<Type>& expected, int access)
{
    m_AllowUnsized = true;
    {
        const BorrowRoot k_Borrow(m_BorrowedRoot, e->m_Args[0].Get());
        Expression(e->m_Args[0]);
    }
    m_AllowUnsized = false;
    if (Aborted())
    {
        return;
    }
    if (ViewedText(e->m_Args[0]->m_Type))
    {
        TextSlice(e, access);
        return;
    }
    const Type k_Operand = e->m_Args[0]->m_Type;
    ArrayPlace(e->m_Args[0]);
    if (Aborted())
    {
        return;
    }
    if (!k_Operand.Reference())
    {
        RefusePackedBorrow(*e->m_Args[0], "a view (`slice`)");
        if (Aborted())
        {
            return;
        }
        if (ForeignRoot(*e->m_Args[0]) >= 0)
        {
            // The view is a safe reference to C storage (spec 14): same rule as `&g`.
            FailNonthrowing(m_S, "E0601",
                            "a safe view of C storage cannot be formed; take `&raw` / `&raw mut` in "
                            "an `unsafe { }` block",
                            e->m_Span);
            return;
        }
    }
    const Type k_Base = e->m_Args[0]->m_Type;
    bool mutableView = false;
    if (k_Operand.Reference())
    {
        mutableView = k_Operand.m_Form == Type::Form::MutableReference &&
                      (!expected || !expected->Slice() || expected->m_Form != Type::Form::SharedReference);
    }
    else
    {
        mutableView = expected && expected->Slice() && expected->m_Form == Type::Form::MutableReference &&
                      e->m_Args[0]->m_MutablePlace;
    }
    if (access >= 0)
    {
        mutableView = access == 1;
        const bool k_Writable =
            k_Operand.Reference() ? k_Operand.m_Form == Type::Form::MutableReference : e->m_Args[0]->m_MutablePlace;
        if (mutableView && !k_Writable && !MutableIndex(*e->m_Args[0]))
        {
            if (Aborted())
            {
                return;
            }
            FailNonthrowing(m_S, "E0104", "an exclusive view requires a mutable place", e->m_Span);
            return;
        }
        if (Aborted())
        {
            return;
        }
    }
    CheckIndexOperand(e->m_Args[1]);
    if (Aborted())
    {
        return;
    }
    if (e->m_Args.size() > 2)
    {
        CheckIndexOperand(e->m_Args[2]);
        if (Aborted())
        {
            return;
        }
    }
    if (k_Base.m_Length != Type::k_Unsized)
    {
        const auto k_Length = static_cast<Wide>(k_Base.m_Length);
        const auto& start = e->m_Args[1]->m_Constant;
        const WideConstant k_End = e->m_Args.size() > 2 ? e->m_Args[2]->m_Constant : WideConstant{k_Length};
        if ((start && *start > k_Length) || (k_End && *k_End > k_Length) || (start && k_End && *start > *k_End))
        {
            FailNonthrowing(m_S, "E0501", "constant slice range is out of bounds for " + k_Base.m_Name, e->m_Span);
            return;
        }
    }
    e->m_Kind = Expr::Kind::Subslice;
    e->m_Type = Type::Compose(mutableView ? Type::Form::MutableReference : Type::Form::SharedReference,
                              Type::Array(*k_Base.m_Element, Type::k_Unsized));
}
auto Checker::ViewedText(const Type& type) -> bool
{
    const Type* viewed = &type;
    while (viewed->Reference() || viewed->m_Form == Type::Form::Owner)
    {
        viewed = viewed->m_Element.get();
    }
    return viewed->StringView();
}
// L1 slice 4 (D632, D-C267): `s[a..b]` on a `StringView` is a `StringView` of bytes
// `a..b`. Checked as the byte view `s.bytes()[a..b]` (a Cast, as `bytes()` is) cast back to
// text; the Subslice's `text` "utf8" makes lowering also check that both ends fall on a
// scalar boundary (else P0006, like an out-of-range bound). Text views are read-only.
void Checker::TextSlice(E& e, int access)
{
    if (access == 1)
    {
        FailNonthrowing(m_S, "E0104", "a `StringView` is read-only; `&mut s[a..b]` has no text form", e->m_Span);
        return;
    }
    Dereference(e->m_Args[0]);
    if (Aborted())
    {
        return;
    }
    const Type k_Text = e->m_Args[0]->m_Type;
    auto bytes = MakeExpr();
    bytes->m_Kind = Expr::Kind::Cast;
    bytes->m_Span = e->m_Args[0]->m_Span;
    bytes->m_Type = Type::Compose(Type::Form::SharedReference, Type::Array(Type{"u8"}, Type::k_Unsized));
    bytes->m_Args.push_back(std::move(e->m_Args[0]));
    e->m_Args[0] = std::move(bytes);
    DereferenceOne(e->m_Args[0]);
    if (Aborted())
    {
        return;
    }
    CheckIndexOperand(e->m_Args[1]);
    if (Aborted())
    {
        return;
    }
    if (e->m_Args.size() > 2)
    {
        CheckIndexOperand(e->m_Args[2]);
        if (Aborted())
        {
            return;
        }
    }
    e->m_Kind = Expr::Kind::Subslice;
    e->m_Text = "utf8";
    e->m_Type = Type::Compose(Type::Form::SharedReference, Type::Array(Type{"u8"}, Type::k_Unsized));
    auto back = MakeExpr();
    back->m_Kind = Expr::Kind::Cast;
    back->m_Span = e->m_Span;
    back->m_Type = k_Text;
    back->m_Args.push_back(std::move(e));
    e = std::move(back);
}
// R5.8a (D615-D617, D-C208): a call to a `params` fn. One trailing argument
// already a view (`Slice<T>`, or `T` unbound) or written `&arr` / `&[..]` passes through;
// a bare `T[N]` is refused (a borrow is written, spec 4); otherwise every trailing argument
// becomes an element of a caller temp array (`&[a, b, ..]`, typed in the Borrow case).
void Checker::ParamsArguments(E& e, const Function& f)
{
    const size_t k_Last = f.m_Parameters.size() - 1;
    const Type& view = f.m_Parameters[k_Last].m_Type;
    const Type& element = *view.m_Element->m_Element;
    if (e->m_Args.size() == f.m_Parameters.size())
    {
        auto& arg = e->m_Args[k_Last];
        if (arg->m_Kind == Expr::Kind::Borrow && !arg->m_ParamsPack)
        {
            if (arg->m_Args[0]->m_Kind == Expr::Kind::ArrayLiteral)
            {
                // HX1.4 (L422): the pack is a shared view; a written `&mut [..]` would
                // silently turn shared, so it is refused.
                if (arg->m_Text == "&mut")
                {
                    FailNonthrowing(m_S, "E0102", "a `params` argument list is a shared view; note: write `&[..]`",
                                    arg->m_Span);
                    return;
                }
                arg->m_ParamsPack = true; // `f(&[a, b])`: the written element form
                return;
            }
            const auto k_Told = Hint(arg->m_Args[0]);
            if (Aborted())
            {
                return;
            }
            if (k_Told && k_Told->m_Form == Type::Form::Array && k_Told->m_Length != Type::k_Unsized)
            {
                return; // `f(&arr)` (pass-through wins over a slice element, D616)
            }
        }
        const auto k_Told = Hint(arg);
        if (Aborted())
        {
            return;
        }
        if (k_Told)
        {
            if (k_Told->Slice() && (!element.Slice() || *k_Told == view))
            {
                return; // `f(view)`
            }
            if (k_Told->m_Form == Type::Form::Array && k_Told->m_Length != Type::k_Unsized &&
                element.m_Form != Type::Form::Array && arg->m_Kind != Expr::Kind::ArrayLiteral)
            {
                std::string message = "a fixed array is not a `params` view; note: write `&";
                message += arg->m_Kind == Expr::Kind::Name ? arg->m_Text : std::string("arr");
                message += "` to pass it";
                FailNonthrowing(m_S, "E0102", message, arg->m_Span);
                return;
            }
        }
    }
    auto literal = MakeExpr();
    literal->m_Kind = Expr::Kind::ArrayLiteral;
    literal->m_Span =
        k_Last < e->m_Args.size() ? Span{e->m_Args[k_Last]->m_Span.m_Start, e->m_Args.back()->m_Span.m_End} : e->m_Span;
    for (size_t i = k_Last; i < e->m_Args.size(); ++i)
    {
        literal->m_Args.push_back(std::move(e->m_Args[i]));
    }
    e->m_Args.resize(k_Last);
    auto pack = MakeExpr();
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
void Checker::ParamsPack(E& e, const std::optional<Type>& expected)
{
    auto& literal = e->m_Args[0];
    std::optional<Type> element;
    if (expected && expected->Slice())
    {
        element = *expected->m_Element->m_Element;
    }
    if (!element && m_Module.m_LanguageMode == LanguageMode::Beta2026 && !literal->m_Args.empty())
    {
        bool allNumeric = true;
        bool anyFloat = false;
        for (const auto& item : literal->m_Args)
        {
            if (!item)
            {
                allNumeric = false;
                continue;
            }
            if (const auto k_Cat = LiteralCategory(*item))
            {
                if (*k_Cat == NumericCategory::Float)
                {
                    anyFloat = true;
                }
                continue;
            }
            allNumeric = false;
            if (IsDeferrableInferenceExpr(*item))
            {
                continue;
            }
            std::optional<Type> h;
            {
                const PeerHintScope k_Scope(m_InferHint);
                h = Hint(item);
            }
            if (Aborted())
            {
                return;
            }
            if (h)
            {
                element = std::move(h);
                break;
            }
        }
        if (!element && allNumeric)
        {
            element = anyFloat ? DefaultFloatType() : DefaultIntType();
        }
    }
    for (auto& item : literal->m_Args)
    {
        Expression(item, element);
        if (Aborted())
        {
            return;
        }
        if (!element)
        {
            element = item->m_Type;
        }
    }
    if (!element)
    {
        FailNonthrowing(m_S, "E0102",
                        "cannot infer the element type of an empty `params` argument list; write the "
                        "type argument explicitly",
                        e->m_Span);
        return;
    }
    literal->m_Type = Type::Array(*element, literal->m_Args.size());
    auto temporary = MakeExpr();
    temporary->m_Kind = Expr::Kind::Temporary;
    temporary->m_Span = literal->m_Span;
    temporary->m_Type = literal->m_Type;
    temporary->m_Symbol = m_Symbols.FreshId(temporary->m_Span);
    if (Aborted() || temporary->m_Symbol < 0)
    {
        return;
    }
    temporary->m_IsPlace = true;
    temporary->m_Args.push_back(std::move(literal));
    e->m_Args[0] = std::move(temporary);
    e->m_Text = "&";
    e->m_Type = Type::Compose(Type::Form::SharedReference, Type::Array(*element, Type::k_Unsized));
}
void Checker::ArrayPlace(E& e)
{
    for (size_t derefSteps = 0;; ++derefSteps)
    {
        Dereference(e);
        if (Aborted())
        {
            return;
        }
        // H7.3: `v[i]` reads / writes lane i of a Simd (spec SIMD rule 2).
        if (e->m_Type.m_Form == Type::Form::Array || e->m_Type.Simd())
        {
            break;
        }
        if (derefSteps >= k_MaxDerefSteps || !TryDerefStep(e, e->m_Span))
        {
            if (Aborted())
            {
                return;
            }
            FailNonthrowing(m_S, "E0102", "type '" + DisplayType(e->m_Type) + "' is not an array or slice", e->m_Span);
            return;
        }
        if (Aborted())
        {
            return;
        }
    }
    if (!e->m_IsPlace)
    {
        auto temporary = MakeExpr();
        temporary->m_Kind = Expr::Kind::Temporary;
        temporary->m_Span = e->m_Span;
        temporary->m_Type = e->m_Type;
        temporary->m_Symbol = m_Symbols.FreshId(temporary->m_Span);
        if (Aborted() || temporary->m_Symbol < 0)
        {
            return;
        }
        temporary->m_IsPlace = true;
        temporary->m_Args.push_back(std::move(e));
        e = std::move(temporary);
    }
}
// R4b b3 (spec 8): the variant of error enum `outer` declared `wraps inner` (exact nominal
// type), else -1. One step only: a chain (`outer` wraps W, W wraps `inner`) is E0305.
auto Checker::DirectWrap(const Enumeration* enumeration, const Type& inner) -> int
{
    if (!enumeration)
    {
        return -1;
    }
    for (size_t v = 0; v < enumeration->m_Variants.size(); ++v)
    {
        const auto& variant = enumeration->m_Variants[v];
        if (variant.m_Wraps && variant.m_Fields[0].m_Type == inner)
        {
            return static_cast<int>(v);
        }
    }
    return -1;
}
auto Checker::WrapVariant(const Type& outer, const Type& inner, Span span) -> int
{
    const auto* enumeration = WrappingEnum(outer);
    const auto k_Direct = DirectWrap(enumeration, inner);
    if (!enumeration || k_Direct >= 0)
    {
        return k_Direct;
    }
    for (const auto& variant : enumeration->m_Variants)
    {
        const auto* middle = variant.m_Wraps ? WrappingEnum(variant.m_Fields[0].m_Type) : nullptr;
        for (const auto& step : middle ? middle->m_Variants : std::vector<Variant>{})
        {
            if (step.m_Wraps && step.m_Fields[0].m_Type == inner)
            {
                FailNonthrowing(m_S, "E0305",
                                "wrapping is one step only: `" + DisplayType(outer) + "." + variant.m_Name +
                                    "` wraps " + DisplayType(variant.m_Fields[0].m_Type) + ", which wraps " +
                                    DisplayType(inner) + "; map the error explicitly (.map_error)",
                                span);
                return -1;
            }
        }
    }
    return -1;
}
auto Checker::WrappingEnum(const Type& type) const -> const Enumeration*
{
    if (type.m_Form != Type::Form::Named)
    {
        return nullptr;
    }
    const auto k_Found = m_Program.m_Enumerations->find(type.m_Name);
    return k_Found == m_Program.m_Enumerations->end() ? nullptr : k_Found->second;
}
// `return r;` / `=> r` with `r: Result<T, E>` in a `fails Outer` fn whose `Outer` wraps E
// (D-C211: any such expression, not only calls) = `return ok(try r);` (void T: `try r;
// return ok();`), so the wrap is the one `try` lowers.
auto Checker::WrapReturn(Stmt& st) -> bool
{
    if (!st.m_Expr || m_Result.m_Form != Type::Form::Result ||
        (st.m_Expr->m_Kind == Expr::Kind::Call && (st.m_Expr->m_Text == "ok" || st.m_Expr->m_Text == "err")))
    {
        return false;
    }
    const auto k_Given = Hint(st.m_Expr);
    if (Aborted() || !k_Given || k_Given->m_Form != Type::Form::Result || *k_Given->m_Element != *m_Result.m_Element ||
        *k_Given->m_Error == *m_Result.m_Error)
    {
        return false;
    }
    const int k_Wrap = WrapVariant(*m_Result.m_Error, *k_Given->m_Error, st.m_Expr->m_Span);
    if (Aborted() || k_Wrap < 0)
    {
        return false;
    }
    const auto k_Span = st.m_Expr->m_Span;
    auto attempt = MakeExpr();
    attempt->m_Kind = Expr::Kind::Try;
    attempt->m_Text = "$return";
    attempt->m_Span = k_Span;
    attempt->m_Args.push_back(std::move(st.m_Expr));
    auto made = MakeExpr();
    made->m_Kind = Expr::Kind::Call;
    made->m_Text = "ok";
    made->m_Span = k_Span;
    if (m_Result.m_Element->m_Name != "void" || m_Result.m_Element->m_Form != Type::Form::Named)
    {
        made->m_Args.push_back(std::move(attempt));
        st.m_Expr = std::move(made);
        return false;
    }
    auto first = MakeStmt();
    first->m_Kind = Stmt::Kind::Expression;
    first->m_Span = k_Span;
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
void Checker::SiteExpression(E& e, const Type& type, const Function* callee, size_t argument)
{
    const struct Restore
    {
        ConversionSite& m_Site;
        ConversionSite m_Outer;
        ~Restore()
        {
            m_Site = m_Outer;
        }
    } k_Restore{m_CastSite, m_CastSite};
    // Follow only the declared input(s) of a returned call through nested
    // calls. Other arguments can still borrow a local for the call.
    const bool k_Returned =
        !callee || (m_CastSite.m_Returned &&
                    (callee->m_BorrowSource == argument ||
                     (callee->m_BorrowSourcesMore && std::ranges::find(*callee->m_BorrowSourcesMore, argument) !=
                                                         callee->m_BorrowSourcesMore->end())));
    m_CastSite = {e.Get(), &e, callee, k_Returned};
    Expression(e, type);
}
void Checker::CheckMove(Expr& move)
{
    const auto& value = *move.m_Args[0];
    if (!value.m_Type.Copyable() && !value.m_IsPlace)
    {
        FailNonthrowing(m_S, "E0106", "move requires an existing noncopyable place", move.m_Span);
        return;
    }
    move.m_Type = value.m_Type;
    move.m_Constant = value.m_Constant;
    move.m_FloatingConstant = value.m_FloatingConstant;
    RecordPartialMove(value);
}
// L-DX.2: only the value delivered to the caller moves. Check first, so a call named
// ok or err stays a call and a copyable projection of an owner stays a copy.
void Checker::MoveReturnValue(E& e)
{
    VisitReturnMoveTargets(e,
                           [&](E& leaf)
                           {
                               if (Aborted() || !leaf->m_IsPlace || leaf->m_Type.Copyable() || !ReturnMovePlace(*leaf))
                               {
                                   return;
                               }
                               auto move = MakeExpr();
                               move->m_Kind = Expr::Kind::Move;
                               move->m_Text = "move";
                               move->m_Span = leaf->m_Span;
                               move->m_Args.push_back(std::move(leaf));
                               CheckMove(*move);
                               if (Aborted())
                               {
                                   return;
                               }
                               leaf = std::move(move);
                           });
}
// R9 step 3 (docs/history.md#async 2.1): what an `async fn` may declare before the
// transform handles it; its body checks like a sync body with `result` = the declared one.
void Checker::AsyncSignature(const Function& f)
{
    if (f.m_Result.ContainsBorrow())
    {
        FailNonthrowing(m_S, "E0901", "an `async fn` returning a borrow is not implemented yet; return an owned value",
                        f.m_Span);
        return;
    }
    EnsureAsyncOperation(m_Program, m_Unit, m_S, f); // the transform lays out every async fn's frame, called or not
}
// L10.6b: resolve an Operation type (`async fn` frame, generic instance, or
// `std::task::Operation` impl) into its Output type, poll link_name, and optional InstanceCall.
void Checker::ResolveOperation(const Type& op, Span exprSpan, Span errSpan, const char* construct, Type& outType,
                               InternedString& outLink, std::shared_ptr<const InstanceCall>& outCall)
{
    if (op.m_Form == Type::Form::Named)
    {
        if (const auto k_Found = m_Program.m_Structures->find(op.m_Name);
            k_Found != m_Program.m_Structures->end() && k_Found->second->m_AsyncFn)
        {
            outType = k_Found->second->m_AsyncFn->m_Result;
            // R9 step 4: the poll the state machine calls (lowering await_binding).
            if (const auto* poll = k_Found->second->m_AsyncFn->m_AsyncPoll)
            {
                outLink = poll->m_LinkName;
            }
            return;
        }
        if (const auto k_Found = m_Program.m_Structures->find(op.m_Name); k_Found != m_Program.m_Structures->end() &&
                                                                          k_Found->second->m_InstanceOf &&
                                                                          k_Found->second->m_InstanceOf->m_AsyncFn)
        {
            // R9 s5: an instance of a generic async fn's operation (`await run<B>(t)`):
            // its result with the instance's args bound, polled by the template's poll
            // instantiated with them (the instantiator lays that frame out per instance).
            const auto& instance = *k_Found->second;
            const Function& asyncFn = *instance.m_InstanceOf->m_AsyncFn;
            Bindings bound;
            for (const auto& argument : instance.m_InstanceArgs)
            {
                bound.emplace_back(argument);
            }
            Type made = Substitute(asyncFn, asyncFn.m_Result, bound);
            if (Aborted())
            {
                return;
            }
            if (made.m_Form == Type::Form::Result && !m_Program.m_Enumerations->contains(made.m_Name))
            {
                made = ResolveResultShape(m_Program, m_Unit, made, exprSpan);
                if (Aborted())
                {
                    return;
                }
            }
            outType = std::move(made);
            if (const auto* poll = asyncFn.m_AsyncPoll)
            {
                auto call = std::make_shared<InstanceCall>();
                call->m_Generic = poll;
                call->m_Args = instance.m_InstanceArgs;
                if (!TypeMentionsParameter(op))
                {
                    outLink = InstanceLinkName(poll->m_LinkName, call->m_Args);
                }
                outCall = std::move(call);
                {
                    const EffectCaptureScope k_FxScope(m_Program);
                    if (auto effect = k_FxScope.Recorder())
                    {
                        effect->FunctionArgs(SummaryEffect::AsyncPoll, *poll, outCall->m_Args,
                                             !TypeMentionsParameter(op));
                    }
                }
            }
            return;
        }
        if (const auto* operation = m_Program.LangInterface(LangItem::Operation);
            operation && SatisfiesInterface(m_Program, op, operation))
        {
            if (const auto k_Leaf = m_Program.m_Structures->find(op.m_Name); k_Leaf != m_Program.m_Structures->end())
            {
                const auto& structure = *k_Leaf->second;
                const auto* methods = structure.m_InterfaceMethods.get();
                outLink = methods && methods->contains("poll")
                              ? methods->at("poll").first->m_LinkName
                              : "agni_fn_" + structure.m_ModuleName + '$' + structure.m_Name + ".poll";
                // RF2.d.6 (Rhift F-046): a concrete instance (`await GenOp<Tag> { .. }`)
                // polls its template's `poll` instantiated with the instance's args, like
                // a bound call on the instance (D479).
                // R9 s5 (Rhift F-046 rest): in a generic body (`await GenOp<B> { .. }`) the
                // args are parametric; each instance's clone substitutes them.
                const Function* poll = nullptr;
                const bool k_Concrete = !TypeMentionsParameter(op);
                if (structure.m_InstanceOf)
                {
                    const std::string k_Key = ConformanceKey(m_Program, op);
                    if (const auto k_Met = m_Program.m_ConformanceMethods.find({operation, k_Key, "", "poll"});
                        k_Met != m_Program.m_ConformanceMethods.end())
                    {
                        poll = k_Met->second.first;
                    }
                    if (!poll)
                    {
                        poll = FindMethod(op, "poll", exprSpan);
                        if (Aborted())
                        {
                            return;
                        }
                    }
                }
                if (poll && !poll->m_LinkName.empty() && poll->m_Generics.size() == structure.m_InstanceArgs.size())
                {
                    auto call = std::make_shared<InstanceCall>();
                    call->m_Generic = poll;
                    call->m_Args = structure.m_InstanceArgs;
                    if (k_Concrete)
                    {
                        outLink = InstanceLinkName(poll->m_LinkName, call->m_Args);
                    }
                    outCall = std::move(call);
                    {
                        const EffectCaptureScope k_FxScope(m_Program);
                        if (auto effect = k_FxScope.Recorder())
                        {
                            effect->FunctionArgs(SummaryEffect::OperationPoll, *poll, outCall->m_Args, k_Concrete);
                        }
                    }
                }
                else if (structure.m_InstanceOf || !structure.m_Generics.empty())
                {
                    FailNonthrowing(m_S, "E0901",
                                    "awaiting an instance of a generic operation type is not "
                                    "implemented yet; bind it in a non-generic leaf",
                                    exprSpan);
                    return;
                }
            }
            GenericParam bound;
            bound.m_Name = "O";
            bound.m_Interfaces.emplace_back(&m_Unit, operation);
            Type parameter{"O"};
            parameter.m_Form = Type::Form::Parameter;
            outType = ProjectAssociated(m_Program, bound, op, ProjectionType(parameter, "Output", false));
            if (Aborted())
            {
                return;
            }
            const Type* inner = &outType;
            while (inner->m_Form == Type::Form::Optional || inner->m_Form == Type::Form::Array)
            {
                inner = inner->m_Element.get();
            }
            if (inner->m_Form == Type::Form::Result && !m_Program.m_Enumerations->contains(inner->m_Name))
            {
                Type resolved = ResolveResultShape(m_Program, m_Unit, *inner, exprSpan);
                if (Aborted())
                {
                    return;
                }
                if (inner == &outType)
                {
                    outType = std::move(resolved);
                }
            }
            return;
        }
    }
    if (op.m_Form == Type::Form::Parameter)
    {
        if (const auto* operation = m_Program.LangInterface(LangItem::Operation);
            operation && SatisfiesInterface(m_Program, op, operation))
        {
            GenericParam bound;
            bound.m_Name = "O";
            bound.m_Interfaces.emplace_back(&m_Unit, operation);
            Type parameter{"O"};
            parameter.m_Form = Type::Form::Parameter;
            outType = ProjectAssociated(m_Program, bound, op, ProjectionType(parameter, "Output", false));
            if (Aborted())
            {
                return;
            }
            const Type* inner = &outType;
            while (inner->m_Form == Type::Form::Optional || inner->m_Form == Type::Form::Array)
            {
                inner = inner->m_Element.get();
            }
            if (inner->m_Form == Type::Form::Result && !m_Program.m_Enumerations->contains(inner->m_Name))
            {
                Type resolved = ResolveResultShape(m_Program, m_Unit, *inner, exprSpan);
                if (Aborted())
                {
                    return;
                }
                if (inner == &outType)
                {
                    outType = std::move(resolved);
                }
            }
            return;
        }
    }
    FailNonthrowing(m_S, "E0921",
                    std::string("`") + construct +
                        "` needs an operation (an `async fn` call or a std::task::Operation value), "
                        "found " +
                        Display(op),
                    errSpan);
}
auto Checker::MakeAsyncLetCondition(Type outType, InternedString outLink, std::shared_ptr<const InstanceCall> outCall,
                                    Span span) -> E
{
    auto cond = MakeExpr();
    cond->m_Kind = Expr::Kind::Call;
    cond->m_Text = "$async_let";
    cond->m_Span = span;
    cond->m_Type = std::move(outType);
    cond->m_LinkName = outLink;
    cond->m_InstanceCall = std::move(outCall);
    if (const auto* cx = m_Program.LangStruct(LangItem::Context); cx && m_Program.m_Structures)
    {
        std::string key = cx->m_Type.m_Name.Str();
        const auto k_Tail = key.rfind(cx->m_Name);
        if (k_Tail != std::string::npos)
        {
            key.replace(k_Tail, cx->m_Name.size(), "CancelScope");
        }
        else
        {
            key = "CancelScope";
        }
        if (const auto k_CsIt = m_Program.m_Structures->find(key); k_CsIt != m_Program.m_Structures->end())
        {
            const Structure& csStruct = *k_CsIt->second;
            const Function* fnNew = nullptr;
            const Function* fnScope = nullptr;
            for (const auto& u : m_Program.m_Units)
            {
                if (u->m_Module.m_Name != csStruct.m_ModuleName)
                {
                    continue;
                }
                for (const auto& f : u->m_Module.m_Functions)
                {
                    if (f.m_Name == "CancelScope.new")
                    {
                        fnNew = &f;
                    }
                    else if (f.m_Name == "CancelScope.scope")
                    {
                        fnScope = &f;
                    }
                }
                break;
            }
            if (fnNew && fnScope)
            {
                auto callNew = MakeExpr();
                callNew->m_Kind = Expr::Kind::Call;
                callNew->m_Span = span;
                callNew->m_Type = fnNew->m_Result;
                callNew->m_LinkName = fnNew->m_LinkName;
                cond->m_Args.push_back(std::move(callNew));

                auto callScope = MakeExpr();
                callScope->m_Kind = Expr::Kind::Call;
                callScope->m_Span = span;
                callScope->m_Type = fnScope->m_Result;
                callScope->m_LinkName = fnScope->m_LinkName;
                cond->m_Args.push_back(std::move(callScope));
            }
        }
    }
    return cond;
}
// `await op`: only in an `async fn` (E0920); `op` is an `async fn` call's operation or a
// value whose type implements std::task::Operation (E0921); the result is the operation's
// (`R fails E` stays a result: `try await`).
void Checker::AwaitExpression(E& e)
{
    if (!m_CurrentFunction || !m_CurrentFunction->m_AsyncFunction)
    {
        FailNonthrowing(m_S, "E0920",
                        "`await` is allowed only in an `async fn`; a sync caller runs the operation "
                        "with an executor (`task::block_on(op)`)",
                        e->m_Span);
        return;
    }
    const bool k_SavedAllowAl = m_AllowAsyncLetAwait;
    const struct AllowGuard
    {
        bool& m_Flag;
        bool m_Saved;
        ~AllowGuard()
        {
            m_Flag = m_Saved;
        }
    } k_AllowGuard{m_AllowAsyncLetAwait, k_SavedAllowAl};
    m_AllowAsyncLetAwait = e->m_Args[0] && e->m_Args[0]->m_Kind == Expr::Kind::Name;
    Expression(e->m_Args[0]);
    m_AllowAsyncLetAwait = k_SavedAllowAl;
    if (Aborted())
    {
        return;
    }
    const Type k_Op = e->m_Args[0]->m_Type;
    ResolveOperation(k_Op, e->m_Span, e->m_Args[0]->m_Span, "await", e->m_Type, e->m_LinkName, e->m_InstanceCall);
    if (Aborted())
    {
        return;
    }
    if (e->m_Args[0]->m_Kind == Expr::Kind::Name && m_AsyncLetPolls.contains(e->m_Args[0]->m_Symbol))
    {
        auto move = MakeExpr();
        move->m_Kind = Expr::Kind::Move;
        move->m_Text = "move";
        move->m_Span = e->m_Args[0]->m_Span;
        move->m_Args.push_back(std::move(e->m_Args[0]));
        CheckMove(*move);
        if (Aborted())
        {
            return;
        }
        e->m_Args[0] = std::move(move);
    }
}

} // namespace Agni
