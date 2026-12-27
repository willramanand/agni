#include "cache/FnReusePlan.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/FnSummary.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace
{

using namespace Agni;

[[noreturn]]
void Fail(const std::string& message)
{
    std::fprintf(stderr, "FnReusePlanTests FAIL: %s\n", message.c_str());
    std::fflush(stderr);
    std::_Exit(1);
}

void Require(bool condition, const std::string& message)
{
    if (!condition)
    {
        Fail(message);
    }
}

auto TestDigest(unsigned char seed) -> Digest
{
    Digest digest{};
    for (size_t i = 0; i < digest.size(); ++i)
    {
        digest[i] = static_cast<unsigned char>(seed + i * 13U);
    }
    return digest;
}

auto MakeCallStmt(AstArena& arena, const std::string& calleeName) -> S
{
    const AstArenaScope k_Scope(&arena);
    auto call = MakeExpr();
    call->m_Kind = Expr::Kind::Call;
    call->m_Text = calleeName;
    auto stmt = MakeStmt();
    stmt->m_Kind = Stmt::Kind::Expression;
    stmt->m_Expr = std::move(call);
    return stmt;
}

auto MakePlainBody(AstArena& arena, const std::vector<std::string>& callees, Span span = {}) -> S
{
    const AstArenaScope k_Scope(&arena);
    auto block = MakeStmt();
    block->m_Kind = Stmt::Kind::Block;
    block->m_Span = span;
    // Two statements guarantee plain (non-single-return) eligibility.
    auto first = MakeStmt();
    first->m_Kind = Stmt::Kind::Expression;
    auto val = MakeExpr();
    val->m_Kind = Expr::Kind::Integer;
    val->m_Text = "1";
    first->m_Expr = std::move(val);
    block->m_Statements.push_back(std::move(first));
    for (const auto& callee : callees)
    {
        block->m_Statements.push_back(MakeCallStmt(arena, callee));
    }
    auto ret = MakeStmt();
    ret->m_Kind = Stmt::Kind::Return;
    block->m_Statements.push_back(std::move(ret));
    return block;
}

auto MakeSingleReturnBody(AstArena& arena, std::string_view intText = "42") -> S
{
    const AstArenaScope k_Scope(&arena);
    auto block = MakeStmt();
    block->m_Kind = Stmt::Kind::Block;
    auto ret = MakeStmt();
    ret->m_Kind = Stmt::Kind::Return;
    auto expr = MakeExpr();
    expr->m_Kind = Expr::Kind::Integer;
    expr->m_Text = std::string(intText);
    ret->m_Expr = std::move(expr);
    block->m_Statements.push_back(std::move(ret));
    return block;
}

auto MakeUnit(std::string moduleName, std::string packageId = "app") -> std::unique_ptr<Unit>
{
    auto unit = std::make_unique<Unit>();
    unit->m_Storage = std::make_unique<Source>();
    unit->m_Storage->m_Path = moduleName + ".agni";
    unit->m_Source = unit->m_Storage.get();
    unit->m_Module.m_Arena = std::make_shared<AstArena>();
    unit->m_Module.m_Name = std::move(moduleName);
    unit->m_PackageId = std::move(packageId);
    return unit;
}

auto MakePlainFn(const Unit& unit, std::string name, const std::vector<std::string>& callees = {},
                 std::string_view bodyText = {}, bool isPublic = false) -> Function
{
    Function fn;
    fn.m_Name = std::move(name);
    fn.m_LinkName = unit.m_Module.m_Name + "::" + fn.m_Name;
    fn.m_PublicSymbol = isPublic;
    fn.m_Result = CanonicalType(TypeName("void"));
    Span span{};
    if (!bodyText.empty())
    {
        span.m_Start = unit.m_Source->m_Text.size();
        unit.m_Source->m_Text += bodyText;
        span.m_End = unit.m_Source->m_Text.size();
        unit.m_Source->m_Text += '\n';
    }
    fn.m_Body = MakePlainBody(*unit.m_Module.m_Arena, callees, span);
    return fn;
}

auto MakeSingleReturnFn(const Unit& unit, std::string name, bool isPublic = false, bool packageOnly = false) -> Function
{
    Function fn;
    fn.m_Name = std::move(name);
    fn.m_LinkName = unit.m_Module.m_Name + "::" + fn.m_Name;
    fn.m_PublicSymbol = isPublic;
    fn.m_PackageOnly = packageOnly;
    fn.m_Result = CanonicalType(TypeName("i32"));
    fn.m_Body = MakeSingleReturnBody(*unit.m_Module.m_Arena);
    return fn;
}

void TestPropagateDirtyScc100Leaves()
{
    std::vector<FnReuseGraphNode> nodes;
    nodes.reserve(100);
    for (size_t i = 0; i < 100; ++i)
    {
        nodes.push_back({"leaf_" + std::to_string(i), i == 37, {}});
    }
    const auto k_Dirty = PropagateDirtyScc(nodes);
    Require(k_Dirty.size() == 1, "100-leaf: expected exactly 1 dirty node");
    const auto k_It = k_Dirty.find("leaf_37");
    Require(k_It != k_Dirty.end() && k_It->second == "locally_dirty", "100-leaf: wrong dirty reason for leaf_37");
}

void TestPropagateDirtySccDiamond()
{
    // top -> left, top -> right, left -> bottom, right -> bottom
    {
        const std::vector<FnReuseGraphNode> k_Nodes = {
            {"top", false, {"left", "right"}},
            {"left", false, {"bottom"}},
            {"right", false, {"bottom"}},
            {"bottom", true, {}},
        };
        const auto k_Dirty = PropagateDirtyScc(k_Nodes);
        Require(k_Dirty.size() == 4, "diamond bottom dirty: expected all 4 dirty");
        Require(k_Dirty.at("bottom") == "locally_dirty", "diamond bottom dirty: wrong reason");
        Require(k_Dirty.at("left") == "callee_dirty", "diamond left dirty: wrong reason");
        Require(k_Dirty.at("right") == "callee_dirty", "diamond right dirty: wrong reason");
        Require(k_Dirty.at("top") == "callee_dirty", "diamond top dirty: wrong reason");
    }
    {
        const std::vector<FnReuseGraphNode> k_Nodes = {
            {"top", false, {"left", "right"}},
            {"left", true, {"bottom"}},
            {"right", false, {"bottom"}},
            {"bottom", false, {}},
        };
        const auto k_Dirty = PropagateDirtyScc(k_Nodes);
        Require(k_Dirty.size() == 2, "diamond left dirty: expected only left and top dirty");
        Require(k_Dirty.contains("left") && k_Dirty.contains("top"), "diamond left dirty: missing expected nodes");
        Require(!k_Dirty.contains("right") && !k_Dirty.contains("bottom"),
                "diamond left dirty: right/bottom must stay clean");
    }
}

void TestPropagateDirtySccCycles()
{
    // 2-node cycle: 1 dirty invalidates whole SCC.
    {
        const std::vector<FnReuseGraphNode> k_Nodes = {
            {"a", true, {"b"}},
            {"b", false, {"a"}},
        };
        const auto k_Dirty = PropagateDirtyScc(k_Nodes);
        Require(k_Dirty.size() == 2, "2-node cycle: expected both dirty");
        Require(k_Dirty.at("a") == "locally_dirty", "2-node cycle: a should be locally_dirty");
        Require(k_Dirty.at("b") == "scc_dirty", "2-node cycle: b should be scc_dirty");
    }

    // 3-node cycle + downstream chain: entry -> mid -> a -> b -> c -> a
    {
        const std::vector<FnReuseGraphNode> k_Nodes = {
            {"entry", false, {"mid"}}, {"mid", false, {"a"}}, {"a", false, {"b"}},
            {"b", true, {"c"}},        {"c", false, {"a"}},   {"unrelated", false, {}},
        };
        const auto k_Dirty = PropagateDirtyScc(k_Nodes);
        Require(k_Dirty.size() == 5, "3-node cycle + chain: expected 5 dirty");
        Require(k_Dirty.at("a") == "scc_dirty", "3-node cycle: a should be scc_dirty");
        Require(k_Dirty.at("b") == "locally_dirty", "3-node cycle: b should be locally_dirty");
        Require(k_Dirty.at("c") == "scc_dirty", "3-node cycle: c should be scc_dirty");
        Require(k_Dirty.at("mid") == "callee_dirty", "downstream mid should be callee_dirty");
        Require(k_Dirty.at("entry") == "callee_dirty", "downstream entry should be callee_dirty");
        Require(!k_Dirty.contains("unrelated"), "unrelated node must stay clean");
    }

    // SCC depending on dirty external leaf.
    {
        const std::vector<FnReuseGraphNode> k_Nodes = {
            {"a", false, {"b"}},
            {"b", false, {"a", "leaf"}},
            {"leaf", true, {}},
        };
        const auto k_Dirty = PropagateDirtyScc(k_Nodes);
        Require(k_Dirty.size() == 3, "SCC on dirty leaf: expected all 3 dirty");
        Require(k_Dirty.at("leaf") == "locally_dirty", "leaf should be locally_dirty");
        Require(k_Dirty.at("a") == "scc_dirty", "a in SCC on dirty leaf should be scc_dirty");
        Require(k_Dirty.at("b") == "scc_dirty", "b in SCC on dirty leaf should be scc_dirty");
    }

    // Clean 2-node cycle and clean self-loop stay clean.
    {
        const std::vector<FnReuseGraphNode> k_Nodes = {
            {"a", false, {"b"}},
            {"b", false, {"a"}},
            {"self", false, {"self"}},
        };
        const auto k_Dirty = PropagateDirtyScc(k_Nodes);
        Require(k_Dirty.empty(), "clean cycle and clean self-loop must stay clean");
    }

    // Missing target invalidates consumer.
    {
        const std::vector<FnReuseGraphNode> k_Nodes = {
            {"caller", false, {"missing_target"}},
        };
        const auto k_Dirty = PropagateDirtyScc(k_Nodes);
        Require(k_Dirty.size() == 1, "missing target: expected caller dirty");
        Require(k_Dirty.at("caller") == "dep_missing", "missing target: wrong reason");
    }

    // Deep chain (500 nodes) exercises iterative Tarjan without stack overflow.
    {
        std::vector<FnReuseGraphNode> nodes;
        nodes.reserve(500);
        for (size_t i = 0; i < 500; ++i)
        {
            std::vector<std::string> deps;
            if (i + 1 < 500)
            {
                deps.push_back("n_" + std::to_string(i + 1));
            }
            nodes.push_back({"n_" + std::to_string(i), i == 499, std::move(deps)});
        }
        const auto k_Dirty = PropagateDirtyScc(nodes);
        Require(k_Dirty.size() == 500, "deep chain: all 500 nodes must be invalidated");
        Require(k_Dirty.at("n_499") == "locally_dirty", "deep chain: root dirty reason");
        Require(k_Dirty.at("n_0") == "callee_dirty", "deep chain: top dirty reason");
    }
}

void TestStageCNonProjection()
{
    const auto k_Unit = MakeUnit("stagec");
    const Function k_PrivateSingle = MakeSingleReturnFn(*k_Unit, "priv_sr", false, false);
    const Function k_PublicSingle = MakeSingleReturnFn(*k_Unit, "pub_sr", true, false);
    const Function k_PkgSingle = MakeSingleReturnFn(*k_Unit, "pkg_sr", true, true);
    const Function k_Plain = MakePlainFn(*k_Unit, "plain");
    Function exportSingle = MakeSingleReturnFn(*k_Unit, "exp_sr", false, false);
    exportSingle.m_CAbi = Function::CAbi::Export;
    Function inlineHintSingle = MakeSingleReturnFn(*k_Unit, "inl_sr", false, false);
    inlineHintSingle.m_InlineHint = "inline";
    Function genericSingle = MakeSingleReturnFn(*k_Unit, "gen_sr", false, false);
    genericSingle.m_Generics.push_back(GenericParam{});
    Function constSingle = MakeSingleReturnFn(*k_Unit, "const_sr", false, false);
    constSingle.m_ConstFn = true;

    // Syntactic projection expressions must be rejected even when private and pre-check.
    Function projName = MakeSingleReturnFn(*k_Unit, "proj_name", false, false);
    {
        const AstArenaScope k_Scope(k_Unit->m_Module.m_Arena.get());
        auto nameExpr = MakeExpr();
        nameExpr->m_Kind = Expr::Kind::Name;
        nameExpr->m_Text = "x";
        projName.m_Body->m_Statements[0]->m_Expr = std::move(nameExpr);
    }
    Function projMember = MakeSingleReturnFn(*k_Unit, "proj_member", false, false);
    {
        const AstArenaScope k_Scope(k_Unit->m_Module.m_Arena.get());
        auto memExpr = MakeExpr();
        memExpr->m_Kind = Expr::Kind::Member;
        memExpr->m_Text = "a";
        projMember.m_Body->m_Statements[0]->m_Expr = std::move(memExpr);
    }

    Require(IsNonProjectionSingleReturn(k_PrivateSingle), "private single-return non-projection must qualify");
    Require(!IsNonProjectionSingleReturn(k_PublicSingle), "public single-return must not qualify");
    Require(!IsNonProjectionSingleReturn(k_PkgSingle), "pub(pkg) single-return must not qualify");
    Require(!IsNonProjectionSingleReturn(k_Plain), "multi-statement plain fn is not Stage C");
    Require(!IsNonProjectionSingleReturn(exportSingle), "export C single-return must not qualify");
    Require(!IsNonProjectionSingleReturn(inlineHintSingle), "inline-hint single-return must not qualify");
    Require(!IsNonProjectionSingleReturn(genericSingle), "generic single-return must not qualify");
    Require(!IsNonProjectionSingleReturn(constSingle), "const single-return must not qualify");
    Require(!IsNonProjectionSingleReturn(projName), "private single-return Name projection must not qualify");
    Require(!IsNonProjectionSingleReturn(projMember), "private single-return Member projection must not qualify");
}

void TestDigestsAndOffsetInsensitivity()
{
    const Digest k_Secret = TestDigest(1);
    const auto k_UnitA = MakeUnit("mod_a");
    k_UnitA->m_Module.m_Functions.push_back(MakePlainFn(*k_UnitA, "first", {}, "{ let x = 1; return; }"));
    k_UnitA->m_Module.m_Functions.push_back(MakePlainFn(*k_UnitA, "second", {}, "{ let y = 2; return; }"));

    const std::string k_IdFirst = ComputeFnStableId(*k_UnitA, k_UnitA->m_Module.m_Functions[0]);
    const Digest k_BodySecondA = ComputeFnBodyDigest(k_Secret, *k_UnitA, k_UnitA->m_Module.m_Functions[1]);
    const Digest k_DeclA = ComputeUnitDeclSurfaceDigest(k_Secret, *k_UnitA);

    // Grow first function body (private non-projection), shifting second function's byte offsets.
    const auto k_UnitB = MakeUnit("mod_a");
    k_UnitB->m_Module.m_Functions.push_back(
        MakePlainFn(*k_UnitB, "first", {}, "{ let x = 1234567890; let extra = 999999; return; }"));
    k_UnitB->m_Module.m_Functions.push_back(MakePlainFn(*k_UnitB, "second", {}, "{ let y = 2; return; }"));

    Require(k_UnitA->m_Module.m_Functions[1].m_Body->m_Span.m_Start !=
                k_UnitB->m_Module.m_Functions[1].m_Body->m_Span.m_Start,
            "test setup must shift second function byte offset");
    Require(ComputeFnStableId(*k_UnitB, k_UnitB->m_Module.m_Functions[0]) == k_IdFirst,
            "stable ID must not change when body offsets shift");
    Require(DigestEqual(ComputeFnBodyDigest(k_Secret, *k_UnitB, k_UnitB->m_Module.m_Functions[1]), k_BodySecondA),
            "body digest must be insensitive to byte-offset shifts of sibling functions");
    Require(DigestEqual(ComputeUnitDeclSurfaceDigest(k_Secret, *k_UnitB), k_DeclA),
            "unit decl surface must stay unchanged when only a private non-projection body changes");

    // Excluded functions must return empty stable ID.
    Function closureFn = MakePlainFn(*k_UnitA, "clos");
    closureFn.m_Closure = true;
    Require(ComputeFnStableId(*k_UnitA, closureFn).empty(), "closure must have empty stable ID");
    const Function k_EmptyNameFn = MakePlainFn(*k_UnitA, "");
    Require(ComputeFnStableId(*k_UnitA, k_EmptyNameFn).empty(), "unnamed fn must have empty stable ID");

    // Checker-mutated fields must not alter stable ID, body digest, or ownership key.
    Function preCheck = MakePlainFn(*k_UnitA, "stable_fn", {}, "{ let z = 7; return; }");
    const Digest k_BodyPre = ComputeFnBodyDigest(k_Secret, *k_UnitA, preCheck);
    const Digest k_DeclPre = ComputeUnitDeclSurfaceDigest(k_Secret, *k_UnitA);
    const Digest k_OwnPre = ComputeFnOwnershipKey(k_Secret, k_Secret, k_BodyPre, k_DeclPre, k_Secret, preCheck);
    const std::string k_IdPre = ComputeFnStableId(*k_UnitA, preCheck);
    preCheck.m_LinkName = "checker_mangled_name";
    preCheck.m_BorrowSource = 0;
    preCheck.m_BorrowField = {1, 2};
    preCheck.m_FreshLoan = true;
    preCheck.m_ConformanceStatement = 0;
    preCheck.m_MethodType = CanonicalType(TypeName("mod_a.Owner"));
    preCheck.m_LinearConsumer = true;
    preCheck.m_BorrowCarried = true;
    preCheck.m_OwnerGenerics = 1;
    Require(ComputeFnStableId(*k_UnitA, preCheck) == k_IdPre, "stable ID must ignore checker-mutated fields");
    Require(DigestEqual(ComputeFnBodyDigest(k_Secret, *k_UnitA, preCheck), k_BodyPre),
            "body digest must ignore checker-mutated fields");
    Require(DigestEqual(ComputeFnOwnershipKey(k_Secret, k_Secret, k_BodyPre, k_DeclPre, k_Secret, preCheck), k_OwnPre),
            "ownership key must ignore checker-mutated fields");

    // MethodCall edge resolution must match Owner.member via bare suffix even without m_MethodType.
    Program methProg;
    auto methUnit = MakeUnit("meth");
    methUnit->m_Module.m_Functions.push_back(MakePlainFn(*methUnit, "Pair.read_field", {}, "{ let r = 1; return; }"));
    Function callerFn = MakePlainFn(*methUnit, "use_pair", {}, "{ let u = 1; return; }");
    {
        const AstArenaScope k_Scope(methUnit->m_Module.m_Arena.get());
        auto mc = MakeExpr();
        mc->m_Kind = Expr::Kind::MethodCall;
        mc->m_Text = "read_field";
        auto mcStmt = MakeStmt();
        mcStmt->m_Kind = Stmt::Kind::Expression;
        mcStmt->m_Expr = std::move(mc);
        callerFn.m_Body->m_Statements.push_back(std::move(mcStmt));
    }
    methUnit->m_Module.m_Functions.push_back(std::move(callerFn));
    methProg.m_Units.push_back(std::move(methUnit));
    const std::string k_IdMethod =
        ComputeFnStableId(*methProg.m_Units[0], methProg.m_Units[0]->m_Module.m_Functions[0]);
    const auto k_Callees =
        CollectDirectCalleeIds(methProg, *methProg.m_Units[0], methProg.m_Units[0]->m_Module.m_Functions[1]);
    Require(std::find(k_Callees.begin(), k_Callees.end(), k_IdMethod) != k_Callees.end(),
            "MethodCall must resolve to Owner.member via bare suffix without m_MethodType");

    // Generic-owner method must be excluded pre-check without relying on checker-set m_OwnerGenerics.
    Program genOwnerProg;
    auto genOwnerUnit = MakeUnit("gen_owner");
    Structure genStruct;
    genStruct.m_Name = "Box";
    genStruct.m_Generics.push_back(GenericParam{});
    genOwnerUnit->m_Module.m_Structures.push_back(std::move(genStruct));
    genOwnerUnit->m_Module.m_Functions.push_back(MakePlainFn(*genOwnerUnit, "Box.get", {}, "{ let v = 1; return; }"));
    genOwnerProg.m_Units.push_back(std::move(genOwnerUnit));
    const FnReusePlan k_GenOwnerPlan =
        PlanFunctionReuse(genOwnerProg, k_Secret, k_Secret, nullptr, FnReuseMode::Use, false);
    Require(k_GenOwnerPlan.m_Stats.m_Eligible == 0 && k_GenOwnerPlan.m_Stats.m_Excluded == 1,
            "generic-owner method must be excluded pre-check from module declarations");

    // Struct field reorder invalidates UnitDeclSurfaceDigest.
    const auto k_UnitStruct = MakeUnit("mod_a");
    k_UnitStruct->m_Module.m_Functions.push_back(MakePlainFn(*k_UnitStruct, "first", {}, "{ let x = 1; return; }"));
    k_UnitStruct->m_Module.m_Functions.push_back(MakePlainFn(*k_UnitStruct, "second", {}, "{ let y = 2; return; }"));
    Structure s1;
    s1.m_Name = "Pair";
    Field fA;
    fA.m_Name = "a";
    fA.m_Type = CanonicalType(TypeName("i32"));
    Field fB;
    fB.m_Name = "b";
    fB.m_Type = CanonicalType(TypeName("u64"));
    s1.m_Fields.push_back(std::move(fA));
    s1.m_Fields.push_back(std::move(fB));
    k_UnitStruct->m_Module.m_Structures.push_back(std::move(s1));
    const Digest k_DeclWithStruct = ComputeUnitDeclSurfaceDigest(k_Secret, *k_UnitStruct);
    Require(!DigestEqual(k_DeclWithStruct, k_DeclA), "adding struct must change unit decl surface");

    std::swap(k_UnitStruct->m_Module.m_Structures[0].m_Fields[0], k_UnitStruct->m_Module.m_Structures[0].m_Fields[1]);
    Require(!DigestEqual(ComputeUnitDeclSurfaceDigest(k_Secret, *k_UnitStruct), k_DeclWithStruct),
            "reordering struct fields must change unit decl surface");

    // Constant change invalidates UnitDeclSurfaceDigest.
    Constant c1;
    c1.m_Name = "LIMIT";
    c1.m_Type = CanonicalType(TypeName("i32"));
    {
        const AstArenaScope k_Scope(k_UnitStruct->m_Module.m_Arena.get());
        auto cExpr = MakeExpr();
        cExpr->m_Kind = Expr::Kind::Integer;
        cExpr->m_Text = "10";
        c1.m_Expr = std::move(cExpr);
    }
    k_UnitStruct->m_Module.m_Constants.push_back(std::move(c1));
    const Digest k_DeclWithConst = ComputeUnitDeclSurfaceDigest(k_Secret, *k_UnitStruct);
    k_UnitStruct->m_Module.m_Constants[0].m_Expr->m_Text = "20";
    Require(!DigestEqual(ComputeUnitDeclSurfaceDigest(k_Secret, *k_UnitStruct), k_DeclWithConst),
            "changing constant value must change unit decl surface");

    // Public single-return body change invalidates UnitDeclSurfaceDigest.
    const auto k_UnitPub = MakeUnit("pub_mod");
    k_UnitPub->m_Module.m_Functions.push_back(MakeSingleReturnFn(*k_UnitPub, "getter", true));
    const Digest k_PubDeclA = ComputeUnitDeclSurfaceDigest(k_Secret, *k_UnitPub);
    k_UnitPub->m_Module.m_Functions[0].m_Body = MakeSingleReturnBody(*k_UnitPub->m_Module.m_Arena, "99");
    Require(!DigestEqual(ComputeUnitDeclSurfaceDigest(k_Secret, *k_UnitPub), k_PubDeclA),
            "public single-return body edit must change unit decl surface");
}

void TestPlan100LeavesAndBuildMaterialization()
{
    const Digest k_Secret = TestDigest(3);
    const Digest k_Context = TestDigest(4);

    Program prog;
    auto unit = MakeUnit("leaves");
    for (size_t i = 0; i < 100; ++i)
    {
        unit->m_Module.m_Functions.push_back(
            MakePlainFn(*unit, "leaf_" + std::to_string(i), {}, "{ let x = " + std::to_string(i) + "; return; }"));
    }
    prog.m_Units.push_back(std::move(unit));

    const FnSummaryFile k_Initial = CollectFunctionSummaries(prog, k_Secret, k_Context, nullptr, nullptr);
    Require(k_Initial.m_Records.size() == 100, "initial summary must contain 100 leaf records");
    for (size_t i = 1; i < k_Initial.m_Records.size(); ++i)
    {
        Require(k_Initial.m_Records[i - 1].m_StableId < k_Initial.m_Records[i].m_StableId,
                "collected summaries must be strictly sorted by stable ID");
    }

    // Off mode returns empty plan.
    const FnReusePlan k_Off = PlanFunctionReuse(prog, k_Secret, k_Context, &k_Initial, FnReuseMode::Off, false);
    Require(k_Off.m_Decisions.empty(), "Off mode must return empty plan");

    // Edit leaf_0 body to be longer, shifting byte offsets of leaves 1..99.
    Program edited;
    auto editedUnit = MakeUnit("leaves");
    for (size_t i = 0; i < 100; ++i)
    {
        const std::string k_Body =
            i == 0 ? "{ let x = 9999999; let y = 8888888; return; }" : "{ let x = " + std::to_string(i) + "; return; }";
        editedUnit->m_Module.m_Functions.push_back(MakePlainFn(*editedUnit, "leaf_" + std::to_string(i), {}, k_Body));
    }
    edited.m_Units.push_back(std::move(editedUnit));

    const FnReusePlan k_CheckPlan = PlanFunctionReuse(edited, k_Secret, k_Context, &k_Initial, FnReuseMode::Use, false);
    Require(k_CheckPlan.m_Stats.m_Eligible == 100, "100-leaf plan: expected 100 eligible");
    Require(k_CheckPlan.m_Stats.m_PredictedHits == 99, "100-leaf plan: expected 99 predicted hits");
    Require(k_CheckPlan.m_Stats.m_BodyChanged == 1, "100-leaf plan: expected 1 body changed");
    Require(k_CheckPlan.m_Stats.m_DepInvalidated == 0, "100-leaf plan: expected 0 dep invalidated");
    Require(k_CheckPlan.m_Stats.m_SccInvalidated == 0, "100-leaf plan: expected 0 scc invalidated");
    size_t reusable = 0;
    for (const auto& dec : k_CheckPlan.m_Decisions)
    {
        if (dec.m_Reusable)
        {
            ++reusable;
        }
    }
    Require(reusable == 99, "100-leaf check plan: expected 99 reusable decisions");
    Require(k_CheckPlan.m_Decisions[0].m_Reason == "body_changed", "leaf_0 must report body_changed");

    // Materializing for build prevents skipping even predicted hits.
    const FnReusePlan k_BuildPlan = PlanFunctionReuse(edited, k_Secret, k_Context, &k_Initial, FnReuseMode::Use, true);
    Require(k_BuildPlan.m_Stats.m_PredictedHits == 99, "build plan: expected 99 predicted hits");
    Require(k_BuildPlan.m_Stats.m_MaterializedForLowering == 99, "build plan: expected 99 materialized");
    for (const auto& dec : k_BuildPlan.m_Decisions)
    {
        Require(!dec.m_Reusable, "build materialization must never mark functions reusable");
    }
}

void TestPlanSccMissingDepCarryForwardAndUpstream()
{
    const Digest k_Secret = TestDigest(5);
    const Digest k_Context = TestDigest(6);

    // Mutually recursive pair: a <-> b, plus upstream dependency in another unit.
    Program prog;
    auto depUnit = MakeUnit("dep");
    depUnit->m_Module.m_Functions.push_back(MakePlainFn(*depUnit, "helper", {}, "{ let h = 1; return; }", true));
    auto mainUnit = MakeUnit("main");
    mainUnit->m_Imports["dep"] = 0;
    mainUnit->m_Module.m_Functions.push_back(MakePlainFn(*mainUnit, "a", {"b"}, "{ let a = 1; return; }"));
    mainUnit->m_Module.m_Functions.push_back(MakePlainFn(*mainUnit, "b", {"a"}, "{ let b = 1; return; }"));
    mainUnit->m_Module.m_Functions.push_back(
        MakePlainFn(*mainUnit, "caller", {"dep::helper"}, "{ let c = 1; return; }"));
    prog.m_Units.push_back(std::move(depUnit));
    prog.m_Units.push_back(std::move(mainUnit));

    const FnSummaryFile k_Prev = CollectFunctionSummaries(prog, k_Secret, k_Context, nullptr, nullptr);
    Require(k_Prev.m_Records.size() == 4, "expected 4 summary records");

    // Edit 'a' body -> 'a' body_changed, 'b' scc_dirty, 'caller' and 'helper' reusable!
    Program editedA;
    {
        auto u0 = MakeUnit("dep");
        u0->m_Module.m_Functions.push_back(MakePlainFn(*u0, "helper", {}, "{ let h = 1; return; }", true));
        auto u1 = MakeUnit("main");
        u1->m_Imports["dep"] = 0;
        u1->m_Module.m_Functions.push_back(MakePlainFn(*u1, "a", {"b"}, "{ let a = 2; return; }"));
        u1->m_Module.m_Functions.push_back(MakePlainFn(*u1, "b", {"a"}, "{ let b = 1; return; }"));
        u1->m_Module.m_Functions.push_back(MakePlainFn(*u1, "caller", {"dep::helper"}, "{ let c = 1; return; }"));
        editedA.m_Units.push_back(std::move(u0));
        editedA.m_Units.push_back(std::move(u1));
    }
    const FnReusePlan k_PlanA = PlanFunctionReuse(editedA, k_Secret, k_Context, &k_Prev, FnReuseMode::Use, false);
    const std::string k_IdA = ComputeFnStableId(*editedA.m_Units[1], editedA.m_Units[1]->m_Module.m_Functions[0]);
    const std::string k_IdB = ComputeFnStableId(*editedA.m_Units[1], editedA.m_Units[1]->m_Module.m_Functions[1]);
    const std::string k_IdCaller = ComputeFnStableId(*editedA.m_Units[1], editedA.m_Units[1]->m_Module.m_Functions[2]);
    const std::string k_IdHelper = ComputeFnStableId(*editedA.m_Units[0], editedA.m_Units[0]->m_Module.m_Functions[0]);

    Require(k_PlanA.m_Decisions[k_PlanA.m_DecisionById.at(k_IdA)].m_Reason == "body_changed",
            "edited cycle member a must report body_changed");
    Require(k_PlanA.m_Decisions[k_PlanA.m_DecisionById.at(k_IdB)].m_Reason == "scc_dirty",
            "peer cycle member b must report scc_dirty");
    Require(k_PlanA.m_Decisions[k_PlanA.m_DecisionById.at(k_IdCaller)].m_Reusable,
            "unrelated caller must remain reusable");
    Require(k_PlanA.m_Decisions[k_PlanA.m_DecisionById.at(k_IdHelper)].m_Reusable,
            "unrelated helper must remain reusable");

    // Missing recorded dependency target invalidates consumer.
    FnSummaryFile withMissing = k_Prev;
    for (auto& rec : withMissing.m_Records)
    {
        if (rec.m_StableId == k_IdCaller)
        {
            rec.m_Dependencies.push_back({FnDepFacet::Ownership, "deleted::fn", TestDigest(99)});
        }
    }
    const FnReusePlan k_PlanMissing =
        PlanFunctionReuse(prog, k_Secret, k_Context, &withMissing, FnReuseMode::Use, false);
    Require(k_PlanMissing.m_Decisions[k_PlanMissing.m_DecisionById.at(k_IdCaller)].m_Reason == "dep_missing",
            "missing recorded dependency must report dep_missing");

    // Upstream interface change invalidates importer's functions.
    Program editedUpstream;
    {
        auto u0 = MakeUnit("dep");
        u0->m_Module.m_Functions.push_back(MakePlainFn(*u0, "helper", {}, "{ let h = 1; return; }", true));
        Structure extra;
        extra.m_Name = "Added";
        u0->m_Module.m_Structures.push_back(std::move(extra));
        auto u1 = MakeUnit("main");
        u1->m_Imports["dep"] = 0;
        u1->m_Module.m_Functions.push_back(MakePlainFn(*u1, "a", {"b"}, "{ let a = 1; return; }"));
        u1->m_Module.m_Functions.push_back(MakePlainFn(*u1, "b", {"a"}, "{ let b = 1; return; }"));
        u1->m_Module.m_Functions.push_back(MakePlainFn(*u1, "caller", {"dep::helper"}, "{ let c = 1; return; }"));
        editedUpstream.m_Units.push_back(std::move(u0));
        editedUpstream.m_Units.push_back(std::move(u1));
    }
    const Digest k_UpBefore = ComputeUpstreamSurfaceDigest(k_Secret, prog, 1);
    const Digest k_UpAfter = ComputeUpstreamSurfaceDigest(k_Secret, editedUpstream, 1);
    Require(!DigestEqual(k_UpBefore, k_UpAfter), "upstream surface change must alter upstream digest");
    const FnReusePlan k_PlanUp =
        PlanFunctionReuse(editedUpstream, k_Secret, k_Context, &k_Prev, FnReuseMode::Use, false);
    Require(!k_PlanUp.m_Decisions[k_PlanUp.m_DecisionById.at(k_IdCaller)].m_Reusable,
            "upstream change must invalidate importer caller");

    // Carry-forward on m_FnSummarySkipped, taint exclusion, and per-fn effects.
    BodySummaries summaries;
    summaries.m_TaintedFns.insert(prog.m_Units[1]->m_Module.m_Functions[1].m_LinkName); // b is tainted
    RecordedEffect fx;
    fx.m_Kind = SummaryEffect::GenericCall;
    fx.m_Primary = "foo";
    summaries.m_RecordedByFn[prog.m_Units[1]->m_Module.m_Functions[0].m_LinkName].push_back(fx);
    prog.m_BodySummaries = &summaries;

    FnSummaryFile seededPrev = k_Prev;
    for (auto& rec : seededPrev.m_Records)
    {
        if (rec.m_StableId == k_IdCaller)
        {
            rec.m_ReplacesParameters = {true};
            rec.m_InferredReceiverView.m_Active = true;
        }
    }
    prog.m_Units[1]->m_Module.m_Functions[2].m_FnSummarySkipped = true;
    const FnSummaryFile k_Collected = CollectFunctionSummaries(prog, k_Secret, k_Context, nullptr, &seededPrev);
    prog.m_BodySummaries = nullptr;

    bool foundCaller = false;
    bool foundA = false;
    bool foundB = false;
    for (const auto& rec : k_Collected.m_Records)
    {
        if (rec.m_StableId == k_IdCaller)
        {
            foundCaller = true;
            Require(rec.m_ReplacesParameters.size() == 1 && rec.m_ReplacesParameters[0],
                    "carry-forward must preserve m_ReplacesParameters");
            Require(rec.m_InferredReceiverView.m_Active, "carry-forward must preserve m_InferredReceiverView");
        }
        else if (rec.m_StableId == k_IdA)
        {
            foundA = true;
            Require(rec.m_Effects.size() == 1 && rec.m_Effects[0] == fx,
                    "freshly checked function must preserve recorded per-function effects");
        }
        else if (rec.m_StableId == k_IdB)
        {
            foundB = true;
        }
    }
    Require(foundCaller && foundA, "expected caller and a in collected summaries");
    Require(!foundB, "tainted function b must be excluded from collected summaries");

    // Duplicate stable IDs must be excluded as ambiguous.
    Program dupProg;
    auto dupUnit = MakeUnit("dup");
    dupUnit->m_Module.m_Functions.push_back(MakePlainFn(*dupUnit, "same"));
    dupUnit->m_Module.m_Functions.push_back(MakePlainFn(*dupUnit, "same"));
    dupProg.m_Units.push_back(std::move(dupUnit));
    const FnReusePlan k_DupPlan = PlanFunctionReuse(dupProg, k_Secret, k_Context, nullptr, FnReuseMode::Use, false);
    Require(k_DupPlan.m_Stats.m_Eligible == 0 && k_DupPlan.m_Stats.m_Excluded == 2,
            "duplicate stable IDs must both be excluded");
}

} // namespace

auto main() -> int
{
    TestPropagateDirtyScc100Leaves();
    TestPropagateDirtySccDiamond();
    TestPropagateDirtySccCycles();
    TestStageCNonProjection();
    TestDigestsAndOffsetInsensitivity();
    TestPlan100LeavesAndBuildMaterialization();
    TestPlanSccMissingDepCarryForwardAndUpstream();
    std::printf("FnReusePlanTests PASS\n");
    return 0;
}
