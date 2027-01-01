#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "DiagnosticRules.hpp"
#include "diagnostics/Recovery.hpp"
#include "ir/DataLayout.hpp"
#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/BorrowTraits.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni
{

auto Instantiator::FinishClone(const Expr& e, E c) -> E
{
    if (Bailed())
    {
        return MakeExpr();
    }
    for (const auto& arm : e.m_Arms)
    {
        c->m_Arms.push_back(Clone(*arm));
        if (Bailed())
        {
            return MakeExpr();
        }
    }
    if (e.m_UpdateBase)
    {
        c->m_UpdateBase = Clone(*e.m_UpdateBase);
        c->m_UpdateBaseSpan = e.m_UpdateBaseSpan;
        if (Bailed())
        {
            return MakeExpr();
        }
    }
    c->m_Count = e.m_Count;
    c->m_Type = Substitute(e.m_Type);
    c->m_CastType = Substitute(e.m_CastType);
    if (e.m_Kind == Expr::Kind::ArrayRepeat && e.m_Count && !c->m_Type.m_LengthExpr &&
        c->m_Type.m_Form == Type::Form::Array && c->m_Type.m_Length != Type::k_Unsized)
    {
        const AstArenaPauseGuard k_Pause;
        auto countExpr = MakeExpr();
        countExpr->m_Kind = Expr::Kind::Integer;
        countExpr->m_Span = e.m_Count->m_Span;
        countExpr->m_Text = std::to_string(c->m_Type.m_Length);
        countExpr->m_Type = Type{"usize"};
        countExpr->m_Constant = Wide(c->m_Type.m_Length);
        c->m_Count = ToSharedExpr(std::move(countExpr));
    }
    // D1092: an ordinary generic T can conceal a frame or a holder that
    // needs its drop glue. Recheck both no-drop sinks after substitution.
    if (e.m_Kind == Expr::Kind::PointerMethod && e.m_Text == "forget" && c->m_Args.size() == 1 &&
        c->m_Args[0]->m_Type.ContainsReleasedLinear())
    {
        Fail(m_CurrentUnit, "E0102",
             "memory::forget cannot end a value whose cleanup may release a Linear "
             "value; let it drop",
             e.m_Span);
        return c;
    }
    // The checker saw `T*`, not `void*`: an instance with T = void must not reach
    // the GEP.
    if (e.m_Kind == Expr::Kind::PointerMethod && PointerArithmeticMethod(e.m_Text) && c->m_Args[0]->m_Type.Pointer() &&
        *c->m_Args[0]->m_Type.m_Element == Type{"void"})
    {
        Fail(m_CurrentUnit, "E0102",
             "pointer arithmetic needs a sized pointee; this generic instance "
             "makes '" +
                 e.m_Text + "' act on `" +
                 (c->m_Args[0]->m_Type.m_Form == Type::Form::ConstPointer ? "const void*" : "void*") +
                 "`; cast to a sized type with cast<u8>() first",
             e.m_Span);
        return c;
    }
    // D665: the checker saw `T`, not a borrow; T = &U (or a view) would copy a
    // loan out of raw memory with no lifetime.
    if (e.m_Kind == Expr::Kind::PointerMethod && PointerReadMethod(e.m_Text) && c->m_Args[0]->m_Type.Pointer() &&
        StoresBorrow(*c->m_Args[0]->m_Type.m_Element))
    {
        Fail(m_CurrentUnit, "E0102",
             "'" + e.m_Text + "' copies `" + DisplayDiagnosticType(m_Program, *c->m_Args[0]->m_Type.m_Element) +
                 "` out of raw memory with no lifetime; this generic instance "
                 "reads a "
                 "pointee holding a borrow",
             e.m_Span);
        return c;
    }
    // RF1.d (D1027): a generic-side transmute / bitcast, sized now that T is
    // concrete.
    if (e.m_Kind == Expr::Kind::PointerMethod && (e.m_Text == "transmute" || e.m_Text == "bitcast") &&
        c->m_Args.size() == 1 && (TypeMentionsAnyParameter(e.m_Args[0]->m_Type) || TypeMentionsAnyParameter(e.m_Type)))
    {
        if (const auto k_Why = ByteCastInstanceError(m_Program, e.m_Text, c->m_Args[0]->m_Type, c->m_Type);
            !k_Why.empty())
        {
            Fail(m_CurrentUnit, e.m_Text == "bitcast" && k_Why.find("Plain") != std::string::npos ? "E0832" : "E0831",
                 k_Why, e.m_Span);
            return c;
        }
    }
    // D667: `*p` (or `(*p)[i]`, `(*p).f`) read as a value with T = a borrow
    // copies a loan out of raw memory, like `p.read()` above.
    if (e.m_RawValueRead && StoresBorrow(c->m_Type))
    {
        Fail(m_CurrentUnit, "E0102",
             "`*p` copies `" + DisplayDiagnosticType(m_Program, c->m_Type) +
                 "` out of raw memory with no lifetime; this generic instance "
                 "reads a "
                 "pointee holding a borrow by value",
             e.m_Span);
        return c;
    }
    c->m_RawValueRead = e.m_RawValueRead;
    c->m_RangeIndex = e.m_RangeIndex;
    c->m_Autoref = e.m_Autoref;
    c->m_Constant = e.m_Constant;
    c->m_FloatingConstant = e.m_FloatingConstant;
    c->m_Symbol = e.m_Kind == Expr::Kind::Temporary ? DeclareRemappedSymbol(e.m_Symbol)
                  : e.m_Kind == Expr::Kind::Name    ? RemapSymbol(e.m_Symbol)
                                                    : e.m_Symbol;
    c->m_Parenthesized = e.m_Parenthesized;
    c->m_Literal = e.m_Literal;
    c->m_TreeDepth = e.m_TreeDepth;
    c->m_ModuleSegments = e.m_ModuleSegments;
    if (e.m_TypeArgs)
    {
        if (e.m_LinkName.StartsWith("agni_bound$"))
        {
            auto subArgs = std::make_shared<TypeArguments>();
            subArgs->reserve(e.m_TypeArgs->size());
            for (const auto& arg : *e.m_TypeArgs)
            {
                subArgs->push_back(TypeArgument{Substitute(arg.m_Type), arg.m_Value, arg.m_Span, arg.m_Resolved});
            }
            c->m_TypeArgs = std::move(subArgs);
        }
        else
        {
            c->m_TypeArgs = e.m_TypeArgs;
        }
    }
    c->m_OwnerTypeArgs = e.m_OwnerTypeArgs;
    c->m_TypeArgsOnType = e.m_TypeArgsOnType;
    c->m_TypeLevelPath = e.m_TypeLevelPath;
    c->m_LinkName = e.m_LinkName;
    c->m_BoundInterface = e.m_BoundInterface;
    c->m_DynInterface = e.m_DynInterface;
    c->m_DynSlot = e.m_DynSlot;
    if (e.m_BoundArguments)
    {
        std::vector<Type> boundArgs;
        boundArgs.reserve(e.m_BoundArguments->size());
        for (const auto& arg : *e.m_BoundArguments)
        {
            boundArgs.push_back(Substitute(arg));
        }
        c->m_BoundArguments = std::make_shared<const std::vector<Type>>(std::move(boundArgs));
    }
    c->m_BorrowSource = e.m_BorrowSource;
    c->m_BorrowField = e.m_BorrowField;
    c->m_BorrowCarried = e.m_BorrowCarried;
    c->m_BorrowSourcesMore = e.m_BorrowSourcesMore;
    // Store plans use argument indices, which substitution preserves.
    c->m_StoreInto = e.m_StoreInto;
    c->m_StoreResult = e.m_StoreResult;
    c->m_MovesOpaqueInputs = e.m_MovesOpaqueInputs;
    c->m_IsPlace = e.m_IsPlace;
    c->m_MutablePlace = e.m_MutablePlace;
    c->m_Terminates = e.m_Terminates;
    c->m_StatementMatch = e.m_StatementMatch;
    c->m_OperandsFirst = e.m_OperandsFirst;
    c->m_FreshLoan = e.m_FreshLoan;
    c->m_CarriedView = e.m_CarriedView;
    c->m_ScopedSpawn = e.m_ScopedSpawn;
    c->m_ParamsPack = e.m_ParamsPack;
    c->m_InferredCapture = e.m_InferredCapture;
    c->m_RestDefaults = e.m_RestDefaults;
    c->m_ContextualCall = e.m_ContextualCall;
    c->m_FieldShorthand = e.m_FieldShorthand;
    c->m_SynthesizedDefaults = e.m_SynthesizedDefaults;
    c->m_RedundantCast = e.m_RedundantCast;
    c->m_UnionMember = e.m_UnionMember;
    c->m_Prechecked = e.m_Prechecked;
    c->m_Interpolation = e.m_Interpolation;
    c->m_ResultConstructor = e.m_ResultConstructor;
    c->m_Wrap = e.m_Wrap;
    c->m_LayoutQuery = e.m_LayoutQuery;
    c->m_FieldNames = e.m_FieldNames;
    c->m_FieldIndices = e.m_FieldIndices;
    c->m_DynSlotCalls = e.m_DynSlotCalls;
    if (e.m_Kind == Expr::Kind::Cast && e.m_DynInterface)
    {
        DynVtable(*c);
    }
    if (e.m_Kind == Expr::Kind::Name && e.m_BoundInterface)
    {
        AssociatedConstant(*c);
    }
    if (e.m_Kind == Expr::Kind::Name && e.m_Symbol == -1 && e.m_DynSlot != Expr::k_FnPointerSlot &&
        !e.m_BoundInterface && e.m_LinkName.Empty() && m_Generic && m_Arguments)
    {
        for (size_t i = 0; i < m_Generic->m_Generics.size() && i < m_Arguments->size(); ++i)
        {
            const auto& gp = m_Generic->m_Generics[i];
            if (gp.m_ConstType && gp.m_Name == e.m_Text && IsConstArgument((*m_Arguments)[i]))
            {
                const Wide k_Value = ConstArgumentValue((*m_Arguments)[i]);
                c->m_Constant = k_Value;
                c->m_Literal = Expr::Literal::Number;
                if (k_Value >= 0)
                {
                    c->m_Kind = Expr::Kind::Integer;
                    c->m_Text = ConstArgumentText(k_Value);
                }
                else
                {
                    c->m_Kind = Expr::Kind::Unary;
                    c->m_Text = "-";
                    auto pos = MakeExpr();
                    pos->m_Kind = Expr::Kind::Integer;
                    pos->m_Span = e.m_Span;
                    pos->m_Text = ConstArgumentText(-k_Value);
                    pos->m_Type = c->m_Type;
                    pos->m_Literal = Expr::Literal::Number;
                    c->m_Args.clear();
                    c->m_Args.push_back(std::move(pos));
                }
                break;
            }
        }
    }
    // d4 slice 4 (D756): `own Fn(..)` of a generic fn's closure fills its vtable
    // here too.
    if (e.m_Kind == Expr::Kind::Cast && e.m_LinkName.Empty() &&
        (c->m_Type.InterfaceReference() || c->m_Type.OwnedClosure()) && c->m_Type.m_Element->FnInterface())
    {
        return FnVtable(std::move(c));
    }
    if (e.m_LinkName == k_ClosureBoundCall)
    {
        ClosureCall(*c, e.m_Span);
        return c;
    }
    // SO.2 slice 2 (D-B8): a `&T` / `&mut T` argument meets a bound whose
    // requirements read only through `self: &Self` (checker
    // reads_through_shared_self); its bound calls get
    // `&P` = `& &T`, so the receiver is read once to reach the `&T` the method
    // takes.
    if (e.m_LinkName.StartsWith("agni_bound$") && !c->m_Args.empty() && c->m_Args[0]->m_Type.Reference() &&
        c->m_Args[0]->m_Type.m_Element && c->m_Args[0]->m_Type.m_Element->Reference() &&
        c->m_Args[0]->m_Type.m_Element->m_Element &&
        c->m_Args[0]->m_Type.m_Element->m_Element->m_Form == Type::Form::Named)
    {
        auto dereference = MakeExpr();
        dereference->m_Kind = Expr::Kind::Dereference;
        dereference->m_Span = c->m_Args[0]->m_Span;
        dereference->m_Type = *c->m_Args[0]->m_Type.m_Element;
        dereference->m_IsPlace = true;
        dereference->m_Args.push_back(std::move(c->m_Args[0]));
        // Reading through &&mut T cannot copy the unique reference. Reborrow its
        // pointee as &T, the receiver required by this shared-only bound.
        if (dereference->m_Type.m_Form == Type::Form::MutableReference)
        {
            auto pointee = MakeExpr();
            pointee->m_Kind = Expr::Kind::Dereference;
            pointee->m_Span = dereference->m_Span;
            pointee->m_Type = *dereference->m_Type.m_Element;
            pointee->m_IsPlace = true;
            // Fold *(&place) before borrowing so the loan follows the original place.
            auto& receiver = dereference->m_Args[0];
            if (receiver->m_Kind == Expr::Kind::Borrow)
            {
                pointee->m_Args.push_back(OperandValue(std::move(receiver)));
            }
            else
            {
                pointee->m_Args.push_back(std::move(dereference));
            }
            auto shared = MakeExpr();
            shared->m_Kind = Expr::Kind::Borrow;
            shared->m_Span = pointee->m_Span;
            shared->m_Text = "&";
            shared->m_Type = Type::Compose(Type::Form::SharedReference, pointee->m_Type);
            shared->m_Args.push_back(std::move(pointee));
            c->m_Args[0] = std::move(shared);
        }
        else
        {
            c->m_Args[0] = std::move(dereference);
        }
    }
    if (e.m_InstanceCall)
    {
        const auto k_Call = std::make_shared<InstanceCall>();
        k_Call->m_Generic = e.m_InstanceCall->m_Generic;
        for (const auto& argument : e.m_InstanceCall->m_Args)
        {
            k_Call->m_Args.push_back(Substitute(argument));
        }
        if (!m_InUnsafeBlock && e.m_Kind == Expr::Kind::Call && c->m_Args.size() > 1 &&
            !k_Call->m_Generic->m_Parameters.empty() && k_Call->m_Generic->m_Parameters[0].m_Name == "self")
        {
            const Type* base = &c->m_Args[0]->m_Type;
            while (base->Reference() || base->m_Form == Type::Form::Owner)
            {
                base = base->m_Element.get();
            }
            if (base->m_Traits && base->m_Traits->m_NeverDrops &&
                std::any_of(c->m_Args.begin() + 1, c->m_Args.end(),
                            [](const E& arg)
                            {
                                return arg->m_Type.ContainsReleasedLinear();
                            }))
            {
                if (!k_WritableProgram)
                {
                    RequestSerialBail("unsafe");
                    return c;
                }
                RecordFailure(*m_Program.m_Units[m_CurrentUnit]->m_Source,
                              DiagnosticRules::MakeUnsafeDiagnostic(*m_Program.m_Units[m_CurrentUnit]->m_Source,
                                                                    "storing a value whose cleanup may "
                                                                    "release a Linear value in Uninit "
                                                                    "requires an `unsafe { }` block",
                                                                    e.m_Span));
                RequestSerialBail("fail");
                return c;
            }
        }
        // L-7 slice 2: a table loader called from a generic body checks its table
        // type here, once the instance makes it concrete (the checker skipped a
        // parameter).
        if (k_Call->m_Generic->m_ForeignTable && !k_Call->m_Args.empty() &&
            !TypeMentionsAnyParameter(k_Call->m_Args[0]))
        {
            std::string why;
            if (!SymbolTableShape(m_Program, k_Call->m_Args[0], why))
            {
                Fail(m_CurrentUnit, "E0872", why + " ('" + k_Call->m_Generic->m_Name + "')", e.m_Span);
                return c;
            }
        }
        c->m_LinkName = InstanceLinkName(k_Call->m_Generic->m_LinkName, k_Call->m_Args);
        c->m_InstanceCall = k_Call;
        QueueCallee(k_Call, e.m_Span);
    }
    else if (e.m_LinkName.StartsWith("agni_bound$") && e.m_Kind == Expr::Kind::Call &&
             e.m_CastType->m_Form == Type::Form::Parameter)
    {
        // R4-1 (D946): `T.name(..)` names its Self type (cast_type) instead of a
        // receiver: the instance's T picks the concrete fn, a direct call (no
        // table).
        Expr probe;
        probe.m_Span = e.m_Span;
        probe.m_Text = e.m_Text.substr(e.m_Text.rfind('.') + 1);
        probe.m_BoundInterface = e.m_BoundInterface;
        probe.m_BoundArguments = c->m_BoundArguments;
        probe.m_TypeArgs = c->m_TypeArgs;
        probe.m_TypeArgsOnType = c->m_TypeArgsOnType;
        if (const auto k_Call = TemplateMethod(probe, c->m_CastType))
        {
            c->m_LinkName = InstanceLinkName(k_Call->m_Generic->m_LinkName, k_Call->m_Args);
            c->m_InstanceCall = k_Call;
            QueueCallee(k_Call, e.m_Span);
        }
        else
        {
            c->m_LinkName = ConcreteMethod(probe, c->m_CastType);
            NoteCallee(c->m_LinkName);
        }
    }
    else if (const auto k_Call = e.m_LinkName.StartsWith("agni_bound$") && !c->m_Args.empty()
                                     ? TemplateMethod(*c, c->m_Args[0]->m_Type)
                                     : nullptr)
    {
        // D479: a bound call on a generic struct / enum instance -> its template's
        // method (generic over the template params), instantiated with the
        // instance's args.
        c->m_LinkName = InstanceLinkName(k_Call->m_Generic->m_LinkName, k_Call->m_Args);
        c->m_InstanceCall = k_Call;
        QueueCallee(k_Call, e.m_Span);
    }
    else if (e.m_LinkName.StartsWith("agni_bound$") && !c->m_Args.empty())
    {
        c->m_LinkName = ConcreteMethod(*c, c->m_Args[0]->m_Type);
        NoteCallee(c->m_LinkName);
    }
    else if (e.m_Kind == Expr::Kind::Await && e.m_LinkName.Empty() && !e.m_InstanceCall && !c->m_Args.empty())
    {
        const Type& opType = c->m_Args[0]->m_Type;
        if (const Structure* s = opType.m_Form == Type::Form::Named ? FindStructure(opType.m_Name) : nullptr)
        {
            if (s->m_InstanceOf && s->m_InstanceOf->m_AsyncFn && s->m_InstanceOf->m_AsyncFn->m_AsyncPoll)
            {
                const auto k_PollCall = std::make_shared<InstanceCall>();
                k_PollCall->m_Generic = s->m_InstanceOf->m_AsyncFn->m_AsyncPoll;
                k_PollCall->m_Args = s->m_InstanceArgs;
                c->m_LinkName = InstanceLinkName(k_PollCall->m_Generic->m_LinkName, k_PollCall->m_Args);
                c->m_InstanceCall = k_PollCall;
                QueueCallee(k_PollCall, e.m_Span);
            }
            else if (s->m_AsyncFn && s->m_AsyncFn->m_AsyncPoll)
            {
                c->m_LinkName = s->m_AsyncFn->m_AsyncPoll->m_LinkName;
                NoteCallee(c->m_LinkName);
            }
            else if (const auto* opIface = m_Program.LangInterface(LangItem::Operation))
            {
                Expr probe;
                probe.m_Span = e.m_Span;
                probe.m_Text = "poll";
                probe.m_BoundInterface = opIface;
                if (const auto k_OpCall = TemplateMethod(probe, opType))
                {
                    c->m_LinkName = InstanceLinkName(k_OpCall->m_Generic->m_LinkName, k_OpCall->m_Args);
                    c->m_InstanceCall = k_OpCall;
                    QueueCallee(k_OpCall, e.m_Span);
                }
                else
                {
                    c->m_LinkName = ConcreteMethod(probe, opType);
                    NoteCallee(c->m_LinkName);
                }
            }
        }
    }
    else if (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall)
    {
        NoteCallee(e.m_LinkName);
    }
    return c;
}

} // namespace Agni
