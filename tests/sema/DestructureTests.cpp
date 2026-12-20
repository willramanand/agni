#include "sema/body/Destructure.hpp"

#include <exception>
#include <iostream>
#include <memory>
#include <string>

#include "analysis/ResolutionIndex.hpp"
#include "CheckedModule.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/BindingScopes.hpp"
#include "sema/body/LinearUse.hpp"
#include "sema/body/LocalTypes.hpp"
#include "sema/body/References.hpp"
#include "sema/Linear.hpp"
#include "source/SourceFile.hpp"
namespace Agni
{
namespace
{
using Testing::Require;
void TestLocalTypes()
{
    BindingScopes scopes;
    scopes.ModuleScope()["count"].m_Id = 0;
    const auto k_Local = LocalBindingNames(scopes);
    Require(!k_Local("count"), "module constant hidden from array length");
    scopes.Push();
    scopes.Current()["count"].m_Id = 1;
    scopes.Push();
    Require(k_Local("count"), "outer local not visible");
    scopes.Pop();
    scopes.Pop();
    Require(!k_Local("count"), "retired scope leaked");
}
void TestDestructure()
{
    ResolutionIndex index;
    auto program = Testing::CheckModule("struct Pair{a:u32;b:u32;}");
    auto& unit = *program.m_Units.at(0);
    auto& source = *unit.m_Source;
    const auto& pair = unit.m_Module.m_Structures.at(0);
    Require(FindUnitByModule(program, "test") == &unit && !FindUnitByModule(program, "none"), "wrong module owner");
    const BindingScopes k_Scopes;
    Stmt stmt{};
    stmt.m_Expr = MakeExpr();
    stmt.m_Span = {1, 8};
    stmt.m_Type = pair.m_Type;
    const auto k_Pattern = std::make_shared<Stmt::Destructure>();
    k_Pattern->m_Fields = {"a", "b"};
    k_Pattern->m_Names = {"other", "b"};
    k_Pattern->m_Spans = {{1, 2}, {5, 6}};
    stmt.m_Destructure = k_Pattern;
    CheckDestructure(program, unit, source, k_Scopes, stmt);
    program.m_Resolutions = &index;
    CheckDestructure(program, unit, source, k_Scopes, stmt);
    Require(index.m_References.size() == 1 && index.m_References[0].m_Kind == SymbolReference::Kind::Field &&
                index.m_References[0].m_Span.m_Start == 1 && index.m_References[0].m_Target == source.m_Path,
            "renamed field reference lost");
    Require(!IndexLink(program, source, {3, 3}, {}) && index.m_References.size() == 1, "empty reference indexed");
    k_Pattern->m_Fields = {"a", "a"};
    ClearThreadBail();
    CheckDestructure(program, unit, source, k_Scopes, stmt);
    const bool k_Failed = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Failed && source.m_Diagnostics.back().m_Code == "E0102" &&
                source.m_Diagnostics.back().m_Span.m_Start == 5,
            "duplicate field diagnostic moved");
}
void TestLinearUse()
{
    auto program = Testing::CheckModule("linear struct Ticket{n:i32;}");
    auto& unit = *program.m_Units.at(0);
    auto& ticket = unit.m_Module.m_Structures.at(0);
    ticket.m_LinearConsumers = {"finish", "release"};
    Require(LinearConsumeHint(program, ticket.m_Type).ends_with(" or with finish / release"), "consumer list changed");
    auto& source = *unit.m_Source;
    ClearThreadBail();
    FailUnconsumed(program, source, ticket.m_Type, "missing input", {1, 4});
    const bool k_Failed = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Failed && source.m_Diagnostics.back().m_Facts &&
                source.m_Diagnostics.back().m_Facts->m_Rule == "linear.pattern",
            "linear violation changed");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestLocalTypes();
        Agni::TestDestructure();
        Agni::TestLinearUse();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
