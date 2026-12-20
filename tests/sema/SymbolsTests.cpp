#include "sema/body/Symbols.hpp"

#include <cstdint>
#include <exception>
#include <iostream>
#include <string>

#include "analysis/ResolutionIndex.hpp"
#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/BindingScopes.hpp"
#include "sema/body/ClosureScope.hpp"
#include "sema/body/FunctionContext.hpp"
#include "sema/body/Result.hpp"
#include "sema/body/WorkerContext.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestBindings()
{
    ResolutionIndex index;
    Program program;
    program.m_Resolutions = &index;
    const auto k_Unit = Testing::ParseModule("", "test", false);
    FunctionContext local;
    Source source;
    source.m_Path = "buffer.agni";
    source.m_Text = "var value: u32";
    BodySymbols symbols(program, *k_Unit, source, local.m_Scopes);
    GlobalDeclaration foreign;
    foreign.m_Name = "imported";
    foreign.m_MutableBinding = true;
    foreign.m_Type = Type{"u32"};
    foreign.m_LinkName = "external";
    symbols.BindForeign(foreign);
    GlobalDeclaration global;
    global.m_Type = Type{"bool"};
    symbols.BindStatic(global, "alias", {});
    Require(symbols.IsForeign(0) && !symbols.IsForeign(1) && symbols.GlobalFor(0) == &foreign &&
                symbols.GlobalFor(1) == &global,
            "module bindings lost their declarations");
    Require(local.m_Scopes.ModuleScope().at("imported").m_Mut && !local.m_Scopes.ModuleScope().at("alias").m_Mut,
            "incorrect mutability");
    local.m_Scopes.Push();
    const int k_Id = symbols.Bind("value", Type{"u32"}, true, {0, 14});
    const auto* declaration = symbols.DeclarationFor(k_Id);
    Require(k_Id == 2 && declaration && declaration->m_Target == source.m_Path &&
                declaration->m_Declaration.m_Start == 4 && declaration->m_Detail == "var value: u32",
            "local symbol had wrong span or hover detail");
    Require(index.m_References.size() == 1 && index.m_References[0].m_File == source.m_Path &&
                index.m_References[0].m_Span.m_Start == 4,
            "reference did not use override buffer");
    ClearThreadBail();
    symbols.Bind("value", Type{"u32"}, false, {4, 9});
    const bool k_Failed = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Failed && source.m_Diagnostics.at(0).m_Code == "E0101" && symbols.NextId() == 3 &&
                local.m_Scopes.Current().at("value").m_Id == k_Id,
            "duplicate binding replaced original or consumed ID");
    {
        const ClosureScope k_Nested(local);
        local.m_Scopes.Push();
        Require(symbols.Bind("value", Type{"bool"}, false, {4, 9}) == 3, "closure reused module ID");
    }
    Require(local.m_Scopes.Current().at("value").m_Id == 2 && symbols.DeclarationFor(3) && symbols.NextId() == 4,
            "outer locals or module allocation cursor changed");
    BindingScopes workerScopes;
    Source workerSource;
    BodySymbols worker(program, *k_Unit, workerSource, workerScopes);
    worker.InitializeWorkerFrom(symbols);
    Require(worker.NextId() == 4 && worker.GlobalFor(0) == &foreign && worker.IsForeign(0) &&
                !worker.DeclarationFor(k_Id),
            "worker copied local declarations or missed a module symbol");
}
void TestBudgets()
{
    Program program;
    Unit unit;
    Source source;
    BindingScopes scopes;
    BodySymbols symbols(program, unit, source, scopes);
    symbols.SerialCursor() = INT32_MAX - 1;
    Require(symbols.FreshId({}) == INT32_MAX - 1, "last serial ID rejected");
    ClearThreadBail();
    (void)symbols.FreshId({});
    const bool k_Failed = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Failed && source.m_Diagnostics.at(0).m_Code == "E0002" && symbols.NextId() == INT32_MAX,
            "serial exhaustion wrapped");
    BodyResult result;
    result.m_Key.m_BaseSymbol = 20;
    result.m_Key.m_SymbolStride = 1;
    result.m_NextLocalSymbol = 20;
    BodyCheckContext context;
    context.m_Result = &result;
    ClearThreadBail();
    {
        const ScopedWorkerContext k_Worker(context);
        Require(symbols.FreshId({}) == 20, "worker ignored private interval");
        Require(symbols.FreshId({}) == -1, "worker exhaustion returned valid id");
    }
    const bool k_Deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
    ClearThreadBail();
    Require(k_Deferred && context.m_DeferNonInstance && result.m_SymbolBudgetExhausted &&
                result.m_NextLocalSymbol == 21 && symbols.NextId() == INT32_MAX && source.m_Diagnostics.size() == 1,
            "worker exhaustion touched the serial table");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestBindings();
        Agni::TestBudgets();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
