#include "sema/generics/Bounds.hpp"

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/InterfaceBounds.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/SelfTypes.hpp"
#include "sema/generics/StructuralBounds.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
auto Parameters(const Unit& unit, std::vector<std::string> bounds) -> std::vector<GenericParam>
{
    std::vector<GenericParam> params(1);
    auto& p = params.front();
    p.m_Span = {0, 1};
    p.m_Name = "T";
    p.m_Type = ScopedParameter(unit, p.m_Span, p.m_Name);
    p.m_Bounds = std::move(bounds);
    return params;
}
auto Rejects(Program& program, Unit& unit, std::vector<GenericParam>& params, BoundSite site) -> bool
{
    ClearThreadBail();
    ResolveBounds(program, unit, params, site);
    const bool k_Stopped = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    return k_Stopped;
}
void TestLocalBounds()
{
    auto program = Testing::CheckModule("");
    auto& unit = *program.m_Units.front();
    Source local;
    local.m_Text = "T";
    BodyCheckContext context;
    context.m_Program = &program;
    context.m_Unit = &unit;
    context.m_TaskSource = &local;
    AssociatedType associated;
    associated.m_Bound = Parameters(unit, {"Plain"});
    {
        const ScopedWorkerContext k_Worker(context);
        auto params = Parameters(unit, {"Copy", "Copy"});
        Require(Rejects(program, unit, params, BoundSite::Local) && local.m_Diagnostics.at(0).m_Code == "E0101" &&
                    local.m_Diagnostics[0].m_Message == "duplicate bound 'Copy'" &&
                    unit.m_Source->m_Diagnostics.empty(),
                "worker wrote a bound diagnostic to the shared source");
        ClearThreadBail();
        (void)AssociatedTypeBound(program, unit, associated);
        const bool k_Deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
        ClearThreadBail();
        Require(k_Deferred && context.m_DeferNonInstance && !associated.m_BoundResolved,
                "worker mutated the associated bound cache");
    }
    const auto k_Outer = Parameters(unit, {});
    const TypeParameters k_Scope(program, k_Outer);
    const auto* resolved = AssociatedTypeBound(program, unit, associated);
    Require(resolved && resolved->m_PlainBound && associated.m_BoundResolved &&
                ActiveTypeParameters(program) == &k_Outer,
            "serial replay lost parameter context or resolved bound");
    {
        const ScopedWorkerContext k_Worker(context);
        Require(AssociatedTypeBound(program, unit, associated) == resolved,
                "worker did not reuse resolved associated bound");
    }
    AssociatedType invalid;
    invalid.m_Bound = Parameters(unit, {"Linear"});
    ClearThreadBail();
    AssociatedTypeBound(program, unit, invalid);
    const bool k_Rejected = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Rejected && ActiveTypeParameters(program) == &k_Outer, "failed bound resolution leaked the active scope");
}
void TestDeclaredBounds()
{
    auto program = Testing::CheckModule("");
    auto& unit = *program.m_Units.front();
    auto& iface = unit.m_Module.m_Interfaces.emplace_back();
    iface.m_Name = "Old";
    iface.m_ModuleName = unit.m_Module.m_Name;
    auto& annotation = iface.m_Annotations.emplace_back();
    annotation.m_Space = "lint";
    annotation.m_Name = "deprecated";
    auto params = Parameters(unit, {"Old"});
    ResolveBounds(program, unit, params, BoundSite::Local);
    Require(params[0].m_Interfaces.size() == 1 && unit.m_Source->m_Warnings.empty(),
            "local interface resolution changed");
    ResolveBounds(program, unit, params, BoundSite::Type);
    Require(params[0].m_Interfaces.size() == 1 && unit.m_Source->m_Warnings.at(0).m_Code == "W0937",
            "declaration lost interface deprecation");
    params[0].m_Bounds.clear();
    params[0].m_CopyBound = true;
    params[0].m_Type.m_Traits.reset();
    ResolveBounds(program, unit, params, BoundSite::Local);
    Require(!params[0].m_Type.m_Traits, "local projection reset its precomputed traits");
    ResolveBounds(program, unit, params, BoundSite::Function);
    Require(params[0].m_Type.m_Traits && params[0].m_Type.m_Traits->m_Copyable,
            "declaration did not synchronize the inherited projection");
}
void TestClosureBounds()
{
    auto program = Testing::CheckModule("");
    auto& unit = *program.m_Units.front();
    auto params = Parameters(unit, {"FnOnce"});
    params[0].m_FnBound = Type::FunctionPointer({}, Type{"u32"});
    ResolveBounds(program, unit, params, BoundSite::Function);
    Require(params[0].m_FnBoundOnce && params[0].m_FnSignature && params[0].m_Type.BorrowParameter(),
            "function lost its closure signature");
    params[0].m_Bounds.emplace_back("Transfer");
    ResolveBounds(program, unit, params, BoundSite::RefStruct);
    Require(params[0].m_FnBoundOnce && params[0].m_TransferBound && !params[0].m_Type.BorrowParameter(),
            "transfer closure implied a borrow");
    Require(Rejects(program, unit, params, BoundSite::Local) && unit.m_Source->m_Diagnostics.back().m_Code == "E0901",
            "local bound accepted a closure");
    Require(Rejects(program, unit, params, BoundSite::Type) && unit.m_Source->m_Diagnostics.back().m_Code == "E0901",
            "ordinary structure accepted a closure");
}
void TestAsyncProjections()
{
    auto program = Testing::CheckModule("");
    auto& unit = *program.m_Units.front();
    auto params = Parameters(unit, {});
    Interface iface;
    auto& associated = iface.m_Types.emplace_back();
    associated.m_Name = "Item";
    associated.m_Ref = true;
    auto& method = iface.m_Requirements.emplace_back();
    method.m_Name = "get";
    method.m_AsyncFunction = true;
    method.m_Parameters.emplace_back().m_Type = Type{"Self.Item"};
    const TypeParameters k_Scope(program, params);
    AppendAsyncOpProjections(program, params[0], params[0].m_Type, &unit, iface, {}, "T.");
    const auto& projected = params[0].m_Projections.at(0);
    Require(projected.m_Name == "T.get.Op" && projected.m_Type.BorrowParameter() &&
                ActiveTypeParameters(program) == &params,
            "async projection lost associated borrows or scope");
    iface.m_Poisoned = true;
    Require(!AsyncRequirementBorrows(program, &unit, iface, method), "poisoned async requirement reported borrows");
}
void TestOrderExplicitSelfEq()
{
    // CR-158: compare Eq argument with current parameter instead of checking presence.
    auto program = Testing::CheckModule("interface Eq<Rhs = Self> {} interface Order {}");
    auto& unit = *program.m_Units.front();
    const auto& eq = unit.m_Module.m_Interfaces.at(0);
    const auto& order = unit.m_Module.m_Interfaces.at(1);
    program.m_LangInterfaces[static_cast<size_t>(LangItem::Eq)] = &eq;
    program.m_LangInterfaces[static_cast<size_t>(LangItem::Order)] = &order;

    const auto k_MakeTwoParams = [&](const std::optional<Type>& eqArg) -> std::vector<GenericParam>
    {
        std::vector<GenericParam> params(2);
        params[0].m_Name = "T";
        params[0].m_Span = {0, 1};
        params[0].m_Type = ScopedParameter(unit, params[0].m_Span, "T");
        params[0].m_Bounds = {"Order", "Eq"};
        params[0].m_BoundArgs.push_back(nullptr);
        if (eqArg.has_value())
        {
            auto args = std::make_shared<TypeArguments>();
            args->push_back(TypeArgument{*eqArg, nullptr, {2, 3}});
            params[0].m_BoundArgs.push_back(std::move(args));
        }
        else
        {
            params[0].m_BoundArgs.push_back(nullptr);
        }
        params[1].m_Name = "U";
        params[1].m_Span = {4, 5};
        params[1].m_Type = ScopedParameter(unit, params[1].m_Span, "U");
        return params;
    };

    // Implicit Eq<Self>.
    auto implicitParams = k_MakeTwoParams(std::nullopt);
    {
        const TypeParameters k_Scope(program, implicitParams);
        Require(!Rejects(program, unit, implicitParams, BoundSite::Function), "implicit Eq with Order rejected");
    }
    // Explicit Eq<T> (self parameter).
    auto selfParams = k_MakeTwoParams(Type{"T"});
    {
        const TypeParameters k_Scope(program, selfParams);
        Require(!Rejects(program, unit, selfParams, BoundSite::Function), "explicit Eq<T> with Order rejected");
    }
    // Distinct type parameter Eq<U>.
    auto otherParam = k_MakeTwoParams(Type{"U"});
    {
        const TypeParameters k_Scope(program, otherParam);
        Require(Rejects(program, unit, otherParam, BoundSite::Function) &&
                    unit.m_Source->m_Diagnostics.back().m_Code == "E0101",
                "distinct Eq<U> with Order accepted");
    }
    // Distinct concrete type Eq<u32>.
    auto concreteParam = k_MakeTwoParams(Type{"u32"});
    {
        const TypeParameters k_Scope(program, concreteParam);
        Require(Rejects(program, unit, concreteParam, BoundSite::Function) &&
                    unit.m_Source->m_Diagnostics.back().m_Code == "E0101",
                "distinct Eq<u32> with Order accepted");
    }
}
void TestDeepAcyclicBoundExpansion()
{
    std::string src = "interface I0 {}\n";
    for (size_t i = 1; i <= 33; ++i)
    {
        src += "interface I" + std::to_string(i) + ": I" + std::to_string(i - 1) + " {}\n";
    }
    auto program = Testing::CheckModule(src);
    auto& unit = *program.m_Units.front();
    auto params = Parameters(unit, {"I33"});
    ResolveBounds(program, unit, params, BoundSite::Function);
    Require(params[0].m_Interfaces.size() == 34, "ResolveBounds truncated 33-level acyclic chain");
}
void TestSelfInFnPointerParams()
{
    // CR-171: Self in fn-pointer parameters and results is rewritten to owner type.
    const auto k_Program = Testing::CheckModule(R"(
struct Wrap<T> { value: T; }
struct Pair<A, B> { a: A; b: B; }
fn Pair.apply(cb: fn(Self, &Self, Wrap<Self>): Self, extra: i32): i32 { return extra; }
)");
    const auto& unit = *k_Program.m_Units.front();
    const Function* apply = nullptr;
    for (const auto& fn : unit.m_Module.m_Functions)
    {
        if (fn.m_Name == "Pair.apply")
        {
            apply = &fn;
            break;
        }
    }
    Require(apply != nullptr && apply->m_Parameters.size() == 3, "Pair.apply missing");
    const Type& cb = apply->m_Parameters[1].m_Type;
    Require(cb.FnPointer() && cb.m_Params && cb.m_Params->size() == 3 && cb.m_Element != nullptr,
            "cb lost function pointer shape");
    Require(cb.m_Name.Str().find("Self") == std::string::npos, "cb name retained bare Self");
    Require((*cb.m_Params)[0].m_Name.Str().find("Pair<") != std::string::npos, "cb param 0 kept Self");
    Require((*cb.m_Params)[1].m_Form == Type::Form::SharedReference &&
                (*cb.m_Params)[1].m_Element->m_Name.Str().find("Pair<") != std::string::npos,
            "cb param 1 kept Self");
    Require((*cb.m_Params)[2].m_Name.Str().find("Wrap") != std::string::npos &&
                (*cb.m_Params)[2].m_Name.Str().find("Pair<") != std::string::npos &&
                (*cb.m_Params)[2].m_Name.Str().find("Self") == std::string::npos,
            "cb nested param kept Self");
    Require(cb.m_Element->m_Name.Str().find("Pair<") != std::string::npos, "cb result kept Self");
    Require(apply->m_Parameters[2].m_Type.m_Name == "i32", "unrelated parameter mutated");
}
void TestSelfStaticCallExplicitMethodArgs()
{
    // U-018: Self.make<U>(...) retains both owner and method type arguments.
    const auto k_Program = Testing::CheckModule(R"(
struct Boxed<A: Copy> { v: A; }
fn Boxed::tag<U>(u: U): i32 { return 1; }
fn Boxed::make<U>(v: A, u: U): Boxed<A> { return Self { v: v }; }
fn Boxed.via_explicit<U>(u: U): Boxed<A> { return Self::make<U>(self.v, u); }
fn Boxed.via_implicit<U>(u: U): Boxed<A> { return Self::make(self.v, u); }
fn Boxed::via_static<U>(u: U): i32 { return Self::tag<U>(u); }
fn go(): i32 {
    let b1: Boxed<i32> = Boxed<i32> { v: 10 };
    let c1: Boxed<i32> = b1.via_explicit<bool>(true);
    let d1: Boxed<i32> = b1.via_implicit<bool>(false);
    let b2: Boxed<u64> = Boxed<u64> { v: 20 };
    let c2: Boxed<u64> = b2.via_explicit<i32>(5);
    return Boxed<i32>::via_static<bool>(true) + Boxed<u64>::via_static<i32>(7);
}
)");
    const auto& unit = *k_Program.m_Units.front();
    bool sawExplicit = false;
    bool sawImplicit = false;
    for (const auto& fn : unit.m_Module.m_Functions)
    {
        if (fn.m_Name == "Boxed.via_explicit")
        {
            const Expr* call = fn.m_Body->m_Statements.at(0)->m_Expr.Get();
            sawExplicit = call && call->m_Text == "Boxed.make" && call->m_OwnerTypeArgs &&
                          call->m_OwnerTypeArgs->size() == 1 && call->m_TypeArgs && call->m_TypeArgs->size() == 1 &&
                          !call->m_TypeArgsOnType;
        }
        else if (fn.m_Name == "Boxed.via_implicit")
        {
            const Expr* call = fn.m_Body->m_Statements.at(0)->m_Expr.Get();
            sawImplicit = call && call->m_Text == "Boxed.make" && !call->m_OwnerTypeArgs && call->m_TypeArgs &&
                          call->m_TypeArgs->size() == 1 && call->m_TypeArgsOnType;
        }
    }
    Require(sawExplicit && sawImplicit, "Self.make<U> / Self.make argument lists mismatch");
}
void TestConstGenericSignAndWidth()
{
    // CR-172: negative named consts keep sign under unary minus; signed min overflow diagnoses E0102.
    const auto k_NegOk = Testing::CheckModule(R"(
struct C32<const N: i32> {}
const NEG: i32 = -5;
const POS: i32 = 5;
fn f(a: C32<-NEG>, b: C32<-POS>, c: C32<-5>, d: C32<NEG>) {}
)");
    const auto* fnNeg = &k_NegOk.m_Units.front()->m_Module.m_Functions.front();
    Require(fnNeg->m_Parameters[0].m_Type.m_Name.Str().find("<5>") != std::string::npos &&
                fnNeg->m_Parameters[1].m_Type.m_Name.Str().find("<-5>") != std::string::npos &&
                fnNeg->m_Parameters[2].m_Type.m_Name.Str().find("<-5>") != std::string::npos &&
                fnNeg->m_Parameters[3].m_Type.m_Name.Str().find("<-5>") != std::string::npos,
            "unary minus on negative/positive const folded wrong value");

    const auto k_MinI8Overflow = Testing::CheckModule(R"(
struct CI8<const N: i8> {}
const MIN8: i8 = -128;
fn bad(a: CI8<-MIN8>) {}
)",
                                                      true);
    Require(k_MinI8Overflow.m_Units.front()->m_Source->m_Diagnostics[0].m_Code == "E0102",
            "minus i8 min did not report E0102");

    const auto k_MinI128Overflow = Testing::CheckModule(R"(
struct CI128<const N: i128> {}
const MIN128: i128 = -170141183460469231731687303715884105728;
fn bad(a: CI128<-MIN128>) {}
)",
                                                        true);
    Require(k_MinI128Overflow.m_Units.front()->m_Source->m_Diagnostics[0].m_Code == "E0102",
            "minus i128 min did not report E0102");

    // CR-173: u128 accepts >= 2^64 while u64 rejects it; array lengths keep E0501 limit.
    (void)Testing::CheckModule(R"(
struct CU128<const N: u128> {}
fn ok(a: CU128<18446744073709551616>, b: CU128<340282366920938463463374607431768211455>) {}
)");
    const auto k_U64TooBig = Testing::CheckModule(R"(
struct CU64<const N: u64> {}
fn bad(a: CU64<18446744073709551616>) {}
)",
                                                  true);
    Require(k_U64TooBig.m_Units.front()->m_Source->m_Diagnostics[0].m_Code == "E0102",
            "u64 accepted 2^64 or gave wrong code");

    (void)Testing::CheckModule(R"(
struct CI8<const N: i8> {}
fn ok(a: CI8<-128>, b: CI8<127>) {}
)");
    const auto k_I8Low = Testing::CheckModule(R"(
struct CI8<const N: i8> {}
fn bad(a: CI8<-129>) {}
)",
                                              true);
    Require(k_I8Low.m_Units.front()->m_Source->m_Diagnostics[0].m_Code == "E0102", "i8 accepted -129");

    const auto k_ArrTooBig = Testing::CheckModule("fn bad(a: u8[18446744073709551616]) {}", true);
    Require(k_ArrTooBig.m_Units.front()->m_Source->m_Diagnostics[0].m_Code == "E0501",
            "array length lost 2^64 - 1 limit");
}
void TestReferenceForwardingSelfAndParents()
{
    // CR-174 & CR-176: nested Self (Wrap<Self>) and inherited mut/Self requirements block &T forwarding.
    auto program = Testing::CheckModule(R"(
struct Wrap<T> { v: T; }
interface ReadOnly { fn tag(): i32; }
interface RetSelf { fn dup(): Self; }
interface RetWrapSelf { fn wrap(): Wrap<Self>; }
interface MutParent { mut fn bump(); }
interface ChildMut: MutParent { fn tag(): i32; }
interface ChildRetSelf: RetSelf { fn tag(): i32; }
interface ChildReadOnly: ReadOnly { fn extra(): i32; }
struct S: ReadOnly, RetSelf, RetWrapSelf, MutParent, ChildMut, ChildRetSelf, ChildReadOnly { v: i32; }
fn S.tag(): i32 { return self.v; }
fn S.extra(): i32 { return self.v; }
mut fn S.bump() {}
fn S.dup(): Self { return Self { v: self.v }; }
fn S.wrap(): Wrap<Self> { return Wrap<Self> { v: Self { v: self.v } }; }
)");
    const auto& unit = *program.m_Units.front();
    const auto k_FindIface = [&](const char* name) -> const Interface*
    {
        for (const auto& i : unit.m_Module.m_Interfaces)
        {
            if (i.m_Name == name)
            {
                return &i;
            }
        }
        return nullptr;
    };
    const Type k_RefS = Type::Compose(Type::Form::SharedReference, program.m_Structures->at("test.S")->m_Type);
    Require(SatisfiesInterface(program, k_RefS, k_FindIface("ReadOnly")), "ReadOnly did not forward through &S");
    Require(SatisfiesInterface(program, k_RefS, k_FindIface("ChildReadOnly")),
            "ChildReadOnly did not forward through &S");
    Require(!SatisfiesInterface(program, k_RefS, k_FindIface("RetSelf")), "RetSelf forwarded through &S");
    Require(!SatisfiesInterface(program, k_RefS, k_FindIface("RetWrapSelf")), "Wrap<Self> return forwarded through &S");
    Require(!SatisfiesInterface(program, k_RefS, k_FindIface("ChildMut")),
            "child inheriting &mut Self forwarded through &S");
    Require(!SatisfiesInterface(program, k_RefS, k_FindIface("ChildRetSelf")),
            "child inheriting Self-returning method forwarded through &S");
}
void TestNonEqNominalInterfaceArgs()
{
    // CR-175: non-Eq nominal instances must match interface argument vectors.
    auto fixed = Testing::CheckModule(R"(
interface Scale<Rhs = Self> { fn scale(r: Rhs): i32; }
struct Vec<T>: Scale<i32> { x: T; }
fn Vec.scale(r: i32): i32 { return r; }
fn use32<U: Scale<i32>>(u: &U): i32 { return u.scale(2); }
fn go(v: &Vec<f32>): i32 { return use32(v); }
)");
    const auto& fixedIfaces = fixed.m_Units.front()->m_Module.m_Interfaces;
    const Interface* scale = &fixedIfaces.at(0);
    const Type k_VecF32 = *fixed.m_Units.front()->m_Module.m_Functions.back().m_Parameters.at(0).m_Type.m_Element;
    Require(SatisfiesBound(fixed, k_VecF32, scale, {Type{"i32"}}), "Vec<f32> lost Scale<i32>");
    Require(!SatisfiesBound(fixed, k_VecF32, scale, {Type{"i64"}}), "Vec<f32> falsely matched Scale<i64>");

    auto templated = Testing::CheckModule(R"(
interface Scale<Rhs = Self> { fn scale(r: Rhs): i32; }
struct Boxed<T>: Scale<T> { x: T; }
fn Boxed.scale(r: T): i32 { return 1; }
fn use32<U: Scale<i32>>(u: &U): i32 { return u.scale(2); }
fn go(b: &Boxed<i32>): i32 { return use32(b); }
)");
    const Interface* scaleT = &templated.m_Units.front()->m_Module.m_Interfaces.at(0);
    const Type k_BoxedI32 = *templated.m_Units.front()->m_Module.m_Functions.back().m_Parameters.at(0).m_Type.m_Element;
    Require(SatisfiesBound(templated, k_BoxedI32, scaleT, {Type{"i32"}}), "Boxed<i32> lost Scale<i32>");
    Require(!SatisfiesBound(templated, k_BoxedI32, scaleT, {Type{"i64"}}), "Boxed<i32> falsely matched Scale<i64>");
}
void TestNoDropLateDestructorOrder()
{
    // CR-177: NoDrop-only bounds defer until drop state settles regardless of declaration order.
    const auto k_LateFirst = Testing::CheckModule(R"(
struct HoldNoDrop<T: NoDrop> { x: T; }
struct Late { h: HoldNoDrop<Inner>; }
struct Inner { d: HasDrop; }
struct HasDrop { v: i32; }
drop fn HasDrop(self: &mut HasDrop) {}
)",
                                                  true);
    const auto k_DropFirst = Testing::CheckModule(R"(
struct HasDrop { v: i32; }
drop fn HasDrop(self: &mut HasDrop) {}
struct Inner { d: HasDrop; }
struct Late { h: HoldNoDrop<Inner>; }
struct HoldNoDrop<T: NoDrop> { x: T; }
)",
                                                  true);
    Require(k_LateFirst.m_Units.front()->m_Source->m_Diagnostics[0].m_Code == "E0102" &&
                k_DropFirst.m_Units.front()->m_Source->m_Diagnostics[0].m_Code == "E0102",
            "NoDrop bound behaved differently across declaration orders");
}
void TestNoDropMutableRef()
{
    // CR-182: generic &mut T satisfies NoDrop while owning wrappers do not.
    const auto k_Program = Testing::CheckModule("fn f<T>() {}");
    const auto& unit = *k_Program.m_Units.front();
    const Type k_ParamT = ScopedParameter(unit, {0, 1}, "T");
    const Type k_MutRefT = Type::Compose(Type::Form::MutableReference, k_ParamT);
    const Type k_OptMutRefT = Type::Compose(Type::Form::Optional, k_MutRefT);
    const Type k_OwnT = Type::Compose(Type::Form::Owner, k_ParamT);
    const Type k_OwnI32 = Type::Compose(Type::Form::Owner, Type{"i32"});
    Type dropStruct{"DropStruct"};
    dropStruct.m_Traits = std::make_shared<TypeTraits>();
    dropStruct.m_Traits->m_Cleanup = true;
    const Type k_MutRefDrop = Type::Compose(Type::Form::MutableReference, dropStruct);
    Require(SatisfiesNoDrop(k_MutRefT, nullptr), "&mut T failed NoDrop");
    Require(SatisfiesNoDrop(k_OptMutRefT, nullptr), "(&mut T)? failed NoDrop");
    Require(SatisfiesNoDrop(k_MutRefDrop, nullptr), "&mut DropStruct failed NoDrop");
    Require(!SatisfiesNoDrop(k_ParamT, nullptr), "unconstrained T passed NoDrop");
    Require(!SatisfiesNoDrop(k_OwnT, nullptr), "own T passed NoDrop");
    Require(!SatisfiesNoDrop(k_OwnI32, nullptr), "own i32 passed NoDrop");

    (void)Testing::CheckModule(R"(
fn take<ref U: NoDrop>(u: U) {}
fn f<T>(r: &mut T) { take(r); }
)");
    const auto k_RejectOwn = Testing::CheckModule(R"(
struct OwnWrap<T> { v: own T; }
fn take<U: NoDrop>(u: U) {}
fn g<T>(w: OwnWrap<T>) { take(w); }
)",
                                                  true);
    Require(k_RejectOwn.m_Units.front()->m_Source->m_Diagnostics[0].m_Code == "E0102",
            "owning wrapper passed NoDrop bound");
}
void TestParameterScopeIsolation()
{
    // U-020: nested T scopes must not inherit bounds across distinct parameter scopes.
    auto program = Testing::CheckModule("interface BoundA {} interface BoundB {}");
    auto& unit = *program.m_Units.front();
    const Interface* boundA = &unit.m_Module.m_Interfaces.at(0);
    const Interface* boundB = &unit.m_Module.m_Interfaces.at(1);

    GenericParam outerT;
    outerT.m_Name = "T";
    outerT.m_Span = {0, 1};
    outerT.m_Type = ScopedParameter(unit, outerT.m_Span, "T");
    outerT.m_Interfaces.emplace_back(&unit, boundA);
    outerT.m_InterfaceArgs.emplace_back();

    GenericParam innerT;
    innerT.m_Name = "T";
    innerT.m_Span = {2, 3};
    innerT.m_Type = ScopedParameter(unit, innerT.m_Span, "T");
    innerT.m_Interfaces.emplace_back(&unit, boundB);
    innerT.m_InterfaceArgs.emplace_back();

    const std::vector<GenericParam> k_InnerScope{innerT};
    const TypeParameters k_Guard(program, k_InnerScope);
    Require(!SatisfiesInterface(program, outerT.m_Type, boundB),
            "outer T inherited inner BoundB in SatisfiesInterface");
    Require(!SatisfiesBound(program, outerT.m_Type, boundB, {}), "outer T inherited inner BoundB in SatisfiesBound");
    Require(SatisfiesInterface(program, innerT.m_Type, boundB), "inner T failed its own BoundB");

    Type syntheticT{"T"};
    syntheticT.m_Form = Type::Form::Parameter;
    Require(SatisfiesInterface(program, syntheticT, boundB), "unscoped synthetic T stopped matching");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    Agni::TestLocalBounds();
    Agni::TestDeclaredBounds();
    Agni::TestClosureBounds();
    Agni::TestAsyncProjections();
    Agni::TestOrderExplicitSelfEq();
    Agni::TestDeepAcyclicBoundExpansion();
    Agni::TestSelfInFnPointerParams();
    Agni::TestSelfStaticCallExplicitMethodArgs();
    Agni::TestConstGenericSignAndWidth();
    Agni::TestReferenceForwardingSelfAndParents();
    Agni::TestNonEqNominalInterfaceArgs();
    Agni::TestNoDropLateDestructorOrder();
    Agni::TestNoDropMutableRef();
    Agni::TestParameterScopeIsolation();
    return 0;
}
