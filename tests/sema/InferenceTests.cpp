#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "CheckedModule.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LanguageMode.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/generics/Bindings.hpp"
#include "sema/inference/Evidence.hpp"
#include "sema/inference/Explain.hpp"
#include "sema/inference/NumericPolicy.hpp"
#include "sema/inference/Obligations.hpp"
#include "sema/inference/SlotIndex.hpp"
#include "sema/inference/Unify.hpp"
#include "sema/inference/WorkBudget.hpp"
#include "source/Span.hpp"

namespace Agni
{
namespace
{

using Testing::Require;

auto MakeParam(const std::string& name, const std::string& scope = {}) -> GenericParam
{
    GenericParam gp;
    gp.m_Name = name;
    gp.m_Type = Type{name};
    gp.m_Type.m_Form = Type::Form::Parameter;
    if (!scope.empty())
    {
        gp.m_Type.m_ParameterScope = CompactString(scope);
    }
    return gp;
}

auto MakeSharedRef(Type elem) -> Type
{
    Type t;
    t.m_Form = Type::Form::SharedReference;
    t.m_Element = std::make_shared<Type>(std::move(elem));
    return t;
}

auto MakeMutRef(Type elem) -> Type
{
    Type t;
    t.m_Form = Type::Form::MutableReference;
    t.m_Element = std::make_shared<Type>(std::move(elem));
    return t;
}

auto MakeArray(Type elem, uint64_t len) -> Type
{
    Type t;
    t.m_Form = Type::Form::Array;
    t.m_Element = std::make_shared<Type>(std::move(elem));
    t.m_Length = len;
    return t;
}

void TestSlotIndex()
{
    Function fn;
    fn.m_Name = "apply";
    fn.m_OwnerGenerics = 1;
    fn.m_Generics.push_back(MakeParam("OwnerT"));
    fn.m_Generics.push_back(MakeParam("A"));
    fn.m_Generics.push_back(MakeParam("$Fn0"));
    fn.m_Generics.push_back(MakeParam("B"));
    fn.m_Generics.push_back(MakeParam("$Fn1"));

    Require(!IsSyntheticFnSlot(fn.m_Generics[0]), "OwnerT is not synthetic");
    Require(!IsSyntheticFnSlot(fn.m_Generics[1]), "A is not synthetic");
    Require(IsSyntheticFnSlot(fn.m_Generics[2]), "$Fn0 is synthetic");
    Require(!IsSyntheticFnSlot(fn.m_Generics[3]), "B is not synthetic");
    Require(IsSyntheticFnSlot(fn.m_Generics[4]), "$Fn1 is synthetic");

    const GenericSlotPlan k_OnType = BuildGenericSlotPlan(fn, true);
    Require(k_OnType.m_FirstSlot == 0 && k_OnType.m_AllCount == 1 && k_OnType.m_VisibleCount == 1,
            "onType plan counts mismatch");
    Require(k_OnType.m_VisibleSlots.size() == 1 && k_OnType.m_VisibleSlots[0] == 0, "onType visible slots mismatch");

    const GenericSlotPlan k_OnFn = BuildGenericSlotPlan(fn, false);
    Require(k_OnFn.m_FirstSlot == 1 && k_OnFn.m_AllCount == 4 && k_OnFn.m_VisibleCount == 2,
            "onFn plan counts mismatch");
    Require(k_OnFn.m_VisibleSlots.size() == 2 && k_OnFn.m_VisibleSlots[0] == 1 && k_OnFn.m_VisibleSlots[1] == 3,
            "onFn visible slots must skip $Fn*");

    const auto k_AllExact = MapWrittenTypeArgs(k_OnFn, 4, false);
    Require(k_AllExact.has_value() && k_AllExact->size() == 4 && (*k_AllExact)[0] == 1 && (*k_AllExact)[3] == 4,
            "all-slot exact map failed");

    const auto k_VisibleExact = MapWrittenTypeArgs(k_OnFn, 2, false);
    Require(k_VisibleExact.has_value() && k_VisibleExact->size() == 2 && (*k_VisibleExact)[0] == 1 &&
                (*k_VisibleExact)[1] == 3,
            "visible-slot exact map failed");

    const auto k_PrefixRejected = MapWrittenTypeArgs(k_OnFn, 1, false);
    Require(!k_PrefixRejected.has_value(), "prefix must be rejected when allowPrefix is false");

    const auto k_PrefixAllowed = MapWrittenTypeArgs(k_OnFn, 1, true);
    Require(k_PrefixAllowed.has_value() && k_PrefixAllowed->size() == 1 && (*k_PrefixAllowed)[0] == 1,
            "prefix must map first visible slot when allowPrefix is true");

    const auto k_TooMany = MapWrittenTypeArgs(k_OnFn, 5, true);
    Require(!k_TooMany.has_value(), "excess written type args must be rejected");
}

void TestUnifyAndOccurs()
{
    const Program k_Program;
    Function fn;
    fn.m_Name = "combine";
    fn.m_Generics.push_back(MakeParam("T", "scope_a"));
    fn.m_Generics.push_back(MakeParam("U", "scope_a"));
    const Type k_T = fn.m_Generics[0].m_Type;
    const Type k_U = fn.m_Generics[1].m_Type;

    const UnifyHooks k_Hooks{k_Program, {}, {}, {}};

    // Binding + reborrow (`&T` matches `&mut i32`) + evidence provenance.
    {
        Bindings bound(2);
        InferenceEvidence evidence;
        evidence.m_SubjectName = "combine";
        const EvidenceOrigin k_Arg0{EvidenceKind::Argument, Span{1, 4}, {}, 0, true};
        Require(UnifyTypes(k_Hooks, fn, MakeSharedRef(k_T), MakeMutRef(Type{"i32"}), bound, &evidence, &k_Arg0),
                "&T must unify with &mut i32");
        const auto& bound0 = bound[0];
        Require(bound0.has_value() && *bound0 == Type{"i32"}, "T must bind to i32");
        Require(evidence.SlotOrigin(0) != nullptr && evidence.SlotOrigin(0)->m_Kind == EvidenceKind::Argument &&
                    evidence.SlotOrigin(0)->m_HasArgIndex && evidence.SlotOrigin(0)->m_ArgIndex == 0,
                "first origin must be recorded on slot 0");

        // Conflict: second argument supplies `f64` for `T`.
        const EvidenceOrigin k_Arg1{EvidenceKind::Argument, Span{6, 9}, {}, 1, true};
        Require(!UnifyTypes(k_Hooks, fn, k_T, Type{"f64"}, bound, &evidence, &k_Arg1), "T conflict must fail");
        const auto& conflict = evidence.m_Conflict;
        Require(conflict.has_value(), "conflict must be recorded in evidence");
        if (!conflict.has_value())
        {
            return;
        }
        Require(conflict->m_ParamName == "T" && conflict->m_First == Type{"i32"} && conflict->m_Second == Type{"f64"},
                "conflict types mismatch");
        Require(conflict->m_FirstOrigin.m_ArgIndex == 0 && conflict->m_SecondOrigin.m_ArgIndex == 1,
                "conflict origins mismatch");
    }

    // OccursInType: direct, nested, transitive through bindings, and paramScope filtering.
    {
        Bindings bound(2);
        Require(OccursInType(k_Program, fn, 0, k_T, bound, "scope_a"), "direct occurs check must hit");
        Require(!OccursInType(k_Program, fn, 0, k_T, bound, "other_scope"), "mismatched paramScope must not hit");
        Require(OccursInType(k_Program, fn, 0, MakeArray(MakeSharedRef(k_T), 4), bound),
                "nested occurs check must hit");
        Require(!OccursInType(k_Program, fn, 0, k_U, bound), "unrelated parameter must not hit");

        // Transitive occurs: U -> &T.
        bound[1] = MakeSharedRef(k_T);
        Require(OccursInType(k_Program, fn, 0, k_U, bound), "transitive occurs check through bound U must hit");
    }

    // UnifyTypes with occursCheck rejects infinite self-reference `T = &T`.
    {
        Bindings bound(2);
        InferenceEvidence evidence;
        const EvidenceOrigin k_Origin{EvidenceKind::Argument, Span{10, 15}, {}, 0, true};
        Require(!UnifyTypes(k_Hooks, fn, k_T, MakeSharedRef(k_T), bound, &evidence, &k_Origin, nullptr, nullptr, true),
                "occursCheck must reject T = &T");
        Require(!bound[0].has_value(), "rejected occurs-check binding must not be committed");
        Require(evidence.m_Conflict.has_value(), "occursCheck failure must record conflict evidence");
    }

    // Budget exhaustion stops unification cleanly.
    {
        Bindings bound(2);
        InferenceStats stats;
        InferenceLimits limits;
        limits.m_MaxNodes = 0;
        Require(!UnifyTypes(k_Hooks, fn, k_T, Type{"i32"}, bound, nullptr, nullptr, &stats, &limits),
                "zero node budget must fail unification");
    }
}

void TestObligationQueue()
{
    ObligationQueue queue;
    InferenceStats stats;
    const InferenceLimits k_Limits;

    const auto k_Ob0 = queue.Add(ObligationKind::DeferredCall, Span{1, 2}, {}, 10, &stats, &k_Limits);
    const auto k_Ob1 = queue.Add(ObligationKind::DeferredClosure, Span{3, 4}, {7, 3, 7}, 20, &stats, &k_Limits);
    const auto k_Ob2 = queue.Add(ObligationKind::DeferredNumeric, Span{5, 6}, {3, 9}, 30, &stats, &k_Limits);
    Require(k_Ob0.has_value() && k_Ob1.has_value() && k_Ob2.has_value(), "adding obligations failed");
    if (!k_Ob0.has_value() || !k_Ob1.has_value() || !k_Ob2.has_value())
    {
        return;
    }
    Require(queue.PendingCount() == 3, "pending count mismatch");

    // Immediate-ready obligation drains first.
    const auto k_InitReady = queue.TakeReady();
    Require(k_InitReady.size() == 1 && k_InitReady[0] == *k_Ob0, "immediate-ready obligation order mismatch");
    queue.Complete(*k_Ob0);
    Require(queue.PendingCount() == 2, "pending count after complete mismatch");

    // Deterministic wake order: slot 3 wakes ob1 then ob2 (ascending ObligationId).
    const ObligationQueue::Mark k_Mark = queue.TakeMark();
    queue.WakeSlot(3);
    const auto k_Woken = queue.TakeReady();
    Require(k_Woken.size() == 2 && k_Woken[0] == *k_Ob1 && k_Woken[1] == *k_Ob2, "wake order must be ascending id");

    // Requeue ob1 on slot 11 and add ob3 after mark, then rollback.
    Require(queue.Requeue(*k_Ob1, {11}, &stats, &k_Limits), "requeue failed");
    const auto k_Ob3 = queue.Add(ObligationKind::DeferredContextual, Span{7, 8}, {11}, 40, &stats, &k_Limits);
    Require(k_Ob3.has_value() && queue.PendingCount() == 3, "post-mark add failed");
    if (!k_Ob3.has_value())
    {
        return;
    }
    queue.Complete(*k_Ob2);
    Require(queue.PendingCount() == 2, "post-mark complete failed");

    queue.Rollback(k_Mark);
    Require(queue.PendingCount() == 2, "rollback must restore pending count");
    Require(queue.Get(*k_Ob3) == nullptr, "rollback must discard obligations added after mark");
    const Obligation* ob2 = queue.Get(*k_Ob2);
    Require(ob2 != nullptr && !ob2->m_Done, "rollback must restore completed obligation");

    // Slot 11 subscription from rolled-back ob1/ob3 must be gone.
    queue.WakeSlot(11);
    Require(queue.TakeReady().empty(), "rolled-back slot 11 must not wake any obligation");

    // Slot 3 must still wake ob1 and ob2 deterministically after rollback.
    queue.WakeSlot(3);
    const auto k_WokenAgain = queue.TakeReady();
    Require(k_WokenAgain.size() == 2 && k_WokenAgain[0] == *k_Ob1 && k_WokenAgain[1] == *k_Ob2,
            "post-rollback wake order mismatch");

    // Pending obligation limit is enforced.
    InferenceLimits tinyLimits;
    tinyLimits.m_MaxPendingObligations = 2;
    Require(!queue.Add(ObligationKind::DeferredCall, Span{9, 10}, {1}, 50, &stats, &tinyLimits).has_value(),
            "pending obligation cap must reject excess Add");
}

void TestNumericPolicy()
{
    const Program k_Program;

    Require(DefaultIntType() == Type{"i32"}, "default int type must be i32");
    Require(DefaultFloatType() == Type{"f64"}, "default float type must be f64");
    Require(DefaultNumericType(NumericCategory::Integer) == Type{"i32"}, "default integer category mismatch");
    Require(DefaultNumericType(NumericCategory::Float) == Type{"f64"}, "default float category mismatch");

    Expr intLit;
    intLit.m_Kind = Expr::Kind::Integer;
    intLit.m_Text = "128";
    intLit.m_Span = Span{0, 3};

    Expr floatLit;
    floatLit.m_Kind = Expr::Kind::Float;
    floatLit.m_Text = "65520";
    floatLit.m_Span = Span{0, 5};

    Expr negInt;
    negInt.m_Kind = Expr::Kind::Unary;
    negInt.m_Text = "-";
    AstPtr<Expr> negChild = MakeExpr();
    negChild->m_Kind = Expr::Kind::Integer;
    negChild->m_Text = "128";
    negChild->m_Span = Span{1, 4};
    negInt.m_Args.push_back(std::move(negChild));

    Expr nameExpr;
    nameExpr.m_Kind = Expr::Kind::Name;
    nameExpr.m_Text = "x";

    Require(LiteralCategory(intLit) == NumericCategory::Integer, "int literal category mismatch");
    Require(LiteralCategory(floatLit) == NumericCategory::Float, "float literal category mismatch");
    Require(LiteralCategory(negInt) == NumericCategory::Integer, "unary minus int literal category mismatch");
    Require(!LiteralCategory(nameExpr).has_value(), "non-literal must have no numeric category");

    // Fits / overflow checks (negative -128 fits i8, +128 overflows i8; 65520 overflows f16).
    Require(CheckLiteralFits(k_Program, intLit, Type{"i8"}, true, nullptr), "-128 must fit i8");
    Require(!CheckLiteralFits(k_Program, intLit, Type{"i8"}, false, nullptr), "128 must overflow i8");
    Require(CheckLiteralFits(k_Program, intLit, Type{"u8"}, false, nullptr), "128 must fit u8");
    Require(!CheckLiteralFits(k_Program, intLit, Type{"u8"}, true, nullptr), "-128 must overflow u8");
    Require(!CheckLiteralFits(k_Program, floatLit, Type{"f16"}, false, nullptr), "65520 must overflow f16");

    const std::string k_IntDiag = FormatNumericRangeDiagnostic(k_Program, NumericCategory::Integer, Type{"i8"}, "128");
    Require(k_IntDiag == "integer literal '128' is outside the range of i8", "integer range diagnostic mismatch");

    const std::string k_IntNoText = FormatNumericRangeDiagnostic(k_Program, NumericCategory::Integer, Type{"u8"});
    Require(k_IntNoText == "integer literal is outside the range of u8", "integer diagnostic without text mismatch");

    const std::string k_FloatDiag =
        FormatNumericRangeDiagnostic(k_Program, NumericCategory::Float, Type{"f16"}, "65520");
    Require(k_FloatDiag == "floating literal '65520' is out of range for f16", "float range diagnostic mismatch");
}

void TestExplainSanitization()
{
    const Program k_Program;

    const std::string k_Sanitized = SanitizeDisplayType("Map<$Fn0, $closure_42>");
    Require(k_Sanitized.find("$Fn") == std::string::npos && k_Sanitized.find("$closure") == std::string::npos,
            "SanitizeDisplayType must scrub $Fn* and $closure*");
    Require(k_Sanitized == "Map<<callable>, <closure>>", "SanitizeDisplayType output mismatch");

    InferenceEvidence evidence;
    evidence.m_SubjectName = "apply_$Fn9";
    evidence.RecordSlot(0, "T", Type{"$closure_7"}, EvidenceOrigin{EvidenceKind::Argument, Span{0, 1}, {}, 0, true});
    evidence.RecordSlot(1, "$Fn0", Type{"i32"}, EvidenceOrigin{EvidenceKind::Argument, Span{2, 3}, {}, 1, true});

    const std::string k_Unresolved = ExplainUnresolvedSlot(k_Program, evidence, "U");
    Require(k_Unresolved.find("$Fn") == std::string::npos && k_Unresolved.find("$closure") == std::string::npos,
            "ExplainUnresolvedSlot must not leak synthetic identifiers");
    Require(k_Unresolved.find("T = <closure>") != std::string::npos,
            "ExplainUnresolvedSlot must include sanitized inferred context");

    evidence.RecordConflict("T", Type{"$Fn2"}, EvidenceOrigin{EvidenceKind::Argument, Span{0, 1}, {}, 0, true},
                            Type{"$closure_3"}, EvidenceOrigin{EvidenceKind::ExpectedResult, Span{4, 5}, {}, 0, false});
    const std::string k_Conflict = ExplainTypeConflict(k_Program, evidence);
    Require(k_Conflict.find("$Fn") == std::string::npos && k_Conflict.find("$closure") == std::string::npos,
            "ExplainTypeConflict must not leak synthetic identifiers");
    Require(k_Conflict.find("argument 1") != std::string::npos &&
                k_Conflict.find("expected result type") != std::string::npos,
            "ExplainTypeConflict must include origin clauses");

    evidence.RecordBudgetExceeded("node limit reached");
    const std::string k_Budget = ExplainBudgetExceeded(evidence);
    Require(k_Budget.find("$Fn") == std::string::npos && k_Budget.find("node limit reached") != std::string::npos,
            "ExplainBudgetExceeded output mismatch");
}

void TestLanguageMode()
{
    Require(k_DefaultLanguageMode == LanguageMode::Beta2026, "default LanguageMode must be Beta2026");
    Require(LanguageModeName(LanguageMode::Legacy) == "legacy", "Legacy name mismatch");
    Require(LanguageModeName(LanguageMode::Beta2026) == "2026", "Beta2026 name mismatch");

    Require(ParseLanguageMode("legacy") == LanguageMode::Legacy, "parse legacy failed");
    Require(ParseLanguageMode("0.9") == LanguageMode::Legacy, "parse 0.9 failed");
    Require(ParseLanguageMode("2026") == LanguageMode::Beta2026, "parse 2026 failed");
    Require(ParseLanguageMode("beta2026") == LanguageMode::Beta2026, "parse beta2026 failed");
    Require(!ParseLanguageMode("").has_value(), "empty language mode must fail");
    Require(!ParseLanguageMode("2025").has_value(), "invalid language mode must fail");
}

} // namespace
} // namespace Agni

auto main() -> int
{
    Agni::TestSlotIndex();
    Agni::TestUnifyAndOccurs();
    Agni::TestObligationQueue();
    Agni::TestNumericPolicy();
    Agni::TestExplainSanitization();
    Agni::TestLanguageMode();
    return 0;
}
