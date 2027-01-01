#include "backend/llvm/OptReport.hpp"
#include "partition/CrossUnit.hpp"
#include "partition/CrossUnitCost.hpp"
#include "partition/QueryIndex.hpp"

#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "partition/Partition.hpp"

namespace
{

auto Fail(std::string_view message) -> bool
{
    std::fprintf(stderr, "FAIL: %.*s\n", static_cast<int>(message.size()), message.data());
    return false;
}

auto Require(bool condition, std::string_view message) -> bool
{
    if (!condition)
    {
        return Fail(message);
    }
    return true;
}

auto MakeCallExpr(std::string_view linkName, int dynSlot = -1) -> Agni::E
{
    auto expr = Agni::MakeExpr();
    expr->m_Kind = Agni::Expr::Kind::Call;
    expr->m_DynSlot = dynSlot;
    if (!linkName.empty())
    {
        expr->m_LinkName = linkName;
    }
    return expr;
}

auto MakeBlockWithCalls(const std::vector<std::string_view>& callees) -> Agni::S
{
    auto block = Agni::MakeStmt();
    block->m_Kind = Agni::Stmt::Kind::Block;
    for (const std::string_view k_Callee : callees)
    {
        auto callStmt = Agni::MakeStmt();
        callStmt->m_Kind = Agni::Stmt::Kind::Expression;
        callStmt->m_Expr = MakeCallExpr(k_Callee);
        block->m_Statements.push_back(std::move(callStmt));
    }
    return block;
}

auto MakeFunction(std::string_view linkName, bool isInstance, bool isClosure,
                  const std::vector<std::string_view>& callees, std::string_view inlineHint = {},
                  size_t sourceBytes = 64) -> std::unique_ptr<Agni::Function>
{
    auto fn = std::make_unique<Agni::Function>();
    fn->m_Name = std::string(linkName);
    fn->m_LinkName = std::string(linkName);
    fn->m_Instance = isInstance;
    fn->m_Closure = isClosure;
    fn->m_InlineHint = std::string(inlineHint);
    fn->m_Span = {10, 10 + sourceBytes};
    fn->m_Body = MakeBlockWithCalls(callees);
    fn->m_Body->m_Span = fn->m_Span;
    return fn;
}

void RegisterFn(Agni::Partition& partition, const Agni::Function& fn)
{
    partition.m_Functions.emplace(fn.m_LinkName, &fn);
}

auto TestClosureDirectAndChains() -> bool
{
    // Direct call: inst -> closure.
    {
        Agni::Partition partition;
        const auto k_Closure = MakeFunction("clos_direct", false, true, {});
        const auto k_Inst = MakeFunction("inst_direct", true, false, {"clos_direct"});
        RegisterFn(partition, *k_Closure);
        RegisterFn(partition, *k_Inst);

        partition.m_QueryIndex = Agni::PartitionQueryIndex::Build(partition, Agni::QueryIndexMode::Use);
        const bool k_Legacy = Agni::IsClosureSpecializedLegacy(partition, *k_Inst);
        const bool k_Indexed = Agni::IsClosureSpecialized(partition, *k_Inst);
        if (!Require(k_Legacy, "direct closure legacy must be true") ||
            !Require(k_Indexed == k_Legacy, "direct closure indexed mismatch") ||
            !Require(partition.m_QueryIndex->m_ClosureAstWalksAvoided.load() == 1,
                     "direct closure must increment m_ClosureAstWalksAvoided"))
        {
            return false;
        }
    }

    // Chains of 15, 16, and 17 generic instances ending in a closure.
    // k_MaxVisitedInstances = 16: 15 -> true, 16 -> true, 17 -> false.
    const std::vector<std::pair<size_t, bool>> k_Cases = {{15, true}, {16, true}, {17, false}};
    for (const auto& [k_Length, k_Expected] : k_Cases)
    {
        Agni::Partition partition;
        std::vector<std::unique_ptr<Agni::Function>> nodes;
        nodes.reserve(k_Length + 1);

        nodes.push_back(MakeFunction("chain_closure", false, true, {}));
        for (size_t i = k_Length; i >= 1; --i)
        {
            const std::string k_Name = "chain_n" + std::to_string(i);
            const std::string k_Next =
                (i == k_Length) ? std::string("chain_closure") : ("chain_n" + std::to_string(i + 1));
            nodes.push_back(MakeFunction(k_Name, true, false, {k_Next}));
        }
        for (const auto& node : nodes)
        {
            RegisterFn(partition, *node);
        }

        const Agni::Function& root = *nodes.back();
        partition.m_QueryIndex = Agni::PartitionQueryIndex::Build(partition, Agni::QueryIndexMode::Use);
        const bool k_Legacy = Agni::IsClosureSpecializedLegacy(partition, root);
        const bool k_Indexed = Agni::IsClosureSpecialized(partition, root);
        if (!Require(k_Legacy == k_Expected, "chain length legacy result mismatch") ||
            !Require(k_Indexed == k_Expected, "chain length indexed result mismatch") ||
            !Require(k_Indexed == k_Legacy, "chain length parity mismatch"))
        {
            return false;
        }
    }

    return true;
}

auto TestNonTransferability() -> bool
{
    // 17-instance chain: A (n1) -> n2 -> ... -> n16 -> n17 -> closure.
    // Root A exhausts the 16-instance budget before reaching n17 -> false.
    // Intermediate node B (n15) reaches closure via n15 -> n16 -> n17 -> closure (only 3 instances) -> true.
    Agni::Partition partition;
    std::vector<std::unique_ptr<Agni::Function>> nodes;
    constexpr size_t k_ChainLen = 17;
    nodes.reserve(k_ChainLen + 1);

    nodes.push_back(MakeFunction("nt_closure", false, true, {}));
    for (size_t i = k_ChainLen; i >= 1; --i)
    {
        const std::string k_Name = "nt_n" + std::to_string(i);
        const std::string k_Next = (i == k_ChainLen) ? std::string("nt_closure") : ("nt_n" + std::to_string(i + 1));
        nodes.push_back(MakeFunction(k_Name, true, false, {k_Next}));
    }
    for (const auto& node : nodes)
    {
        RegisterFn(partition, *node);
    }

    const Agni::Function* rootA = partition.m_Functions.at("nt_n1");
    const Agni::Function* nodeB = partition.m_Functions.at("nt_n15");
    partition.m_QueryIndex = Agni::PartitionQueryIndex::Build(partition, Agni::QueryIndexMode::Use);

    const bool k_LegacyA = Agni::IsClosureSpecializedLegacy(partition, *rootA);
    const bool k_LegacyB = Agni::IsClosureSpecializedLegacy(partition, *nodeB);
    const bool k_IndexedA = Agni::IsClosureSpecialized(partition, *rootA);
    const bool k_IndexedB = Agni::IsClosureSpecialized(partition, *nodeB);

    return Require(!k_LegacyA, "non-transferability legacy root A must be false") &&
           Require(k_LegacyB, "non-transferability legacy node B must be true") &&
           Require(!k_IndexedA, "non-transferability indexed root A must be false") &&
           Require(k_IndexedB, "non-transferability indexed node B must be true");
}

auto TestCyclicInstanceGraph() -> bool
{
    // Cycle without closure: A -> B -> A => false.
    {
        Agni::Partition partition;
        const auto k_NodeA = MakeFunction("cyc_no_a", true, false, {"cyc_no_b"});
        const auto k_NodeB = MakeFunction("cyc_no_b", true, false, {"cyc_no_a"});
        RegisterFn(partition, *k_NodeA);
        RegisterFn(partition, *k_NodeB);

        partition.m_QueryIndex = Agni::PartitionQueryIndex::Build(partition, Agni::QueryIndexMode::Use);
        if (!Require(!Agni::IsClosureSpecializedLegacy(partition, *k_NodeA), "cycle without closure legacy A") ||
            !Require(!Agni::IsClosureSpecialized(partition, *k_NodeA), "cycle without closure indexed A") ||
            !Require(!Agni::IsClosureSpecialized(partition, *k_NodeB), "cycle without closure indexed B"))
        {
            return false;
        }
    }

    // Cycle with closure reachable from B: A -> B -> (A, closure) => true for both A and B.
    {
        Agni::Partition partition;
        const auto k_Closure = MakeFunction("cyc_clos", false, true, {});
        const auto k_NodeA = MakeFunction("cyc_yes_a", true, false, {"cyc_yes_b"});
        const auto k_NodeB = MakeFunction("cyc_yes_b", true, false, {"cyc_yes_a", "cyc_clos"});
        RegisterFn(partition, *k_Closure);
        RegisterFn(partition, *k_NodeA);
        RegisterFn(partition, *k_NodeB);

        partition.m_QueryIndex = Agni::PartitionQueryIndex::Build(partition, Agni::QueryIndexMode::Use);
        if (!Require(Agni::IsClosureSpecializedLegacy(partition, *k_NodeA), "cycle with closure legacy A") ||
            !Require(Agni::IsClosureSpecializedLegacy(partition, *k_NodeB), "cycle with closure legacy B") ||
            !Require(Agni::IsClosureSpecialized(partition, *k_NodeA), "cycle with closure indexed A") ||
            !Require(Agni::IsClosureSpecialized(partition, *k_NodeB), "cycle with closure indexed B"))
        {
            return false;
        }
    }

    return true;
}

auto TestIsCalledByInline() -> bool
{
    Agni::Partition partition;
    const auto k_CInline = MakeFunction("clos_by_inline", false, true, {});
    const auto k_CAlways = MakeFunction("clos_by_always", false, true, {});
    const auto k_CPlain = MakeFunction("clos_by_plain", false, true, {});
    const auto k_CNoinline = MakeFunction("clos_by_noinline", false, true, {});
    const auto k_CInstInline = MakeFunction("clos_by_inst_inline", false, true, {});

    const auto k_CallerInline = MakeFunction("caller_inline", false, false, {"clos_by_inline"}, "inline");
    const auto k_CallerAlways = MakeFunction("caller_always", false, false, {"clos_by_always"}, "always");
    const auto k_CallerPlain = MakeFunction("caller_plain", false, false, {"clos_by_plain"}, "");
    const auto k_CallerNoinline = MakeFunction("caller_noinline", false, false, {"clos_by_noinline"}, "noinline");
    auto instCallerInline = MakeFunction("inst_caller_inline", true, false, {"clos_by_inst_inline"}, "inline");

    RegisterFn(partition, *k_CInline);
    RegisterFn(partition, *k_CAlways);
    RegisterFn(partition, *k_CPlain);
    RegisterFn(partition, *k_CNoinline);
    RegisterFn(partition, *k_CInstInline);
    RegisterFn(partition, *k_CallerInline);
    RegisterFn(partition, *k_CallerAlways);
    RegisterFn(partition, *k_CallerPlain);
    RegisterFn(partition, *k_CallerNoinline);
    partition.m_Instances.push_back(std::move(instCallerInline));

    const auto k_Index = Agni::PartitionQueryIndex::Build(partition, Agni::QueryIndexMode::Use);
    return Require(k_Index->IsCalledByInline("clos_by_inline"), "inline caller must match") &&
           Require(k_Index->IsCalledByInline("clos_by_always"), "always caller must match") &&
           Require(k_Index->IsCalledByInline("clos_by_inst_inline"), "instance inline caller must match") &&
           Require(!k_Index->IsCalledByInline("clos_by_plain"), "non-inline caller must not match") &&
           Require(!k_Index->IsCalledByInline("clos_by_noinline"), "noinline caller must not match") &&
           Require(!k_Index->IsCalledByInline("unresolved_missing_link"), "unresolved link fallback must be false");
}

auto TestModesAndCounters() -> bool
{
    Agni::Partition partition;
    const auto k_Closure = MakeFunction("mode_clos", false, true, {});
    const auto k_Inst = MakeFunction("mode_inst", true, false, {"mode_clos"});
    RegisterFn(partition, *k_Closure);
    RegisterFn(partition, *k_Inst);

    // Off mode: builds empty index, falls back to legacy, increments m_FallbackQueries.
    {
        const auto k_OffIndex = Agni::PartitionQueryIndex::Build(partition, Agni::QueryIndexMode::Off);
        partition.m_QueryIndex = k_OffIndex;
        const bool k_Result = Agni::IsClosureSpecialized(partition, *k_Inst);
        const auto k_Snap = k_OffIndex->Snapshot();
        if (!Require(k_Result, "off mode must still return true via legacy") ||
            !Require(k_Snap.m_Mode == "off", "off mode snapshot name") ||
            !Require(k_Snap.m_Functions == 0 && k_Snap.m_Edges == 0, "off mode must do zero index work") ||
            !Require(k_Snap.m_ClosureAstWalksAvoided == 0, "off mode must not report avoided walks") ||
            !Require(k_Snap.m_FallbackQueries == 1, "off mode must count fallback query"))
        {
            return false;
        }
    }

    // Verify mode: checks parity against legacy without aborting, does not count as avoided.
    {
        const auto k_VerifyIndex = Agni::PartitionQueryIndex::Build(partition, Agni::QueryIndexMode::Verify);
        partition.m_QueryIndex = k_VerifyIndex;
        const bool k_Result = Agni::IsClosureSpecialized(partition, *k_Inst);
        const auto k_Snap = k_VerifyIndex->Snapshot();
        if (!Require(k_Result, "verify mode must return true") ||
            !Require(k_Snap.m_Mode == "verify", "verify mode snapshot name") ||
            !Require(k_Snap.m_ClosureSpecQueries == 1, "verify mode query counter") ||
            !Require(k_Snap.m_ClosureAstWalksAvoided == 0, "verify mode still runs legacy"))
        {
            return false;
        }
    }

    // Use mode: serves from index and increments m_ClosureAstWalksAvoided.
    {
        const auto k_UseIndex = Agni::PartitionQueryIndex::Build(partition, Agni::QueryIndexMode::Use);
        partition.m_QueryIndex = k_UseIndex;
        const bool k_Result = Agni::IsClosureSpecialized(partition, *k_Inst);
        const auto k_Snap = k_UseIndex->Snapshot();
        if (!Require(k_Result, "use mode must return true") ||
            !Require(k_Snap.m_Mode == "use", "use mode snapshot name") ||
            !Require(k_Snap.m_ClosureSpecQueries == 1, "use mode query counter") ||
            !Require(k_Snap.m_ClosureAstWalksAvoided == 1, "use mode must increment closure_ast_walks_avoided") ||
            !Require(k_Snap.m_FallbackQueries == 0, "use mode should not fall back for indexed instance"))
        {
            return false;
        }
    }

    return true;
}

auto TestCrossUnitCostModel() -> bool
{
    // Disjoint weights: scalar=1, mem=2, branch=3, direct=5, indirect=8, loop=8 -> sum=27.
    {
        Agni::Function fn{};
        fn.m_LinkName = "cost_disjoint";
        fn.m_Span = {10, 110};
        auto block = Agni::MakeStmt();
        block->m_Kind = Agni::Stmt::Kind::Block;

        auto whileStmt = Agni::MakeStmt();
        whileStmt->m_Kind = Agni::Stmt::Kind::While;
        whileStmt->m_Condition = Agni::MakeExpr();
        whileStmt->m_Condition->m_Kind = Agni::Expr::Kind::Boolean;
        block->m_Statements.push_back(std::move(whileStmt));

        auto ifStmt = Agni::MakeStmt();
        ifStmt->m_Kind = Agni::Stmt::Kind::If;
        ifStmt->m_Condition = Agni::MakeExpr();
        ifStmt->m_Condition->m_Kind = Agni::Expr::Kind::Boolean;
        block->m_Statements.push_back(std::move(ifStmt));

        auto assignStmt = Agni::MakeStmt();
        assignStmt->m_Kind = Agni::Stmt::Kind::Assign;
        assignStmt->m_Place = Agni::MakeExpr();
        assignStmt->m_Place->m_Kind = Agni::Expr::Kind::Name;
        assignStmt->m_Expr = MakeCallExpr("", Agni::Expr::k_FnPointerSlot); // indirect call (8)
        block->m_Statements.push_back(std::move(assignStmt));

        auto retStmt = Agni::MakeStmt();
        retStmt->m_Kind = Agni::Stmt::Kind::Return;
        retStmt->m_Expr = MakeCallExpr("direct_target"); // direct call (5)
        block->m_Statements.push_back(std::move(retStmt));

        fn.m_Body = std::move(block);

        const Agni::StructuralBodyScore k_Score = Agni::EvaluateStructuralBodyScore(fn);
        if (!Require(!k_Score.m_IncompleteBody, "complete body must not set m_IncompleteBody") ||
            !Require(k_Score.m_SourceBytes == 100, "source bytes mismatch") ||
            !Require(k_Score.m_ScalarOps == 1, "expected 1 scalar op (Return)") ||
            !Require(k_Score.m_MemOps == 1, "expected 1 mem op (Assign)") ||
            !Require(k_Score.m_Branches == 1, "expected 1 branch (If)") ||
            !Require(k_Score.m_DirectCalls == 1, "expected 1 direct call") ||
            !Require(k_Score.m_IndirectCalls == 1, "expected 1 indirect call") ||
            !Require(k_Score.m_Loops == 1, "expected 1 loop (While)") ||
            !Require(k_Score.m_TotalScore == 27, "expected total score 1+2+3+5+8+8 == 27"))
        {
            return false;
        }
    }

    // Incomplete body (m_Body == nullptr).
    {
        Agni::Function fn{};
        fn.m_LinkName = "cost_incomplete";
        fn.m_Span = {0, 42};
        const Agni::StructuralBodyScore k_Score = Agni::EvaluateStructuralBodyScore(fn);
        if (!Require(k_Score.m_IncompleteBody, "null body must set m_IncompleteBody") ||
            !Require(k_Score.m_TotalScore == 0, "incomplete body score must be 0") ||
            !Require(k_Score.m_SourceBytes == 42, "incomplete body retains source bytes"))
        {
            return false;
        }
    }

    // Deterministic entry order and zero mutation of Partition.
    {
        Agni::Partition partition;
        const auto k_FnC = MakeFunction("zeta_fn", false, false, {}, "", 80);
        const auto k_FnA = MakeFunction("alpha_fn", false, false, {}, "", 40);
        const auto k_FnB = MakeFunction("middle_fn", false, false, {}, "", 300);
        const auto k_FnNoinline = MakeFunction("skip_noinline", false, false, {}, "noinline", 20);
        RegisterFn(partition, *k_FnC);
        RegisterFn(partition, *k_FnA);
        RegisterFn(partition, *k_FnB);
        RegisterFn(partition, *k_FnNoinline);
        partition.m_FunctionUnits.emplace(k_FnC.get(), 0);
        partition.m_FunctionUnits.emplace(k_FnA.get(), 0);
        partition.m_FunctionUnits.emplace(k_FnB.get(), 1);
        partition.m_UnitOrigins = {Agni::CopyOrigin::Root, Agni::CopyOrigin::Standard};
        partition.m_CrossUnitInline = true;

        const size_t k_FnCountBefore = partition.m_Functions.size();
        const bool k_CrossUnitBefore = partition.m_CrossUnitInline;

        const auto k_Shadow1 = Agni::BuildCrossUnitCostShadow(partition);
        const auto k_Shadow2 = Agni::BuildCrossUnitCostShadow(partition);

        if (!Require(partition.m_Functions.size() == k_FnCountBefore, "shadow must not mutate m_Functions") ||
            !Require(partition.m_CrossUnitInline == k_CrossUnitBefore, "shadow must not mutate m_CrossUnitInline") ||
            !Require(k_Shadow1->m_Summary.m_Active, "shadow summary must be active") ||
            !Require(k_Shadow1->m_Entries.size() == 3, "noinline must be excluded from shadow") ||
            !Require(k_Shadow2->m_Entries.size() == 3, "shadow repeated run size mismatch"))
        {
            return false;
        }
        if (!Require(k_Shadow1->m_Entries[0].m_LinkName == "alpha_fn" &&
                         k_Shadow1->m_Entries[1].m_LinkName == "middle_fn" &&
                         k_Shadow1->m_Entries[2].m_LinkName == "zeta_fn",
                     "shadow entries must be deterministically sorted by link name"))
        {
            return false;
        }
        for (size_t i = 0; i < k_Shadow1->m_Entries.size(); ++i)
        {
            if (!Require(k_Shadow1->m_Entries[i].m_LinkName == k_Shadow2->m_Entries[i].m_LinkName &&
                             k_Shadow1->m_Entries[i].m_Score.m_TotalScore ==
                                 k_Shadow2->m_Entries[i].m_Score.m_TotalScore,
                         "shadow entry determinism mismatch"))
            {
                return false;
            }
        }
    }

    return true;
}

auto TestOptReportFormatting() -> bool
{
    Agni::OptReportPayload payload;
    payload.m_CompilerVersion = "0.1.0";
    payload.m_LlvmVersion = "23.1.1";
    payload.m_TargetTriple = "x86_64-pc-windows-msvc";
    payload.m_Cpu = "x86-64";
    payload.m_Features = "+sse2";
    payload.m_OptLevel = 2;
    payload.m_Optimize = true;
    payload.m_LtoMode = "off";
    payload.m_ProfileProvenance = "none";
    payload.m_ExplainInlining = true;
    payload.m_ExplainVectorization = false;
    payload.m_LlvmRemarksAvailable = true;
    payload.m_LlvmRemarksStatus = "captured";

    Agni::AgniOptDecision decision;
    decision.m_Stage = "cross_unit_cost";
    decision.m_Pass = "inline";
    decision.m_Function = "pkg::\"quoted\"\\fn";
    decision.m_Span = "main.agni:1:1";
    decision.m_Decision = "accept";
    decision.m_Evidence = "line1\nline2\ttab";
    decision.m_CostEstimate = 17;
    payload.m_AgniDecisions.push_back(decision);

    Agni::LlvmOptRemark inlineRemark;
    inlineRemark.m_CguIndex = 0;
    inlineRemark.m_Pass = "inline";
    inlineRemark.m_Decision = "applied";
    inlineRemark.m_Function = "helper";
    inlineRemark.m_Message = "inlined \"hot\"\npath\\done";
    payload.m_LlvmRemarks.push_back(inlineRemark);

    Agni::LlvmOptRemark vecRemark;
    vecRemark.m_CguIndex = 1;
    vecRemark.m_Pass = "loop-vectorize";
    vecRemark.m_Decision = "missed";
    vecRemark.m_Function = "sum_loop";
    vecRemark.m_Message = "cannot vectorize";
    payload.m_LlvmRemarks.push_back(vecRemark);

    payload.m_AsmOutputs.push_back("out\\main.s");

    const std::string k_Json = Agni::FormatOptimizationReportJson(payload);
    if (!Require(k_Json.find("\"schema_version\":\"agni-opt-report 1\"") != std::string::npos,
                 "missing schema_version agni-opt-report 1") ||
        !Require(k_Json.find("\"agni_decisions\":[") != std::string::npos, "missing agni_decisions array") ||
        !Require(k_Json.find("\"llvm_remarks\":[") != std::string::npos, "missing llvm_remarks array") ||
        !Require(k_Json.find("\"llvm_remarks_available\":true") != std::string::npos,
                 "missing llvm_remarks_available true") ||
        !Require(k_Json.find("pkg::\\\"quoted\\\"\\\\fn") != std::string::npos, "function JSON escaping failed") ||
        !Require(k_Json.find("line1\\nline2\\ttab") != std::string::npos, "evidence JSON escaping failed") ||
        !Require(k_Json.find("inlined \\\"hot\\\"\\npath\\\\done") != std::string::npos,
                 "remark message JSON escaping failed") ||
        !Require(k_Json.find('\n') == std::string::npos, "JSON must not contain raw newlines"))
    {
        return false;
    }

    const std::string k_Explain = Agni::FormatOptimizationExplainText(payload);
    if (!Require(k_Explain.find("[agni:cross_unit_cost] inline accept") != std::string::npos,
                 "explain text missing inline agni decision") ||
        !Require(k_Explain.find("[llvm:cgu0] inline applied helper") != std::string::npos,
                 "explain text missing inline llvm remark") ||
        !Require(k_Explain.find("loop-vectorize") == std::string::npos,
                 "explain text should filter out vectorization when only m_ExplainInlining is true"))
    {
        return false;
    }

    return true;
}

auto TestUpdateBaseScoring() -> bool
{
    const auto k_MakeCall = [](std::string_view callee) -> Agni::E
    {
        auto call = Agni::MakeExpr();
        call->m_Kind = Agni::Expr::Kind::Call;
        call->m_LinkName = callee;
        return call;
    };
    const auto k_MakeFn = [&](bool inUpdateBase) -> std::unique_ptr<Agni::Function>
    {
        auto fn = MakeFunction(inUpdateBase ? "upd_base" : "upd_arg", false, false, {});
        auto init = Agni::MakeExpr();
        init->m_Kind = Agni::Expr::Kind::Initializer;
        if (inUpdateBase)
        {
            init->m_UpdateBase = k_MakeCall("helper");
        }
        else
        {
            init->m_Args.push_back(k_MakeCall("helper"));
        }
        auto stmt = Agni::MakeStmt();
        stmt->m_Kind = Agni::Stmt::Kind::Expression;
        stmt->m_Expr = std::move(init);
        fn->m_Body->m_Statements.push_back(std::move(stmt));
        return fn;
    };
    const auto k_ArgFn = k_MakeFn(false);
    const auto k_BaseFn = k_MakeFn(true);
    const Agni::StructuralBodyScore k_ArgScore = Agni::EvaluateStructuralBodyScore(*k_ArgFn);
    const Agni::StructuralBodyScore k_BaseScore = Agni::EvaluateStructuralBodyScore(*k_BaseFn);
    return Require(k_BaseScore.m_DirectCalls == 1, "update base call must be counted once") &&
           Require(k_BaseScore.m_DirectCalls == k_ArgScore.m_DirectCalls, "update base call count parity") &&
           Require(k_BaseScore.m_MemOps == k_ArgScore.m_MemOps, "update base memop parity") &&
           Require(k_BaseScore.m_TotalScore == k_ArgScore.m_TotalScore, "update base score parity");
}

auto TestExplicitInlineOnlyPolicy() -> bool
{
    Agni::Partition partition;
    partition.m_CrossUnitInline = true;
    partition.m_CrossUnitBudget.m_ExplicitInlineOnly = true;
    partition.m_UnitOrigins = {Agni::CopyOrigin::Root, Agni::CopyOrigin::Dependency, Agni::CopyOrigin::Standard};

    std::vector<std::unique_ptr<Agni::Function>> fns;
    const auto k_Add = [&](std::string_view name, bool isInstance, std::string_view hint, size_t bytes, size_t unit)
    {
        auto fn = MakeFunction(name, isInstance, false, {}, hint, bytes);
        RegisterFn(partition, *fn);
        partition.m_FunctionUnits.emplace(fn.get(), unit);
        fns.push_back(std::move(fn));
    };
    k_Add("root_plain", false, {}, 32, 0);
    k_Add("dep_plain", false, {}, 32, 1);
    k_Add("std_plain", false, {}, 32, 2);
    k_Add("dep_inst_small", true, {}, 128, 1);
    k_Add("dep_inst_big", true, {}, 4096, 1);
    k_Add("dep_inline", false, "inline", 256, 1);
    k_Add("dep_always", false, "always", 5000, 1);
    k_Add("dep_noinline", true, "noinline", 32, 1);

    const auto k_Shadow = Agni::BuildCrossUnitCostShadow(partition);
    if (!Require(k_Shadow != nullptr, "explicit-only shadow missing"))
    {
        return false;
    }
    const auto k_Find = [&](std::string_view name) -> const Agni::CrossUnitCostEntry*
    {
        for (const auto& entry : k_Shadow->m_Entries)
        {
            if (entry.m_LinkName == name)
            {
                return &entry;
            }
        }
        return nullptr;
    };
    for (const std::string_view k_Plain : {"root_plain", "dep_plain", "std_plain"})
    {
        const auto* e = k_Find(k_Plain);
        if (!Require(e && !e->m_BytePolicyAccepts && !e->m_StructuralPolicyAccepts && !e->m_CombinedPolicyAccepts,
                     "unhinted non-instance must be rejected in explicit-only mode"))
        {
            return false;
        }
    }
    const auto* instSmall = k_Find("dep_inst_small");
    const auto* instBig = k_Find("dep_inst_big");
    const auto* explInline = k_Find("dep_inline");
    const auto* explAlways = k_Find("dep_always");
    return Require(instSmall && instSmall->m_BytePolicyAccepts && instSmall->m_StructuralPolicyAccepts,
                   "small instance accepted in explicit-only mode") &&
           Require(instBig && !instBig->m_BytePolicyAccepts && !instBig->m_CombinedPolicyAccepts,
                   "oversize instance rejected by byte policy in explicit-only mode") &&
           Require(explInline && explInline->m_BytePolicyAccepts && explInline->m_StructuralPolicyAccepts,
                   "explicit inline accepted") &&
           Require(explAlways && explAlways->m_BytePolicyAccepts && explAlways->m_StructuralPolicyAccepts,
                   "explicit always accepted") &&
           Require(k_Find("dep_noinline") == nullptr, "noinline excluded");
}

} // namespace

auto main() -> int
{
    if (!TestClosureDirectAndChains() || !TestNonTransferability() || !TestCyclicInstanceGraph() ||
        !TestIsCalledByInline() || !TestModesAndCounters() || !TestCrossUnitCostModel() || !TestOptReportFormatting() ||
        !TestUpdateBaseScoring() || !TestExplicitInlineOnlyPolicy())
    {
        return 1;
    }
    return 0;
}
