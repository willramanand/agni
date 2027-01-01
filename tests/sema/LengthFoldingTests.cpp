#include "sema/types/LengthFolding.hpp"

#include <string>
#include <utility>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/Bindings.hpp"
#include "sema/generics/ConstArguments.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/Substitution.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
auto Leaf(Expr::Kind kind, std::string text) -> E
{
    auto expr = MakeExpr();
    expr->m_Kind = kind;
    expr->m_Text = std::move(text);
    expr->m_Span = {0, 1};
    return expr;
}
auto Binary(E left, std::string op, E right) -> E
{
    auto expr = Leaf(Expr::Kind::Binary, std::move(op));
    expr->m_Args.push_back(std::move(left));
    expr->m_Args.push_back(std::move(right));
    return expr;
}
void TestArithmetic()
{
    auto program = Testing::CheckModule("");
    auto& unit = *program.m_Units.front();
    const auto k_Valid = Binary(Leaf(Expr::Kind::Integer, "0x1_0"), "*", Leaf(Expr::Kind::Integer, "0b10"));
    const size_t k_ValidBefore = unit.m_Source->m_Diagnostics.size();
    ClearThreadBail();
    Require(FoldLength(program, unit, *k_Valid, nullptr) == 32 && CurrentThreadBail() == ThreadBailKind::None &&
                unit.m_Source->m_Diagnostics.size() == k_ValidBefore,
            "binary and hex literal folding changed");
    const auto k_Reject = [&](E expr, const char* code)
    {
        unit.m_Source->m_Diagnostics.clear();
        ClearThreadBail();
        FoldLength(program, unit, *expr, nullptr);
        const bool k_Stopped = CurrentThreadBail() == ThreadBailKind::Stop;
        ClearThreadBail();
        Require(k_Stopped && unit.m_Source->m_Diagnostics.size() == 1 &&
                    unit.m_Source->m_Diagnostics.front().m_Code == code,
                "wrong length diagnostic");
    };
    k_Reject(Leaf(Expr::Kind::Integer, "1__2"), "E0003");
    k_Reject(Leaf(Expr::Kind::Integer, "18446744073709551616"), "E0501");
    k_Reject(Leaf(Expr::Kind::Integer, "9223372036854775808"), "E0002");
    k_Reject(Binary(Leaf(Expr::Kind::Integer, "3"), "/", Leaf(Expr::Kind::Integer, "0")), "E0501");
    k_Reject(Binary(Leaf(Expr::Kind::Integer, "1"), "-", Leaf(Expr::Kind::Integer, "2")), "E0501");
    // Reverse order proves no case depends on an earlier failure's diagnostic.
    k_Reject(Binary(Leaf(Expr::Kind::Integer, "1"), "-", Leaf(Expr::Kind::Integer, "2")), "E0501");
    k_Reject(Binary(Leaf(Expr::Kind::Integer, "3"), "/", Leaf(Expr::Kind::Integer, "0")), "E0501");
    k_Reject(Leaf(Expr::Kind::Integer, "9223372036854775808"), "E0002");
    k_Reject(Leaf(Expr::Kind::Integer, "18446744073709551616"), "E0501");
    k_Reject(Leaf(Expr::Kind::Integer, "1__2"), "E0003");
    unit.m_Source->m_Diagnostics.clear();
    ClearThreadBail();
    Require(FoldLength(program, unit, *k_Valid, nullptr) == 32 && CurrentThreadBail() == ThreadBailKind::None &&
                unit.m_Source->m_Diagnostics.empty(),
            "a failed fold poisoned subsequent work");
}
void TestSubstitution()
{
    auto program = Testing::CheckModule("");
    auto& unit = *program.m_Units.front();
    Function function;
    auto& param = function.m_Generics.emplace_back();
    param.m_Name = "N";
    param.m_ConstType = Type{"u32"};
    param.m_Type = ScopedParameter(unit, {0, 1}, "N");
    Type array;
    {
        AstArena arena;
        const AstArenaScope k_Active(&arena);
        const TypeParameters k_Params(program, function);
        const auto k_Count = Binary(Leaf(Expr::Kind::Name, "N"), "-", Leaf(Expr::Kind::Integer, "2"));
        array = ResolveArrayType(program, unit, Type{"u8"}, *k_Count, nullptr);
        Require(g_CurrentAstArena == &arena && array.m_LengthExpr && array.m_Length == 1,
                "parametric fold lost active arena or placeholder");
    }
    Require(CanonicalLengthText(*array.m_LengthExpr) == "(N - 2)", "retained expression depended on a released arena");
    Bindings args(1);
    const auto k_Pending = SubstituteGeneric(program, function, array, args);
    Require(k_Pending.m_LengthExpr && CanonicalLengthText(*k_Pending.m_LengthExpr) == "(N - 2)",
            "unbound parameter was folded");
    args[0] = Type{"7"};
    const auto k_Concrete = SubstituteGeneric(program, function, array, args);
    Require(!k_Concrete.m_LengthExpr && k_Concrete.m_Length == 5 && k_Concrete.m_Element->m_Name == "u8",
            "partial substitution lost array length");
    const auto k_FinalType = SubstituteTypeParams(program, function.m_Generics, {Type{"9"}}, array);
    Require(!k_FinalType.m_LengthExpr && k_FinalType.m_Length == 7, "full substitution missed the length binding");
    args[0] = Type{"1"};
    unit.m_Source->m_Diagnostics.clear();
    ClearThreadBail();
    SubstituteGeneric(program, function, array, args);
    const bool k_Rejected = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Rejected && unit.m_Source->m_Diagnostics.size() == 1 &&
                unit.m_Source->m_Diagnostics.front().m_Code == "E0501",
            "negative instantiated array size accepted");
}
void TestConstRange()
{
    Source source;
    source.m_Text = "N";
    GenericParam p;
    p.m_Name = "N";
    p.m_ConstType = Type{"i8"};
    Require(ConstArgRangeCheck(source, p, "Box", -128, {0, 1}).m_Name == "-128" &&
                ConstArgRangeCheck(source, p, "Box", 127, {0, 1}).m_Name == "127" && source.m_Diagnostics.empty(),
            "signed const boundaries changed");
    const size_t k_Before = source.m_Diagnostics.size();
    ClearThreadBail();
    ConstArgRangeCheck(source, p, "Box", 128, {0, 1});
    const bool k_Rejected = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Rejected && source.m_Diagnostics.size() == k_Before + 1 && source.m_Diagnostics.back().m_Code == "E0102",
            "unrepresentable constant admitted");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    Agni::TestArithmetic();
    Agni::TestSubstitution();
    Agni::TestConstRange();
    return 0;
}
