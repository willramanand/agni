#include "sema/body/WorkerOutcome.hpp"

#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <vector>

#include "CheckedModule.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
namespace Agni
{
namespace
{
using Testing::Require;
void TestDraft()
{
    std::unique_ptr<Function> draft;
    const auto k_Shared = std::make_shared<Stmt::ConstForInfo>();
    k_Shared->m_ParentVariantSymbol = 103;
    {
        AstArena arena;
        const AstArenaScope k_Scope(&arena);
        Function original;
        original.m_Name = "sample";
        original.m_LinkName = "test.sample";
        original.m_Parameters.emplace_back().m_Symbol = 100;
        original.m_Generics.emplace_back().m_RequiresValue = std::make_shared<ValueRequirement>();
        original.m_PartialMoves.push_back({101, {1}});
        original.m_Body = MakeStmt();
        auto& st = *original.m_Body;
        st.m_Kind = Stmt::Kind::ConstFor;
        st.m_Symbol = 102;
        st.m_ConstFor = k_Shared;
        st.m_Expr = MakeExpr();
        st.m_Expr->m_Kind = Expr::Kind::Match;
        st.m_Expr->m_Symbol = 100;
        auto& arm = *st.m_Expr->m_Arms.emplace_back(MakeMatchArm());
        arm.m_Symbols = {99, 100, 103, 104};
        arm.m_Guard = MakeExpr();
        arm.m_Guard->m_Kind = Expr::Kind::Name;
        arm.m_Guard->m_Symbol = 102;
        arm.m_Expr = MakeExpr();
        arm.m_Expr->m_Kind = Expr::Kind::Temporary;
        arm.m_Expr->m_Symbol = 103;
        arm.m_Body = MakeStmt();
        arm.m_Body->m_Kind = Stmt::Kind::Expression;
        arm.m_Body->m_Expr = MakeExpr();
        arm.m_Body->m_Expr->m_Kind = Expr::Kind::PlaceValue;
        arm.m_Body->m_Expr->m_Symbol = 101;
        draft = CloneFunctionForBody(original);
        Require(st.m_Expr.IsArena() && !draft->m_Body.IsArena() && !draft->m_Body->m_Expr.IsArena() &&
                    !draft->m_Body->m_Expr->m_Arms[0].IsArena(),
                "worker draft retained arena ownership");
        Require(draft->m_Body->m_ConstFor == k_Shared && draft->m_Name == original.m_Name &&
                    draft->m_LinkName == original.m_LinkName,
                "draft metadata changed");
        draft->m_Body->m_Symbol = 101;
        Require(st.m_Symbol == 102, "worker mutated original body");
    }
    Function finalFn;
    finalFn.m_Generics.emplace_back().m_RequiresValue = nullptr;
    int nextId = 7;
    CommitFunctionDraft(finalFn, *draft, 100, 104, nextId);
    const auto& st = *finalFn.m_Body;
    const auto& arm = *st.m_Expr->m_Arms[0];
    Require(!draft->m_Body && nextId == 11 && finalFn.m_Generics[0].m_RequiresValue,
            "wrong transfer or reserved symbol count");
    Require(st.m_Symbol == 8 && st.m_Expr->m_Symbol == 100 && finalFn.m_Parameters[0].m_Symbol == 7 &&
                finalFn.m_PartialMoves[0].first == 8,
            "wrong declaration or expression remap");
    Require(arm.m_Symbols == std::vector<int>{99, 7, 10, 104} && arm.m_Guard->m_Symbol == 9 &&
                arm.m_Expr->m_Symbol == 10 && arm.m_Body->m_Expr->m_Symbol == 8,
            "worker symbol range changed");
    Require(st.m_ConstFor->m_ParentVariantSymbol == 10 && k_Shared->m_ParentVariantSymbol == 103,
            "remap modified shared metadata");
    Function retry;
    retry.m_Parameters.emplace_back().m_Symbol = 100;
    nextId = INT32_MAX - 1;
    CommitFunctionDraft(finalFn, retry, 100, 104, nextId);
    Require(nextId == INT32_MAX - 1 && finalFn.m_Parameters[0].m_Symbol == 100, "symbol overflow changed IDs");
}
void TestState()
{
    Program program;
    Unit unit{};
    WorkerOutcome worker;
    const Structure k_Structure{};
    const Enumeration k_Enumeration{};
    worker.m_TouchedNonRootStructs = {nullptr, &k_Structure};
    worker.m_TouchedNonRootEnums = {&k_Enumeration, nullptr};
    worker.m_DeltaAliasResultPositions = 3;
    worker.m_DeltaRootResultPositions = 4;
    worker.m_DeltaStdResultPositions = 5;
    worker.m_ReclaimFailed = true;
    worker.m_SnapshotReclaimFailed = true;
    worker.m_HasConstFor = true;
    unit.m_PackageResultPositions = SIZE_MAX - 1;
    program.m_RootResultPositions = SIZE_MAX - 1;
    ApplyWorkerState(program, unit, worker);
    Require(program.m_AliasResultPositions == 3 && program.m_StdResultPositions == 5 &&
                program.m_RootResultPositions == SIZE_MAX && unit.m_PackageResultPositions == SIZE_MAX,
            "result counters did not saturate");
    Require(program.m_ReclaimFailed && program.m_SnapshotReclaimFailed && program.m_HasConstFor &&
                k_Structure.m_NonRootUsed && k_Enumeration.m_NonRootUsed,
            "lost deferred worker state");
    unit.m_ShippedStd = true;
    unit.m_PackageResultPositions = 0;
    ApplyWorkerState(program, unit, worker);
    Require(unit.m_PackageResultPositions == 0, "standard unit charged a package");
    VoidCall site{};
    site.m_Callbacks.push_back({4, {}, nullptr});
    Require(site.CallbackFor(4) == &site.m_Callbacks[0] && !site.CallbackFor(5), "lost callback");
    site.m_Callbacks.push_back({4, {}, nullptr});
    Require(!site.CallbackFor(4), "ambiguous callback picked an owner");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestDraft();
        Agni::TestState();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
