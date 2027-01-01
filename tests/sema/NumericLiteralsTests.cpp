#include <bit>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "CheckedModule.hpp"
#include "ConstEval.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "sema/const_eval/Internal.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{

using Testing::CheckModule;
using Testing::Require;
using Testing::Returned;

void Integer(std::string_view body, Wide value)
{
    const auto k_Program = CheckModule(body);
    const auto& returned = Returned(k_Program);
    Require(returned.m_Constant && *returned.m_Constant == value, "integer value changed");
}

void Floating(std::string_view body, double value)
{
    const auto k_Program = CheckModule(body);
    const auto& returned = Returned(k_Program);
    Require(returned.m_FloatingConstant == value, "literal was not rounded to its destination format");
}

void OutOfRange(std::string_view body, std::string_view message, size_t start, size_t end)
{
    const auto k_Program = CheckModule(body, true);
    const auto& error = k_Program.m_Units[0]->m_Source->m_Diagnostics.at(0);
    Require(error.m_Code == "E0501" && error.m_Message == message && error.m_Span.m_Start == start &&
                error.m_Span.m_End == end,
            "out-of-range diagnostic changed");
}

void Alternatives(std::string_view literal, std::initializer_list<std::string_view> expected)
{
    const auto k_Program = CheckModule(
        "enum A {t{v:f16}} enum B {t{v:f64}} fn f():A fails B{return .t{v:" + std::string(literal) + "};} fn main(){}",
        true);
    const Diagnostic& error = k_Program.m_Units[0]->m_Source->m_Diagnostics.at(0);
    if (!error.m_Facts)
    {
        Testing::Fail("silent payload probe changed diagnostics");
    }
    Require(error.m_Code == "E0102" && error.m_Facts->m_Rule == "result.constructor" &&
                error.m_Facts->m_Reviews.size() == expected.size(),
            "silent payload probe changed diagnostics");
    size_t i = 0;
    for (const auto k_Name : expected)
    {
        Require(error.m_Facts->m_Reviews.at(i++).m_Title == "Wrap in '" + std::string(k_Name) + "(...)'",
                "payload candidate order changed");
    }
}

void TestNumbers()
{
    Integer("fn f():i8{return -128;}", -128);
    Integer("fn f():u8{return 0xff;}", 255);
    Integer("fn f():u16{return 0b1010_1100;}", 172);
    OutOfRange("fn f():i8{return 0xff;}", "integer literal is outside the range of i8", 30, 34);
    OutOfRange("fn f():u8{return -128;}", "integer literal is outside the range of u8", 31, 34);
    Floating("fn f():f16{return 65519;}", 65504);
    Floating("fn f():bf16{return 65520;}", 65536);
    Floating("fn f():f16{return 0b1010_1100;}", 172);
    Floating("fn f():f32{return 0x1000001;}", 16777216);
    // The decimal immediately above each midpoint rounds to the midpoint as
    // a double. The target format still needs the larger of the two neighbors.
    Floating("fn f():f16{return 1.00048828125;}", 1.0);
    Floating("fn f():f16{return 1.00048828125000000001;}", 1.0009765625);
    Floating("fn f():bf16{return 1.00390625000000000001;}", 1.0078125);
    Floating("fn f():f64{return 1e-999;}", 0.0);
    OutOfRange("fn f():f16{return 65520;}", "floating literal is out of range for f16", 31, 36);
    OutOfRange("fn f():f64{return 1e999;}", "floating literal is out of range", 31, 36);
    Alternatives("65519", {"ok", "err"});
    Alternatives("65520", {"err"});
    Alternatives("0xfff0", {"err"});
    Alternatives("1e999", {});
}

auto MakeIntConst(Wide value, const Type& type) -> E
{
    auto expr = MakeExpr();
    expr->m_Kind = Expr::Kind::Integer;
    expr->m_Type = type;
    expr->m_Constant = value;
    return expr;
}

auto MakeLocal(int symbol, const Type& type, std::string name = "x") -> E
{
    auto expr = MakeExpr();
    expr->m_Kind = Expr::Kind::Name;
    expr->m_Symbol = symbol;
    expr->m_Text = std::move(name);
    expr->m_Type = type;
    return expr;
}

auto EvalF32Bits(Wide value) -> std::optional<uint32_t>
{
    auto castExpr = MakeExpr();
    castExpr->m_Kind = Expr::Kind::Cast;
    castExpr->m_Type = Type{"f32"};
    castExpr->m_Args.push_back(MakeIntConst(value, Type{"u128"}));
    const ConstEval::Outcome k_Outcome = ConstEval::Expression(*castExpr,
                                                               [](const Expr&) -> const Function*
                                                               {
                                                                   return nullptr;
                                                               });
    if (!k_Outcome.m_Value || !k_Outcome.m_Error.empty())
    {
        return std::nullopt;
    }
    const float k_Result = static_cast<float>(ConstEval::FloatValue(*k_Outcome.m_Value));
    return std::bit_cast<uint32_t>(k_Result);
}

void TestConstEvalCr043TopLevelFrame()
{
    const auto k_NoResolve = [](const Expr&) -> const Function*
    {
        return nullptr;
    };
    const Type k_I64{"i64"};
    const Type k_OptI64 = Type::Compose(Type::Form::Optional, k_I64);

    // Optional `if let` binding at top level in Expression.
    auto optMatch = MakeExpr();
    optMatch->m_Kind = Expr::Kind::Match;
    optMatch->m_Text = "if let";
    optMatch->m_Type = k_I64;
    auto someExpr = MakeExpr();
    someExpr->m_Kind = Expr::Kind::Present;
    someExpr->m_Type = k_OptI64;
    someExpr->m_Args.push_back(MakeIntConst(42, k_I64));
    optMatch->m_Args.push_back(std::move(someExpr));

    auto thenArm = MakeMatchArm();
    thenArm->m_Symbols.push_back(7);
    thenArm->m_Expr = MakeLocal(7, k_I64);
    auto elseArm = MakeMatchArm();
    elseArm->m_Wildcard = true;
    elseArm->m_Expr = MakeIntConst(-1, k_I64);
    optMatch->m_Arms.push_back(std::move(thenArm));
    optMatch->m_Arms.push_back(std::move(elseArm));

    const auto k_OptOut = ConstEval::Expression(*optMatch, k_NoResolve);
    Require(k_OptOut.m_Error.empty() && k_OptOut.m_Value && *k_OptOut.m_Value == 42,
            "CR-043: top-level optional if-let binding failed");

    // Following fresh Expression must NOT observe symbol 7.
    const auto k_LeakRead = MakeLocal(7, k_I64);
    const auto k_LeakOut = ConstEval::Expression(*k_LeakRead, k_NoResolve);
    Require(!k_LeakOut.m_Error.empty(), "CR-043: top-level binding leaked into next Expression");

    // Enum payload `match` binding at top level in ExpressionIn.
    auto enumMatch = MakeExpr();
    enumMatch->m_Kind = Expr::Kind::Match;
    enumMatch->m_Type = k_I64;
    auto variantExpr = MakeExpr();
    variantExpr->m_Kind = Expr::Kind::Variant;
    variantExpr->m_Symbol = 1;
    variantExpr->m_Type = Type{"PairEnum"};
    variantExpr->m_FieldIndices.push_back(0);
    variantExpr->m_Args.push_back(MakeIntConst(99, k_I64));
    enumMatch->m_Args.push_back(std::move(variantExpr));

    auto payloadArm = MakeMatchArm();
    payloadArm->m_VariantIndex = 1;
    payloadArm->m_Symbols.push_back(9);
    payloadArm->m_FieldIndices.push_back(0);
    payloadArm->m_Expr = MakeLocal(9, k_I64);
    enumMatch->m_Arms.push_back(std::move(payloadArm));

    const ConstEval::Generics k_Generics;
    const Function k_DummyFn;
    const auto k_EnumOut = ConstEval::ExpressionIn(*enumMatch, k_NoResolve, k_Generics, k_DummyFn, {});
    Require(k_EnumOut.m_Error.empty() && k_EnumOut.m_Value && *k_EnumOut.m_Value == 99,
            "CR-043: top-level enum payload binding in ExpressionIn failed");

    const auto k_EnumLeak = MakeLocal(9, k_I64);
    const auto k_EnumLeakOut = ConstEval::ExpressionIn(*k_EnumLeak, k_NoResolve, k_Generics, k_DummyFn, {});
    Require(!k_EnumLeakOut.m_Error.empty(), "CR-043: ExpressionIn binding leaked into next ExpressionIn");
}

void TestConstEvalCr044StringCopyBudget()
{
    const auto k_NoResolve = [](const Expr&) -> const Function*
    {
        return nullptr;
    };
    ConstEval::Internal::Machine machine{k_NoResolve};
    ConstEval::Value shortText;
    shortText.m_Text = "hello";
    const auto k_ShortCopy = machine.Copied(shortText, {});
    Require(!machine.Failed() && k_ShortCopy.m_Text == "hello" && machine.m_Steps == 5,
            "CR-044: short string copy should charge its byte length");

    // Repeated copies of a long string must exhaust the step budget before allocating.
    ConstEval::Value longText;
    longText.m_Text = std::string(400'000, 'a');
    const uint64_t k_Before = machine.m_Steps;
    const auto k_Copy1 = machine.Copied(longText, {});
    Require(!machine.Failed() && k_Copy1.m_Text && k_Copy1.m_Text->size() == 400'000 &&
                machine.m_Steps == k_Before + 400'000,
            "CR-044: first long string copy did not charge exact length");
    const auto k_Copy2 = machine.Copied(longText, {});
    Require(!machine.Failed() && k_Copy2.m_Text && k_Copy2.m_Text->size() == 400'000,
            "CR-044: second long string copy should still fit in budget");
    const auto k_Copy3 = machine.Copied(longText, {});
    Require(machine.Failed() && !k_Copy3.m_Text, "CR-044: third long string copy should fail budget before allocating");
}

void TestConstEvalCr045ExactIntToFloat()
{
    const UnsignedWide k_P63 = UnsignedWide{1} << 63U;
    const UnsignedWide k_P39 = UnsignedWide{1} << 39U;
    const UnsignedWide k_P40 = UnsignedWide{1} << 40U;
    const UnsignedWide k_P127 = UnsignedWide{1} << 127U;
    const UnsignedWide k_P128 = UnsignedWide{1} << 128U;
    const UnsignedWide k_P103 = UnsignedWide{1} << 103U;

    const auto k_DoubleRoundedProbe = static_cast<Wide>(k_P63 + k_P39 + UnsignedWide{1});
    const auto k_ProbeBits = EvalF32Bits(k_DoubleRoundedProbe);
    Require(k_ProbeBits && *k_ProbeBits == 0x5f000001U, "CR-045: 2^63 + 2^39 + 1 must round once to f32 0x5f000001");

    const auto k_NegProbeBits = EvalF32Bits(-k_DoubleRoundedProbe);
    Require(k_NegProbeBits && *k_NegProbeBits == 0xdf000001U,
            "CR-045: -(2^63 + 2^39 + 1) must round once to f32 0xdf000001");

    // Ties-to-even at 2^63 + 2^39 (lower even -> 0x5f000000) and +2^40 (lower odd -> 0x5f000002).
    const auto k_TieEven = EvalF32Bits(static_cast<Wide>(k_P63 + k_P39));
    Require(k_TieEven && *k_TieEven == 0x5f000000U, "CR-045: tie-to-even down failed");
    const auto k_TieOdd = EvalF32Bits(static_cast<Wide>(k_P63 + k_P40 + k_P39));
    Require(k_TieOdd && *k_TieOdd == 0x5f000002U, "CR-045: tie-to-even up failed");

    // Ties-to-even at 2^24 boundary (would be broken by round-to-odd PortableWide::operator float).
    const auto k_Tie24Even = EvalF32Bits(static_cast<Wide>((UnsignedWide{1} << 24U) + UnsignedWide{1}));
    Require(k_Tie24Even && *k_Tie24Even == 0x4b800000U, "CR-045: 2^24 + 1 must tie-to-even down");
    const auto k_Tie24Odd = EvalF32Bits(static_cast<Wide>((UnsignedWide{1} << 24U) + UnsignedWide{3}));
    Require(k_Tie24Odd && *k_Tie24Odd == 0x4b800002U, "CR-045: 2^24 + 3 must tie-to-even up");

    // i64 / u64 / i128 / u128 extrema.
    const auto k_I64Max = EvalF32Bits(static_cast<Wide>(std::numeric_limits<int64_t>::max()));
    Require(k_I64Max && *k_I64Max == std::bit_cast<uint32_t>(static_cast<float>(std::numeric_limits<int64_t>::max())),
            "CR-045: INT64_MAX mismatch");
    const auto k_I64Min = EvalF32Bits(static_cast<Wide>(std::numeric_limits<int64_t>::min()));
    Require(k_I64Min && *k_I64Min == std::bit_cast<uint32_t>(static_cast<float>(std::numeric_limits<int64_t>::min())),
            "CR-045: INT64_MIN mismatch");
    const auto k_U64Max = EvalF32Bits(static_cast<Wide>(std::numeric_limits<uint64_t>::max()));
    Require(k_U64Max && *k_U64Max == std::bit_cast<uint32_t>(static_cast<float>(std::numeric_limits<uint64_t>::max())),
            "CR-045: UINT64_MAX mismatch");
    const auto k_I128Max = EvalF32Bits(static_cast<Wide>(k_P127 - UnsignedWide{1}));
    Require(k_I128Max && *k_I128Max == 0x7f000000U, "CR-045: I128_MAX mismatch");
    const auto k_I128Min = EvalF32Bits(-static_cast<Wide>(k_P127));
    Require(k_I128Min && *k_I128Min == 0xff000000U, "CR-045: I128_MIN mismatch");
    const auto k_FltMaxInt = EvalF32Bits(static_cast<Wide>(k_P128 - k_P103 - UnsignedWide{1}));
    Require(k_FltMaxInt && *k_FltMaxInt == 0x7f7fffffU, "CR-045: 2^128 - 2^103 - 1 must be FLT_MAX");
    Require(!EvalF32Bits(static_cast<Wide>(k_P128 - k_P103)).has_value(), "CR-045: 2^128 - 2^103 must overflow f32");
    Require(!EvalF32Bits(static_cast<Wide>(k_P128 - UnsignedWide{1})).has_value(),
            "CR-045: U128_MAX must overflow f32");

    auto u128ToF64 = MakeExpr();
    u128ToF64->m_Kind = Expr::Kind::Cast;
    u128ToF64->m_Type = Type{"f64"};
    u128ToF64->m_Args.push_back(MakeIntConst(static_cast<Wide>(k_P128 - UnsignedWide{1}), Type{"u128"}));
    const auto k_F64Out = ConstEval::Expression(*u128ToF64,
                                                [](const Expr&) -> const Function*
                                                {
                                                    return nullptr;
                                                });
    Require(k_F64Out.m_Error.empty() && k_F64Out.m_Value &&
                std::bit_cast<uint64_t>(ConstEval::FloatValue(*k_F64Out.m_Value)) == 0x47f0000000000000ULL,
            "CR-045: U128_MAX -> f64 must be 2^128");
}

void TestConstEvalCr046StableAssignPlace()
{
    const Type k_I64{"i64"};
    const Type k_Arr3 = Type::Array(k_I64, 3);

    // Helper fn body:
    // var a = [1, 2, 3]; var calls = 0;
    // a[match 0 { 0 => if true { calls = calls + 1; 1 } }] =
    //     match 0 { 0 => if true { a = [10, 20, 30]; 99 } };
    // return a[0]*10000 + a[1]*100 + a[2] + calls*1000000;
    // Expected: a == [10, 99, 30], calls == 1 -> 109930 + 1000000 = 1109930.
    Function fn;
    fn.m_Name = "assign_replace";
    fn.m_Result = k_I64;
    auto body = MakeStmt();
    body->m_Kind = Stmt::Kind::Block;

    auto initArr = MakeStmt();
    initArr->m_Kind = Stmt::Kind::Binding;
    initArr->m_Symbol = 1;
    auto arrLit = MakeExpr();
    arrLit->m_Kind = Expr::Kind::ArrayLiteral;
    arrLit->m_Type = k_Arr3;
    arrLit->m_Args.push_back(MakeIntConst(1, k_I64));
    arrLit->m_Args.push_back(MakeIntConst(2, k_I64));
    arrLit->m_Args.push_back(MakeIntConst(3, k_I64));
    initArr->m_Expr = std::move(arrLit);
    body->m_Statements.push_back(std::move(initArr));

    auto initCalls = MakeStmt();
    initCalls->m_Kind = Stmt::Kind::Binding;
    initCalls->m_Symbol = 2;
    initCalls->m_Expr = MakeIntConst(0, k_I64);
    body->m_Statements.push_back(std::move(initCalls));

    const auto k_MakeIncCalls = [&]() -> E
    {
        auto m = MakeExpr();
        m->m_Kind = Expr::Kind::Match;
        m->m_Type = k_I64;
        m->m_Args.push_back(MakeIntConst(0, k_I64));
        auto arm = MakeMatchArm();
        arm->m_Wildcard = true;
        auto armBody = MakeStmt();
        armBody->m_Kind = Stmt::Kind::Block;
        auto inc = MakeStmt();
        inc->m_Kind = Stmt::Kind::Assign;
        inc->m_Place = MakeLocal(2, k_I64, "calls");
        auto add = MakeExpr();
        add->m_Kind = Expr::Kind::Binary;
        add->m_Text = "+";
        add->m_Type = k_I64;
        add->m_Args.push_back(MakeLocal(2, k_I64, "calls"));
        add->m_Args.push_back(MakeIntConst(1, k_I64));
        inc->m_Expr = std::move(add);
        armBody->m_Statements.push_back(std::move(inc));
        arm->m_Body = std::move(armBody);
        arm->m_Expr = MakeIntConst(1, k_I64);
        m->m_Arms.push_back(std::move(arm));
        return m;
    };

    const auto k_MakeReplaceExpr = [&](Wide replacement) -> E
    {
        auto m = MakeExpr();
        m->m_Kind = Expr::Kind::Match;
        m->m_Type = k_I64;
        m->m_Args.push_back(MakeIntConst(0, k_I64));
        auto arm = MakeMatchArm();
        arm->m_Wildcard = true;
        auto armBody = MakeStmt();
        armBody->m_Kind = Stmt::Kind::Block;
        auto repl = MakeStmt();
        repl->m_Kind = Stmt::Kind::Assign;
        repl->m_Place = MakeLocal(1, k_Arr3, "a");
        auto newArr = MakeExpr();
        newArr->m_Kind = Expr::Kind::ArrayLiteral;
        newArr->m_Type = k_Arr3;
        newArr->m_Args.push_back(MakeIntConst(10, k_I64));
        newArr->m_Args.push_back(MakeIntConst(20, k_I64));
        newArr->m_Args.push_back(MakeIntConst(30, k_I64));
        repl->m_Expr = std::move(newArr);
        armBody->m_Statements.push_back(std::move(repl));
        arm->m_Body = std::move(armBody);
        arm->m_Expr = MakeIntConst(replacement, k_I64);
        m->m_Arms.push_back(std::move(arm));
        return m;
    };

    const auto k_MakeIndex = [&](Wide idx) -> E
    {
        auto ix = MakeExpr();
        ix->m_Kind = Expr::Kind::Index;
        ix->m_Type = k_I64;
        ix->m_Args.push_back(MakeLocal(1, k_Arr3, "a"));
        ix->m_Args.push_back(MakeIntConst(idx, k_I64));
        return ix;
    };

    auto assign = MakeStmt();
    assign->m_Kind = Stmt::Kind::Assign;
    auto targetIdx = MakeExpr();
    targetIdx->m_Kind = Expr::Kind::Index;
    targetIdx->m_Type = k_I64;
    targetIdx->m_Args.push_back(MakeLocal(1, k_Arr3, "a"));
    targetIdx->m_Args.push_back(k_MakeIncCalls());
    assign->m_Place = std::move(targetIdx);
    assign->m_Expr = k_MakeReplaceExpr(99);
    body->m_Statements.push_back(std::move(assign));

    // Compound assignment `a[1] += match { a = [10, 20, 30]; 5 }` with PlaceValue evaluated
    // after replacement: reads live a[1] (20) + 5 = 25 (no dangling element pointer).
    auto compound = MakeStmt();
    compound->m_Kind = Stmt::Kind::Assign;
    compound->m_Place = k_MakeIndex(1);
    auto addPlace = MakeExpr();
    addPlace->m_Kind = Expr::Kind::Binary;
    addPlace->m_Text = "+";
    addPlace->m_Type = k_I64;
    auto pv = MakeExpr();
    pv->m_Kind = Expr::Kind::PlaceValue;
    pv->m_Type = k_I64;
    addPlace->m_Args.push_back(k_MakeReplaceExpr(5));
    addPlace->m_Args.push_back(std::move(pv));
    compound->m_Expr = std::move(addPlace);
    body->m_Statements.push_back(std::move(compound));

    const auto k_MakeMul = [&](E lhs, Wide k) -> E
    {
        auto b = MakeExpr();
        b->m_Kind = Expr::Kind::Binary;
        b->m_Text = "*";
        b->m_Type = k_I64;
        b->m_Args.push_back(std::move(lhs));
        b->m_Args.push_back(MakeIntConst(k, k_I64));
        return b;
    };
    const auto k_MakeAdd = [&](E lhs, E rhs) -> E
    {
        auto b = MakeExpr();
        b->m_Kind = Expr::Kind::Binary;
        b->m_Text = "+";
        b->m_Type = k_I64;
        b->m_Args.push_back(std::move(lhs));
        b->m_Args.push_back(std::move(rhs));
        return b;
    };
    auto ret = MakeStmt();
    ret->m_Kind = Stmt::Kind::Return;
    E sum = k_MakeAdd(k_MakeMul(k_MakeIndex(0), 10000), k_MakeMul(k_MakeIndex(1), 100));
    sum = k_MakeAdd(std::move(sum), k_MakeIndex(2));
    sum = k_MakeAdd(std::move(sum), k_MakeMul(MakeLocal(2, k_I64, "calls"), 1000000));
    ret->m_Expr = std::move(sum);
    body->m_Statements.push_back(std::move(ret));
    fn.m_Body = std::move(body);

    const auto k_Out = ConstEval::Call(fn, {},
                                       [](const Expr&) -> const Function*
                                       {
                                           return nullptr;
                                       });
    // First assign writes a = [10, 99, 30], calls = 1; compound replaces a = [10, 20, 30] and
    // reads live a[1] (20) + 5 = 25 -> [10, 25, 30], packed as 1_102_530.
    Require(k_Out.m_Error.empty() && k_Out.m_Value && *k_Out.m_Value == 1102530,
            "CR-046: assign/compound through replaced aggregate failed or replayed index");
}

void TestConstEvalCr047GenericArrayRepeat()
{
    const Type k_U8{"u8"};
    GenericParam gp;
    gp.m_Name = "N";
    gp.m_ConstType = Type{"usize"};

    Function fn;
    fn.m_Name = "zeros";
    fn.m_Generics.push_back(gp);

    const auto k_LenExpr = std::make_shared<Expr>();
    k_LenExpr->m_Kind = Expr::Kind::Name;
    k_LenExpr->m_Text = "N";
    Type placeholder = Type::Array(k_U8, 1, "N");
    placeholder.m_LengthExpr = k_LenExpr;
    fn.m_Result = placeholder;

    auto body = MakeStmt();
    body->m_Kind = Stmt::Kind::Block;
    auto ret = MakeStmt();
    ret->m_Kind = Stmt::Kind::Return;
    auto rep = MakeExpr();
    rep->m_Kind = Expr::Kind::ArrayRepeat;
    rep->m_Type = placeholder;
    rep->m_Args.push_back(MakeIntConst(0, k_U8));
    ret->m_Expr = std::move(rep);
    body->m_Statements.push_back(std::move(ret));
    fn.m_Body = std::move(body);

    ConstEval::Generics generics;
    generics.m_Substitute = [](const Function&, const std::vector<Type>& args, const Type& t) -> Type
    {
        if (t.m_Form == Type::Form::Array && t.m_LengthExpr && !args.empty())
        {
            const uint64_t k_N = std::stoull(args[0].m_Name.Str());
            return Type::Array(*t.m_Element, k_N);
        }
        return t;
    };

    for (const uint64_t k_N : {uint64_t{0}, uint64_t{1}, uint64_t{4}})
    {
        const auto k_Out = ConstEval::Call(fn, {},
                                           [](const Expr&) -> const Function*
                                           {
                                               return nullptr;
                                           },
                                           &generics, {Type{std::to_string(k_N)}});
        Require(k_Out.m_Error.empty() && k_Out.m_Full && k_Out.m_Full->m_Parts.size() == k_N,
                "CR-047: generic ArrayRepeat returned wrong length");
        if (k_Out.m_Full)
        {
            for (const auto& elem : k_Out.m_Full->m_Parts)
            {
                Require(elem.m_Bits == 0, "CR-047: generic ArrayRepeat element value mismatch");
            }
        }
    }

    // Without substitution, unresolved placeholder must fail instead of returning 1 element.
    const ConstEval::Generics k_NoSub;
    const auto k_Bad = ConstEval::Call(fn, {},
                                       [](const Expr&) -> const Function*
                                       {
                                           return nullptr;
                                       },
                                       &k_NoSub, {Type{"4"}});
    Require(!k_Bad.m_Error.empty(), "CR-047: unresolved ArrayRepeat length must fail");
}

void TestConstEvalCr048FieldLoopShadowing()
{
    const Program k_Prog;
    Structure rec;
    rec.m_Name = "Holder";
    Field field;
    field.m_Name = "b";
    field.m_Type = Type{"u8"};
    rec.m_Fields.push_back(field);

    const Type k_I64{"i64"};
    GenericParam gpT;
    gpT.m_Name = "T";

    // Generic callee: size_of<T>()
    Function sizeOfFn;
    sizeOfFn.m_Name = "size_of_t";
    sizeOfFn.m_Generics.push_back(gpT);
    sizeOfFn.m_Result = k_I64;
    {
        auto b = MakeStmt();
        b->m_Kind = Stmt::Kind::Block;
        auto r = MakeStmt();
        r->m_Kind = Stmt::Kind::Return;
        auto q = MakeExpr();
        q->m_Kind = Expr::Kind::PointerMethod;
        q->m_LayoutQuery = true;
        q->m_Text = "size_of";
        q->m_Type = k_I64;
        Type paramT{"T"};
        paramT.m_Form = Type::Form::Parameter;
        q->m_CastType = paramT;
        r->m_Expr = std::move(q);
        b->m_Statements.push_back(std::move(r));
        sizeOfFn.m_Body = std::move(b);
    }

    // Failing generic callee: div by zero after receiving T = u64.
    Function failFn;
    failFn.m_Name = "fail_t";
    failFn.m_Generics.push_back(gpT);
    failFn.m_Result = k_I64;
    {
        auto b = MakeStmt();
        b->m_Kind = Stmt::Kind::Block;
        auto r = MakeStmt();
        r->m_Kind = Stmt::Kind::Return;
        auto div = MakeExpr();
        div->m_Kind = Expr::Kind::Binary;
        div->m_Text = "/";
        div->m_Type = k_I64;
        div->m_Args.push_back(MakeIntConst(1, k_I64));
        div->m_Args.push_back(MakeIntConst(0, k_I64));
        r->m_Expr = std::move(div);
        b->m_Statements.push_back(std::move(r));
        failFn.m_Body = std::move(b);
    }

    ConstEval::Generics generics;
    generics.m_Program = &k_Prog;
    generics.m_Substitute = [](const Function& f, const std::vector<Type>& args, const Type& t) -> Type
    {
        if (t.m_Form == Type::Form::Parameter)
        {
            for (size_t i = 0; i < f.m_Generics.size() && i < args.size(); ++i)
            {
                if (f.m_Generics[i].m_Name == t.m_Name)
                {
                    return args[i];
                }
            }
        }
        return t;
    };
    generics.m_Layout = [](const std::string&, const Type& t) -> std::optional<Wide>
    {
        if (t.m_Name == "u8")
        {
            return Wide{1};
        }
        if (t.m_Name == "u64")
        {
            return Wide{8};
        }
        return std::nullopt;
    };

    const auto k_Resolve = [&](const Expr& call) -> const Function*
    {
        if (call.m_Text == "size_of_t")
        {
            return &sizeOfFn;
        }
        if (call.m_Text == "fail_t")
        {
            return &failFn;
        }
        return nullptr;
    };

    ConstEval::Internal::Machine machine{k_Resolve};
    machine.m_Generics = &generics;
    ConstEval::Internal::Machine::MetaScope scope;
    scope.m_Kind = ConstEval::Internal::Machine::MetaScope::Kind::StructField;
    scope.m_ParamName = "T";
    scope.m_FieldType = Type{"u8"};
    scope.m_Structure = &rec;
    machine.m_MetaScopes.push_back(scope);

    // Callee must see u64 (8), NOT caller field-loop binding u8 (1).
    const auto k_CalleeVal = machine.Invoke(sizeOfFn, {}, {}, {Type{"u64"}});
    Require(!machine.Failed() && k_CalleeVal.m_Bits == 8, "CR-048: caller field-loop T overrode callee T");

    Type paramT{"T"};
    paramT.m_Form = Type::Form::Parameter;
    Require(machine.Concrete(paramT).m_Name == "u8", "CR-048: caller field-loop T not restored after success");

    // Verify restoration after callee failure too.
    (void)machine.Invoke(failFn, {}, {}, {Type{"u64"}});
    Require(machine.Failed(), "CR-048: fail_t should fail");
    Require(machine.m_MetaScopes.size() == 1 && machine.Concrete(paramT).m_Name == "u8",
            "CR-048: caller field-loop T not restored after failure");
}

void TestConstEvalCr049SubsetCheckOperands()
{
    const auto k_NoResolve = [](const Expr&) -> const Function*
    {
        return nullptr;
    };
    const Type k_I64{"i64"};
    for (const std::string_view k_Op : {"enum_from_raw", "distinct_repr"})
    {
        Function badFn;
        badFn.m_Name = "bad";
        badFn.m_Result = k_I64;
        auto badBody = MakeStmt();
        badBody->m_Kind = Stmt::Kind::Block;
        auto badRet = MakeStmt();
        badRet->m_Kind = Stmt::Kind::Return;
        auto pm = MakeExpr();
        pm->m_Kind = Expr::Kind::PointerMethod;
        pm->m_Text = std::string(k_Op);
        pm->m_Type = k_I64;
        auto nonConstCall = MakeExpr();
        nonConstCall->m_Kind = Expr::Kind::Call;
        nonConstCall->m_Text = "runtime_fn";
        nonConstCall->m_Type = k_I64;
        pm->m_Args.push_back(std::move(nonConstCall));
        badRet->m_Expr = std::move(pm);
        badBody->m_Statements.push_back(std::move(badRet));
        badFn.m_Body = std::move(badBody);
        Require(ConstEval::RefusedConstruct(badFn, k_NoResolve).has_value(),
                "CR-049: non-const call inside enum_from_raw/distinct_repr must be refused");

        Function okFn;
        okFn.m_Name = "ok";
        okFn.m_Result = k_I64;
        auto okBody = MakeStmt();
        okBody->m_Kind = Stmt::Kind::Block;
        auto okRet = MakeStmt();
        okRet->m_Kind = Stmt::Kind::Return;
        auto okPm = MakeExpr();
        okPm->m_Kind = Expr::Kind::PointerMethod;
        okPm->m_Text = std::string(k_Op);
        okPm->m_Type = k_I64;
        okPm->m_Args.push_back(MakeIntConst(1, k_I64));
        okRet->m_Expr = std::move(okPm);
        okBody->m_Statements.push_back(std::move(okRet));
        okFn.m_Body = std::move(okBody);
        Require(!ConstEval::RefusedConstruct(okFn, k_NoResolve).has_value(),
                "CR-049: literal inside enum_from_raw/distinct_repr must be accepted");
    }
}

void TestConstEvalCr050IntegerMatchBudget()
{
    const auto k_NoResolve = [](const Expr&) -> const Function*
    {
        return nullptr;
    };
    const Type k_I64{"i64"};
    const auto k_BuildMatch = [&](Wide scrutinee) -> E
    {
        auto m = MakeExpr();
        m->m_Kind = Expr::Kind::Match;
        m->m_Type = k_I64;
        m->m_Args.push_back(MakeIntConst(scrutinee, k_I64));
        auto arm = MakeMatchArm();
        for (Wide i = 0; i < 100; ++i)
        {
            MatchValuePattern pat;
            pat.m_Low = MakeIntConst(i, k_I64);
            pat.m_High = MakeIntConst(i, k_I64);
            arm->m_Values.push_back(std::move(pat));
        }
        arm->m_Expr = MakeIntConst(1, k_I64);
        m->m_Arms.push_back(std::move(arm));
        return m;
    };

    const auto k_FirstExpr = k_BuildMatch(0);
    ConstEval::Internal::Machine firstMachine{k_NoResolve};
    (void)firstMachine.Eval(*k_FirstExpr);
    Require(!firstMachine.Failed(), "CR-050: first-hit match failed");

    const auto k_LastExpr = k_BuildMatch(99);
    ConstEval::Internal::Machine lastMachine{k_NoResolve};
    (void)lastMachine.Eval(*k_LastExpr);
    Require(!lastMachine.Failed(), "CR-050: last-hit match failed");
    Require(lastMachine.m_Steps > firstMachine.m_Steps && (lastMachine.m_Steps - firstMachine.m_Steps) == 99,
            "CR-050: integer match comparisons must charge exact executed steps");

    // Near the step budget boundary: first-hit succeeds, last-hit exceeds budget.
    ConstEval::Internal::Machine nearFirst{k_NoResolve};
    nearFirst.m_Steps = ConstEval::k_StepBudget - 50;
    (void)nearFirst.Eval(*k_FirstExpr);
    Require(!nearFirst.Failed(), "CR-050: first-hit near budget must succeed");

    ConstEval::Internal::Machine nearLast{k_NoResolve};
    nearLast.m_Steps = ConstEval::k_StepBudget - 50;
    (void)nearLast.Eval(*k_LastExpr);
    Require(nearLast.Failed(), "CR-050: last-hit near budget must fail step budget");
}

} // namespace
} // namespace Agni

auto main() -> int
{
    Agni::TestNumbers();
    Agni::TestConstEvalCr043TopLevelFrame();
    Agni::TestConstEvalCr044StringCopyBudget();
    Agni::TestConstEvalCr045ExactIntToFloat();
    Agni::TestConstEvalCr046StableAssignPlace();
    Agni::TestConstEvalCr047GenericArrayRepeat();
    Agni::TestConstEvalCr048FieldLoopShadowing();
    Agni::TestConstEvalCr049SubsetCheckOperands();
    Agni::TestConstEvalCr050IntegerMatchBudget();
    return 0;
}
