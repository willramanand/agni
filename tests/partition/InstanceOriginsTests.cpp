#include "partition/InstanceOrigins.hpp"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "partition/BodySharing.hpp"
#include "partition/ConstStructFold.hpp"
#include "partition/ExpandingGenerics.hpp"
#include "partition/InstanceCounters.hpp"
#include "partition/InstancePlan.hpp"
#include "partition/InstanceQueries.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "partition/ReachWalk.hpp"
#include "partition/Reachability.hpp"
#include "source/SourceFile.hpp"

namespace
{
void AddCall(Agni::Function& f, const char* callee)
{
    f.m_Body = Agni::MakeStmt();
    f.m_Body->m_Kind = Agni::Stmt::Kind::Expression;
    f.m_Body->m_Type = Agni::Type{"void"};
    f.m_Body->m_Expr = Agni::MakeExpr();
    f.m_Body->m_Expr->m_Kind = Agni::Expr::Kind::Call;
    f.m_Body->m_Expr->m_Type = Agni::Type{"void"};
    f.m_Body->m_Expr->m_LinkName = callee;
}
auto Fail(const char* message) -> int
{
    std::fprintf(stderr, "%s\n", message);
    return 1;
}

auto MakeParamType(const char* name) -> Agni::Type
{
    Agni::Type t{name};
    t.m_Form = Agni::Type::Form::Parameter;
    return t;
}

auto FindBuiltinSlot(Agni::BuiltinFamily family, const char* name) -> uint8_t
{
    for (size_t i = 0; i < Agni::k_BuiltinRoles.size(); ++i)
    {
        if (Agni::k_BuiltinRoles[i].m_Family == family && Agni::k_BuiltinRoles[i].m_Name == name)
        {
            return static_cast<uint8_t>(i);
        }
    }
    return static_cast<uint8_t>(Agni::k_BuiltinRoles.size());
}

auto MakeSourceFile() -> std::unique_ptr<Agni::Source>
{
    auto src = std::make_unique<Agni::Source>();
    src->m_Path = "test.agni";
    src->m_Text = "fn test() {}";
    return src;
}

void SetEnvVar(const char* name, const char* value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

auto TestBodySharingUpdateBase() -> bool
{
    Agni::Function fn{};
    fn.m_Name = "upd_generic";
    fn.m_LinkName = "upd_generic";
    Agni::GenericParam gp;
    gp.m_Name = "T";
    fn.m_Generics.push_back(gp);
    fn.m_Result = Agni::Type{"void"};

    auto init = Agni::MakeExpr();
    init->m_Kind = Agni::Expr::Kind::Initializer;
    init->m_Type = Agni::Type{"Box"};
    auto base = Agni::MakeExpr();
    base->m_Kind = Agni::Expr::Kind::Name;
    base->m_Text = "base";
    base->m_Type = MakeParamType("T");
    init->m_UpdateBase = std::move(base);
    fn.m_Body = Agni::MakeStmt();
    fn.m_Body->m_Kind = Agni::Stmt::Kind::Expression;
    fn.m_Body->m_Expr = std::move(init);

    const auto k_Unused = Agni::AnalyzeUnusedTypeParams(fn);
    if (k_Unused.size() != 1 || k_Unused[0])
    {
        return Fail("CR-299: param in m_UpdateBase marked unused") == 0;
    }

    // Reflection & address-taken solely inside m_UpdateBase must block sharing.
    const Agni::Program k_Program;
    Agni::Unit unit;
    Agni::Function tmpl{};
    tmpl.m_Name = "tmpl_upd";
    tmpl.m_LinkName = "tmpl_upd";
    tmpl.m_Generics.push_back(gp);
    tmpl.m_Result = Agni::Type{"void"};
    auto refInit = Agni::MakeExpr();
    refInit->m_Kind = Agni::Expr::Kind::Initializer;
    refInit->m_Type = Agni::Type{"Box"};
    auto refBase = Agni::MakeExpr();
    refBase->m_Kind = Agni::Expr::Kind::Call;
    refBase->m_Text = "meta::size_of";
    refBase->m_LayoutQuery = true;
    refInit->m_UpdateBase = std::move(refBase);
    tmpl.m_Body = Agni::MakeStmt();
    tmpl.m_Body->m_Kind = Agni::Stmt::Kind::Expression;
    tmpl.m_Body->m_Expr = std::move(refInit);
    unit.m_Module.m_Functions.push_back(std::move(tmpl));
    const auto* tmplPtr = &unit.m_Module.m_Functions.back();
    Agni::Partition partition;
    auto inst = std::make_unique<Agni::Function>();
    inst->m_LinkName = "tmpl_upd$i32";
    inst->m_Result = Agni::Type{"void"};
    inst->m_Body = Agni::MakeStmt();
    inst->m_Body->m_Kind = Agni::Stmt::Kind::Expression;
    auto addrInit = Agni::MakeExpr();
    addrInit->m_Kind = Agni::Expr::Kind::Initializer;
    auto fnPtr = Agni::MakeExpr();
    fnPtr->m_Kind = Agni::Expr::Kind::Name;
    fnPtr->m_DynSlot = Agni::Expr::k_FnPointerSlot;
    fnPtr->m_LinkName = "target_fn";
    addrInit->m_UpdateBase = std::move(fnPtr);
    inst->m_Body->m_Expr = std::move(addrInit);
    partition.m_Instances.push_back(std::move(inst));
    SetEnvVar("AGNI_INTERNAL_GENERIC_BODY_SHARING", "observe");
    const std::vector<const Agni::Function*> k_Templates{tmplPtr};
    const std::vector<std::vector<Agni::Type>> k_Args{{Agni::Type{"i32"}}};
    const auto k_Summary = Agni::AnalyzePartitionBodySharing(k_Program, partition, k_Templates, k_Args, "none");
    SetEnvVar("AGNI_INTERNAL_GENERIC_BODY_SHARING", "off");
    return k_Summary.m_InstancesEligible == 0;
}

auto TestConstStructFoldAndRawPlace() -> bool
{
    // CR-302: reversed named initializer right before left.
    auto revInit = Agni::MakeExpr();
    revInit->m_Kind = Agni::Expr::Kind::Initializer;
    revInit->m_FieldNames = {"right", "left"};
    revInit->m_FieldIndices = {1, 0};
    auto v20 = Agni::MakeExpr();
    v20->m_Kind = Agni::Expr::Kind::Integer;
    v20->m_Text = "20";
    v20->m_Constant = Agni::Wide{20};
    auto v10 = Agni::MakeExpr();
    v10->m_Kind = Agni::Expr::Kind::Integer;
    v10->m_Text = "10";
    v10->m_Constant = Agni::Wide{10};
    revInit->m_Args.push_back(std::move(v20));
    revInit->m_Args.push_back(std::move(v10));

    auto leftAccess = Agni::MakeExpr();
    leftAccess->m_Kind = Agni::Expr::Kind::Member;
    leftAccess->m_Text = "left";
    leftAccess->m_FieldIndices = {0};
    auto rightAccess = Agni::MakeExpr();
    rightAccess->m_Kind = Agni::Expr::Kind::Member;
    rightAccess->m_Text = "right";
    rightAccess->m_FieldIndices = {1};
    if (Agni::FindInitFieldArg(*revInit, *leftAccess) != 1 || Agni::FindInitFieldArg(*revInit, *rightAccess) != 0)
    {
        return Fail("CR-302: reversed field index mapping wrong") == 0;
    }

    // Incomplete or duplicate mapping must skip folding.
    revInit->m_FieldIndices = {1};
    if (Agni::FindInitFieldArg(*revInit, *leftAccess).has_value())
    {
        return Fail("CR-302: incomplete field mapping must not fold") == 0;
    }
    revInit->m_FieldIndices = {0, 0};
    if (Agni::FindInitFieldArg(*revInit, *leftAccess).has_value())
    {
        return Fail("CR-302: duplicate field mapping must not fold") == 0;
    }

    // CR-301: side-effecting call and non-const name are not pure constants.
    auto sideCall = Agni::MakeExpr();
    sideCall->m_Kind = Agni::Expr::Kind::Call;
    sideCall->m_LinkName = "next_id";
    auto localRef = Agni::MakeExpr();
    localRef->m_Kind = Agni::Expr::Kind::Name;
    localRef->m_Symbol = 7;
    if (Agni::IsPureConstantExpr(*sideCall) || Agni::IsPureConstantExpr(*localRef))
    {
        return Fail("CR-301: non-constant expr marked pure") == 0;
    }

    // End-to-end ExpandConcrete test for CR-301, CR-302, and CR-304.
    Agni::Program program;
    const auto k_Src = MakeSourceFile();
    auto unit = std::make_unique<Agni::Unit>();
    unit->m_Source = k_Src.get();
    unit->m_Module.m_Name = "m";
    program.m_Units.push_back(std::move(unit));
    program.m_Structures = std::make_unique<Agni::StringUnorderedMap<Agni::Structure*>>();
    Agni::Partition partition;
    Agni::Instantiator inst(program, partition, Agni::InstanceCounters{});

    const auto k_MakeMember = [](int sym, const char* name, size_t idx) -> Agni::E
    {
        auto m = Agni::MakeExpr();
        m->m_Kind = Agni::Expr::Kind::Member;
        m->m_Text = name;
        m->m_FieldIndices = {idx};
        m->m_Type = Agni::Type{"i32"};
        auto n = Agni::MakeExpr();
        n->m_Kind = Agni::Expr::Kind::Name;
        n->m_Symbol = sym;
        n->m_Type = Agni::Type{"Pair"};
        m->m_Args.push_back(std::move(n));
        return m;
    };

    Agni::Function fn{};
    fn.m_Name = "fold_test";
    fn.m_LinkName = "fold_test";
    fn.m_Result = Agni::Type{"void"};
    auto body = Agni::MakeStmt();
    body->m_Kind = Agni::Stmt::Kind::Block;

    // 1) Pure reversed initializer: value read folds to 10; &raw preserves Member place.
    {
        auto ifLet = Agni::MakeStmt();
        ifLet->m_Kind = Agni::Stmt::Kind::IfLet;
        ifLet->m_Symbol = 1;
        auto cond = Agni::MakeExpr();
        cond->m_Kind = Agni::Expr::Kind::Present;
        cond->m_Type = Agni::Type::Compose(Agni::Type::Form::Optional, Agni::Type{"Pair"});
        auto init = Agni::MakeExpr();
        init->m_Kind = Agni::Expr::Kind::Initializer;
        init->m_Type = Agni::Type{"Pair"};
        init->m_FieldNames = {"right", "left"};
        init->m_FieldIndices = {1, 0};
        auto a = Agni::MakeExpr();
        a->m_Kind = Agni::Expr::Kind::Integer;
        a->m_Text = "20";
        a->m_Constant = Agni::Wide{20};
        a->m_Type = Agni::Type{"i32"};
        auto b = Agni::MakeExpr();
        b->m_Kind = Agni::Expr::Kind::Integer;
        b->m_Text = "10";
        b->m_Constant = Agni::Wide{10};
        b->m_Type = Agni::Type{"i32"};
        init->m_Args.push_back(std::move(a));
        init->m_Args.push_back(std::move(b));
        cond->m_Args.push_back(std::move(init));
        ifLet->m_Condition = std::move(cond);

        auto inner = Agni::MakeStmt();
        inner->m_Kind = Agni::Stmt::Kind::Block;
        auto valStmt = Agni::MakeStmt();
        valStmt->m_Kind = Agni::Stmt::Kind::Expression;
        valStmt->m_Expr = k_MakeMember(1, "left", 0);
        auto rawStmt = Agni::MakeStmt();
        rawStmt->m_Kind = Agni::Stmt::Kind::Expression;
        auto rawExpr = Agni::MakeExpr();
        rawExpr->m_Kind = Agni::Expr::Kind::RawAddress;
        rawExpr->m_Type = Agni::Type::Compose(Agni::Type::Form::ConstPointer, Agni::Type{"i32"});
        rawExpr->m_Args.push_back(k_MakeMember(1, "left", 0));
        rawStmt->m_Expr = std::move(rawExpr);
        inner->m_Statements.push_back(std::move(valStmt));
        inner->m_Statements.push_back(std::move(rawStmt));
        ifLet->m_Body = std::move(inner);
        body->m_Statements.push_back(std::move(ifLet));
    }

    // 2) Side-effecting initializer: reading field twice must NOT fold to Call.
    {
        auto ifLet = Agni::MakeStmt();
        ifLet->m_Kind = Agni::Stmt::Kind::IfLet;
        ifLet->m_Symbol = 2;
        auto cond = Agni::MakeExpr();
        cond->m_Kind = Agni::Expr::Kind::Present;
        cond->m_Type = Agni::Type::Compose(Agni::Type::Form::Optional, Agni::Type{"Pair"});
        auto init = Agni::MakeExpr();
        init->m_Kind = Agni::Expr::Kind::Initializer;
        init->m_Type = Agni::Type{"Pair"};
        init->m_FieldNames = {"left", "right"};
        init->m_FieldIndices = {0, 1};
        auto call = Agni::MakeExpr();
        call->m_Kind = Agni::Expr::Kind::Call;
        call->m_LinkName = "next_id";
        call->m_Type = Agni::Type{"i32"};
        auto c2 = Agni::MakeExpr();
        c2->m_Kind = Agni::Expr::Kind::Integer;
        c2->m_Text = "5";
        c2->m_Constant = Agni::Wide{5};
        c2->m_Type = Agni::Type{"i32"};
        init->m_Args.push_back(std::move(call));
        init->m_Args.push_back(std::move(c2));
        cond->m_Args.push_back(std::move(init));
        ifLet->m_Condition = std::move(cond);

        auto inner = Agni::MakeStmt();
        inner->m_Kind = Agni::Stmt::Kind::Block;
        auto r1 = Agni::MakeStmt();
        r1->m_Kind = Agni::Stmt::Kind::Expression;
        r1->m_Expr = k_MakeMember(2, "left", 0);
        auto r2 = Agni::MakeStmt();
        r2->m_Kind = Agni::Stmt::Kind::Expression;
        r2->m_Expr = k_MakeMember(2, "left", 0);
        inner->m_Statements.push_back(std::move(r1));
        inner->m_Statements.push_back(std::move(r2));
        ifLet->m_Body = std::move(inner);
        body->m_Statements.push_back(std::move(ifLet));
    }

    fn.m_Body = std::move(body);
    const Agni::Function* exp = inst.ExpandConcrete(fn, 0);
    if (!exp || !exp->m_Body || exp->m_Body->m_Statements.size() != 2)
    {
        return Fail("CR-301/302/304: unexpected expanded body") == 0;
    }
    const auto& pureBody = exp->m_Body->m_Statements[0]->m_Body->m_Statements;
    const auto& foldedLeft = *pureBody[0]->m_Expr;
    if (foldedLeft.m_Kind != Agni::Expr::Kind::Integer || !foldedLeft.m_Constant || *foldedLeft.m_Constant != 10)
    {
        return Fail("CR-302: reversed left field did not fold to 10") == 0;
    }
    const auto& rawArg = *pureBody[1]->m_Expr->m_Args[0];
    if (rawArg.m_Kind != Agni::Expr::Kind::Member)
    {
        return Fail("CR-304: &raw of const record field did not preserve Member place") == 0;
    }
    const auto& impureBody = exp->m_Body->m_Statements[1]->m_Body->m_Statements;
    if (impureBody[0]->m_Expr->m_Kind != Agni::Expr::Kind::Member ||
        impureBody[1]->m_Expr->m_Kind != Agni::Expr::Kind::Member)
    {
        return Fail("CR-301: side-effecting init field must stay a Member read") == 0;
    }
    return true;
}

auto TestConstForLoopInitOrder() -> bool
{
    // CR-300: C-style `for (let i = 0; i < 3; i = i + 1) { i; }` inside const for expanded twice.
    Agni::Program program;
    const auto k_Src = MakeSourceFile();
    auto unit = std::make_unique<Agni::Unit>();
    unit->m_Source = k_Src.get();
    unit->m_Module.m_Name = "m";
    program.m_Units.push_back(std::move(unit));
    program.m_Structures = std::make_unique<Agni::StringUnorderedMap<Agni::Structure*>>();
    Agni::Structure st{};
    st.m_Name = "TwoFields";
    Agni::Field f0{};
    f0.m_Name = "a";
    f0.m_Type = Agni::Type{"i32"};
    f0.m_PublicSymbol = true;
    Agni::Field f1{};
    f1.m_Name = "b";
    f1.m_Type = Agni::Type{"i32"};
    f1.m_PublicSymbol = true;
    st.m_Fields = {f0, f1};
    program.m_Structures->emplace("TwoFields", &st);

    Agni::Function fn{};
    fn.m_Name = "loop_const_for";
    fn.m_LinkName = "loop_const_for";
    fn.m_Result = Agni::Type{"void"};

    auto cf = Agni::MakeStmt();
    cf->m_Kind = Agni::Stmt::Kind::ConstFor;
    cf->m_Symbol = 1;
    cf->m_ConstFor = std::make_shared<Agni::Stmt::ConstForInfo>();
    cf->m_ConstFor->m_Kind = Agni::Stmt::ConstForInfo::Kind::Fields;
    cf->m_ConstFor->m_TargetType = Agni::Type{"TwoFields"};

    auto loop = Agni::MakeStmt();
    loop->m_Kind = Agni::Stmt::Kind::For;
    auto init = Agni::MakeStmt();
    init->m_Kind = Agni::Stmt::Kind::Binding;
    init->m_Name = "i";
    init->m_Symbol = 10;
    init->m_Type = Agni::Type{"i32"};
    loop->m_Init = std::move(init);

    auto cond = Agni::MakeExpr();
    cond->m_Kind = Agni::Expr::Kind::Name;
    cond->m_Symbol = 10;
    cond->m_Type = Agni::Type{"i32"};
    loop->m_Condition = std::move(cond);

    auto bodyExpr = Agni::MakeExpr();
    bodyExpr->m_Kind = Agni::Expr::Kind::Name;
    bodyExpr->m_Symbol = 10;
    bodyExpr->m_Type = Agni::Type{"i32"};
    auto bodyStmt = Agni::MakeStmt();
    bodyStmt->m_Kind = Agni::Stmt::Kind::Expression;
    bodyStmt->m_Expr = std::move(bodyExpr);
    loop->m_Body = std::move(bodyStmt);

    auto incExpr = Agni::MakeExpr();
    incExpr->m_Kind = Agni::Expr::Kind::Name;
    incExpr->m_Symbol = 10;
    incExpr->m_Type = Agni::Type{"i32"};
    auto incStmt = Agni::MakeStmt();
    incStmt->m_Kind = Agni::Stmt::Kind::Expression;
    incStmt->m_Expr = std::move(incExpr);
    loop->m_Increment = std::move(incStmt);

    cf->m_Body = std::move(loop);
    fn.m_Body = std::move(cf);

    Agni::Partition partition;
    Agni::Instantiator inst(program, partition, Agni::InstanceCounters{});
    const Agni::Function* exp = inst.ExpandConcrete(fn, 0);
    if (!exp || !exp->m_Body || exp->m_Body->m_Statements.size() != 2)
    {
        return Fail("CR-300: expected 2 expanded loop iterations") == 0;
    }
    const auto& l0 = *exp->m_Body->m_Statements[0];
    const auto& l1 = *exp->m_Body->m_Statements[1];
    const int k_S0 = l0.m_Init->m_Symbol;
    const int k_S1 = l1.m_Init->m_Symbol;
    if (k_S0 == k_S1 || k_S0 == 10 || k_S1 == 10)
    {
        return Fail("CR-300: loop initializer symbols must be distinct fresh symbols") == 0;
    }
    if (l0.m_Condition->m_Symbol != k_S0 || l0.m_Body->m_Expr->m_Symbol != k_S0 ||
        l0.m_Increment->m_Expr->m_Symbol != k_S0)
    {
        return Fail("CR-300: first loop references must match init symbol") == 0;
    }
    if (l1.m_Condition->m_Symbol != k_S1 || l1.m_Body->m_Expr->m_Symbol != k_S1 ||
        l1.m_Increment->m_Expr->m_Symbol != k_S1)
    {
        return Fail("CR-300: second loop references must match init symbol") == 0;
    }
    return true;
}

auto TestExpandingGenericsConstFor() -> bool
{
    // CR-307: expanding call inside ConstFor excluded; outside ConstFor still rejected.
    Agni::Program program;
    auto unit = std::make_unique<Agni::Unit>();
    Agni::GenericParam gp;
    gp.m_Name = "T";

    Agni::Function erasedFn{};
    erasedFn.m_Name = "erased_rec";
    erasedFn.m_Generics.push_back(gp);
    Agni::Function growingFn{};
    growingFn.m_Name = "growing_rec";
    growingFn.m_Generics.push_back(gp);
    unit->m_Module.m_Functions.push_back(std::move(erasedFn));
    unit->m_Module.m_Functions.push_back(std::move(growingFn));
    auto* erasedPtr = &unit->m_Module.m_Functions[0];
    auto* growingPtr = &unit->m_Module.m_Functions[1];

    const auto k_MakeGrowingCall = [](Agni::Function* target) -> Agni::E
    {
        auto call = Agni::MakeExpr();
        call->m_Kind = Agni::Expr::Kind::Call;
        const auto k_Ic = std::make_shared<Agni::InstanceCall>();
        k_Ic->m_Generic = target;
        k_Ic->m_Args.push_back(Agni::Type::Compose(Agni::Type::Form::SharedReference, MakeParamType("T")));
        call->m_InstanceCall = k_Ic;
        return call;
    };

    auto cf = Agni::MakeStmt();
    cf->m_Kind = Agni::Stmt::Kind::ConstFor;
    cf->m_ConstFor = std::make_shared<Agni::Stmt::ConstForInfo>();
    auto cfInner = Agni::MakeStmt();
    cfInner->m_Kind = Agni::Stmt::Kind::Expression;
    cfInner->m_Expr = k_MakeGrowingCall(erasedPtr);
    cf->m_Body = std::move(cfInner);
    erasedPtr->m_Body = std::move(cf);

    auto growStmt = Agni::MakeStmt();
    growStmt->m_Kind = Agni::Stmt::Kind::Expression;
    growStmt->m_Expr = k_MakeGrowingCall(growingPtr);
    growingPtr->m_Body = std::move(growStmt);

    program.m_Units.push_back(std::move(unit));
    const auto k_Expanding = Agni::ExpandingGenerics(program);
    return !k_Expanding.contains(erasedPtr) && k_Expanding.contains(growingPtr);
}

auto TestMaxSymbolLinearScaling() -> bool
{
    // CR-309 (A14): nested match arms must scale linearly in visits at 4, 8, and 16 levels.
    const auto k_MakeNestedMatch = [](int levels) -> Agni::Function
    {
        Agni::Function fn;
        Agni::S current = Agni::MakeStmt();
        current->m_Kind = Agni::Stmt::Kind::Expression;
        current->m_Symbol = 1000 + levels;
        for (int i = levels - 1; i >= 0; --i)
        {
            auto m = Agni::MakeExpr();
            m->m_Kind = Agni::Expr::Kind::Match;
            auto arm = Agni::MakeMatchArm();
            arm->m_Symbols = {i};
            arm->m_Guard = Agni::MakeExpr();
            arm->m_Guard->m_Kind = Agni::Expr::Kind::Integer;
            arm->m_Guard->m_Symbol = i;
            arm->m_Body = std::move(current);
            m->m_Arms.push_back(std::move(arm));
            auto s = Agni::MakeStmt();
            s->m_Kind = Agni::Stmt::Kind::Expression;
            s->m_Expr = std::move(m);
            current = std::move(s);
        }
        fn.m_Body = std::move(current);
        return fn;
    };

    size_t v4 = 0;
    size_t v8 = 0;
    size_t v16 = 0;
    const auto k_F4 = k_MakeNestedMatch(4);
    const auto k_F8 = k_MakeNestedMatch(8);
    const auto k_F16 = k_MakeNestedMatch(16);
    if (Agni::MaxSymbolInFnWithVisits(k_F4, v4) != 1004 || Agni::MaxSymbolInFn(k_F4) != 1004 ||
        Agni::MaxSymbolInFnWithVisits(k_F8, v8) != 1008 || Agni::MaxSymbolInFnWithVisits(k_F16, v16) != 1016)
    {
        return Fail("CR-309: wrong max symbol in nested match") == 0;
    }
    const size_t k_Per4A = v8 - v4;
    const size_t k_Per4B = v16 - v8;
    return k_Per4A > 0 && k_Per4B == 2 * k_Per4A;
}

auto TestExpandedFunctionUnitsAndAsyncRebind() -> bool
{
    // CR-308 & CR-313: PlaceInstances (pruning OFF) registers expanded fn in m_FunctionUnits
    // and rebinds async metadata/poll; PlanReachableInstances+Finalize (pruning ON) does the same.
    const auto k_RunScenario = [](bool prune) -> bool
    {
        Agni::Program program;
        const auto k_Src = MakeSourceFile();
        auto unit = std::make_unique<Agni::Unit>();
        unit->m_Source = k_Src.get();
        unit->m_Module.m_Name = "m";

        Agni::Structure st{};
        st.m_Name = "Single";
        Agni::Field fld{};
        fld.m_Name = "x";
        fld.m_Type = Agni::Type{"i32"};
        fld.m_PublicSymbol = true;
        st.m_Fields.push_back(fld);
        program.m_Structures = std::make_unique<Agni::StringUnorderedMap<Agni::Structure*>>();
        program.m_Structures->emplace("Single", &st);
        program.m_Enumerations = std::make_unique<Agni::StringUnorderedMap<Agni::Enumeration*>>();
        program.m_HasConstFor = true;

        Agni::Structure op{};
        op.m_Name = "worker$op";
        op.m_Type = Agni::Type{"worker$op"};

        Agni::Function worker{};
        worker.m_Name = "main";
        worker.m_LinkName = "worker";
        worker.m_Result = Agni::Type{"i32"};
        worker.m_AsyncFunction = true;
        worker.m_AsyncOp = &op;
        auto cf = Agni::MakeStmt();
        cf->m_Kind = Agni::Stmt::Kind::ConstFor;
        cf->m_Symbol = 1;
        cf->m_ConstFor = std::make_shared<Agni::Stmt::ConstForInfo>();
        cf->m_ConstFor->m_Kind = Agni::Stmt::ConstForInfo::Kind::Fields;
        cf->m_ConstFor->m_TargetType = Agni::Type{"Single"};
        cf->m_Body = Agni::MakeStmt();
        cf->m_Body->m_Kind = Agni::Stmt::Kind::Block;
        worker.m_Body = std::move(cf);

        Agni::Function poll{};
        poll.m_Name = "worker$poll";
        poll.m_LinkName = "worker$poll";
        poll.m_Result = Agni::Type{"i32"};
        poll.m_Body = Agni::MakeStmt();
        poll.m_Body->m_Kind = Agni::Stmt::Kind::Block;

        unit->m_Module.m_Functions.push_back(std::move(worker));
        unit->m_Module.m_Functions.push_back(std::move(poll));
        auto* workerPtr = &unit->m_Module.m_Functions[0];
        auto* pollPtr = &unit->m_Module.m_Functions[1];
        workerPtr->m_AsyncPoll = pollPtr;
        pollPtr->m_AsyncBody = workerPtr;
        op.m_AsyncFn = workerPtr;
        program.m_Units.push_back(std::move(unit));
        program.m_Order = {0};

        Agni::Partition partition;
        partition.m_CrossUnitInline = true;
        partition.m_UnitBuckets = {1};
        partition.m_UnitOrigins = {Agni::CopyOrigin::Root};
        partition.m_Functions.emplace(workerPtr->m_LinkName, workerPtr);
        partition.m_Functions.emplace(pollPtr->m_LinkName, pollPtr);
        partition.m_Exported.insert(workerPtr);
        partition.m_Exported.insert(pollPtr);
        partition.m_FunctionUnits.emplace(workerPtr, 0);
        partition.m_FunctionUnits.emplace(pollPtr, 0);
        Agni::Cgu cgu;
        cgu.m_Unit = 0;
        cgu.m_Fns.push_back({0, workerPtr});
        cgu.m_Fns.push_back({0, pollPtr});
        partition.m_Cgus.push_back(std::move(cgu));

        struct LocalNoop
        {
            static void Run(Agni::Program&, const Agni::Instantiator&, Agni::Partition&, uint64_t*)
            {
            }
        };
        if (!prune)
        {
            Agni::PlaceInstances(program, partition, Agni::InstanceCounters{}, LocalNoop::Run);
        }
        else
        {
            Agni::ReachabilityOptions opts;
            opts.m_IsExec = true;
            opts.m_Disabled = false;
            const Agni::ReachabilityReplay k_Replay;
            auto plan = Agni::PlanReachableInstances(program, partition, opts, k_Replay, Agni::InstanceCounters{});
            if (!plan)
            {
                return Fail("CR-313: PlanReachableInstances failed") == 0;
            }
            const auto k_ExpIt = plan->m_Reach.m_ExpandedNonGeneric.find(workerPtr);
            if (k_ExpIt == plan->m_Reach.m_ExpandedNonGeneric.end())
            {
                return Fail("CR-313: reachability did not expand async const-for") == 0;
            }
            partition.m_Cgus[0].m_Fns[0].m_Function = k_ExpIt->second;
            Agni::FinalizeReachableInstances(program, partition, *plan, k_Replay, LocalNoop::Run, nullptr);
        }

        const Agni::Function* expWorker = partition.m_Cgus[0].m_Fns[0].m_Function;
        const Agni::Function* expPoll = partition.m_Cgus[0].m_Fns[1].m_Function;
        if (expWorker == workerPtr || !expWorker->m_AsyncFunction || expWorker->m_AsyncOp != &op)
        {
            return Fail("CR-313: expanded async constructor lost metadata") == 0;
        }
        if (expPoll == pollPtr || expPoll->m_AsyncBody != expWorker || expWorker->m_AsyncPoll != expPoll ||
            op.m_AsyncFn != expWorker)
        {
            return Fail("CR-313: expanded async poll/op linkage not rebound") == 0;
        }
        const auto k_UnitIt = partition.m_FunctionUnits.find(expWorker);
        if (k_UnitIt == partition.m_FunctionUnits.end() || k_UnitIt->second != 0)
        {
            return Fail("CR-308: expanded function missing from m_FunctionUnits") == 0;
        }
        return true;
    };
    return k_RunScenario(false) && k_RunScenario(true);
}

auto TestPartitionDestructorClearsBoundAsyncOp() -> bool
{
    // U-029: destroying or move-assigning a Partition must clear generic async ops
    // and restore expanded async ops so Program::m_StructureInstances never dangles.
    Agni::Program program;
    auto opOwned = std::make_unique<Agni::Structure>();
    auto* op = opOwned.get();
    op->m_Name = "gen$op<i32>";
    op->m_Type = Agni::Type{"gen$op<i32>"};
    Agni::Field f{};
    f.m_Name = "$state";
    f.m_Type = Agni::Type{"u32"};
    op->m_Fields.push_back(f);
    op->m_AsyncSlots.push_back({0, 0, SIZE_MAX});
    op->m_AsyncStates = 2;
    program.m_StructureInstances.push_back(std::move(opOwned));

    {
        Agni::Partition first;
        auto instFn = std::make_unique<Agni::Function>();
        instFn->m_Name = "gen<i32>";
        op->m_AsyncFn = instFn.get();
        first.m_Instances.push_back(std::move(instFn));
        first.m_BoundAsyncOps.Record(op, nullptr,
                                     [](Agni::Structure* target, const Agni::Function*) noexcept
                                     {
                                         target->m_AsyncFn = nullptr;
                                         target->m_AsyncSlots.clear();
                                         target->m_AsyncStates = 0;
                                         target->m_Fields.clear();
                                     });
        // Move-constructing must transfer ownership of the release record without clearing early.
        const Agni::Partition k_Moved(std::move(first));
        if (op->m_AsyncFn == nullptr)
        {
            return Fail("U-029: move ctor prematurely cleared op.m_AsyncFn") == 0;
        }
        (void)k_Moved;
    }
    if (op->m_AsyncFn != nullptr || !op->m_AsyncSlots.empty() || op->m_AsyncStates != 0 || !op->m_Fields.empty())
    {
        return Fail("U-029: destroying Partition left dangling generic async op state") == 0;
    }

    // Move-assignment must also release before replacing owned functions.
    Agni::Function origFn{};
    origFn.m_Name = "worker";
    Agni::Structure expOp{};
    expOp.m_Name = "worker$op";
    expOp.m_AsyncFn = &origFn;
    {
        Agni::Partition p;
        auto expFn = std::make_unique<Agni::Function>();
        expFn->m_Name = "worker$exp";
        expOp.m_AsyncFn = expFn.get();
        p.m_ExpandedFunctions.push_back(std::move(expFn));
        p.m_BoundAsyncOps.Record(&expOp, &origFn,
                                 [](Agni::Structure* target, const Agni::Function* previous) noexcept
                                 {
                                     target->m_AsyncFn = previous;
                                 });
        p = Agni::Partition{};
        if (expOp.m_AsyncFn != &origFn)
        {
            return Fail("U-029: move-assign did not restore previous expanded op.m_AsyncFn") == 0;
        }
    }

    // Idempotent real generic instantiation path via Instantiator/PlaceInstances if templates exist.
    {
        const auto k_Src = MakeSourceFile();
        auto unit = std::make_unique<Agni::Unit>();
        unit->m_Source = k_Src.get();
        unit->m_Module.m_Name = "m";
        program.m_Structures = std::make_unique<Agni::StringUnorderedMap<Agni::Structure*>>();
        program.m_Enumerations = std::make_unique<Agni::StringUnorderedMap<Agni::Enumeration*>>();
        program.m_NominalLayouts = std::make_unique<Agni::StringUnorderedMap<Agni::StorageLayout>>();
        program.m_NominalDepths = std::make_unique<Agni::StringUnorderedMap<size_t>>();

        Agni::GenericParam gp;
        gp.m_Name = "T";
        Agni::Structure opTmpl{};
        opTmpl.m_Name = "ga$op";
        opTmpl.m_Type = Agni::Type{"ga$op"};
        opTmpl.m_Generics.push_back(gp);
        Agni::Function gaFn{};
        gaFn.m_Name = "ga";
        gaFn.m_LinkName = "ga";
        gaFn.m_Generics.push_back(gp);
        gaFn.m_Result = Agni::Type{"void"};
        gaFn.m_AsyncFunction = true;
        gaFn.m_Body = Agni::MakeStmt();
        gaFn.m_Body->m_Kind = Agni::Stmt::Kind::Block;
        Agni::Function gaPoll{};
        gaPoll.m_Name = "poll";
        gaPoll.m_LinkName = "ga$op.poll";
        gaPoll.m_Result = Agni::Type{"void"};
        Agni::Parameter selfParam{};
        selfParam.m_Name = "self";
        selfParam.m_Type = Agni::Type::Compose(Agni::Type::Form::MutableReference, opTmpl.m_Type);
        gaPoll.m_Parameters.push_back(selfParam);
        gaPoll.m_Body = Agni::MakeStmt();
        gaPoll.m_Body->m_Kind = Agni::Stmt::Kind::Block;
        Agni::Function entry{};
        entry.m_Name = "main";
        entry.m_LinkName = "main";
        entry.m_Result = Agni::Type{"void"};

        unit->m_Module.m_Functions.push_back(std::move(gaFn));
        unit->m_Module.m_Functions.push_back(std::move(gaPoll));
        unit->m_Module.m_Functions.push_back(std::move(entry));
        auto* gaPtr = &unit->m_Module.m_Functions[0];
        auto* pollPtr = &unit->m_Module.m_Functions[1];
        auto* entryPtr = &unit->m_Module.m_Functions[2];
        gaPtr->m_AsyncOp = &opTmpl;
        gaPtr->m_AsyncPoll = pollPtr;
        opTmpl.m_AsyncFn = gaPtr;
        pollPtr->m_AsyncBody = gaPtr;
        program.m_Structures->emplace(opTmpl.m_Name, &opTmpl);

        auto call = Agni::MakeExpr();
        call->m_Kind = Agni::Expr::Kind::Call;
        call->m_Type = Agni::Type{"void"};
        const auto k_Ic = std::make_shared<Agni::InstanceCall>();
        k_Ic->m_Generic = gaPtr;
        k_Ic->m_Args.push_back(Agni::Type{"i32"});
        call->m_InstanceCall = k_Ic;
        entryPtr->m_Body = Agni::MakeStmt();
        entryPtr->m_Body->m_Kind = Agni::Stmt::Kind::Expression;
        entryPtr->m_Body->m_Expr = std::move(call);

        program.m_Units.push_back(std::move(unit));
        program.m_Order = {0};

        const Agni::Structure* createdOp = nullptr;
        {
            Agni::Partition partition;
            partition.m_Functions.emplace(entryPtr->m_LinkName, entryPtr);
            Agni::Cgu cgu;
            cgu.m_Unit = 0;
            cgu.m_Fns.push_back({0, entryPtr});
            partition.m_Cgus.push_back(std::move(cgu));
            struct LocalNoop
            {
                static void Run(Agni::Program&, const Agni::Instantiator&, Agni::Partition&, uint64_t*)
                {
                }
            };
            Agni::PlaceInstances(program, partition, Agni::InstanceCounters{}, LocalNoop::Run);
            for (const auto& instOp : program.m_StructureInstances)
            {
                if (instOp && instOp->m_InstanceOf == &opTmpl)
                {
                    createdOp = instOp.get();
                    break;
                }
            }
            if (!createdOp || !createdOp->m_AsyncFn)
            {
                return Fail("U-029: MakeAsyncInstance did not bind created op.m_AsyncFn") == 0;
            }
        }
        if (createdOp->m_AsyncFn != nullptr || !createdOp->m_AsyncSlots.empty() || createdOp->m_AsyncStates != 0 ||
            !createdOp->m_Fields.empty())
        {
            return Fail("U-029: destroying Partition after MakeAsyncInstance left dangling op.m_AsyncFn") == 0;
        }
    }
    return true;
}

auto TestMetaFieldGetIfSideEffects() -> bool
{
    // CR-310: Field.get_if and Field.get_if_in preserve side-effecting receiver on mismatch.
    Agni::Program program;
    const auto k_Src = MakeSourceFile();
    auto unit = std::make_unique<Agni::Unit>();
    unit->m_Source = k_Src.get();
    unit->m_Module.m_Name = "m";
    program.m_Structures = std::make_unique<Agni::StringUnorderedMap<Agni::Structure*>>();
    Agni::Structure st{};
    st.m_Name = "Rec";
    Agni::Field fld{};
    fld.m_Name = "f";
    fld.m_Type = Agni::Type{"u64"};
    fld.m_PublicSymbol = true;
    st.m_Fields.push_back(fld);
    program.m_Structures->emplace("Rec", &st);

    const uint8_t k_GetIfSlot = FindBuiltinSlot(Agni::BuiltinFamily::Meta, "Field.get_if");
    Agni::Function getIfFn{};
    getIfFn.m_Name = "Field.get_if";
    getIfFn.m_Builtin = true;
    getIfFn.m_BuiltinSlot = k_GetIfSlot;
    unit->m_Module.m_Functions.push_back(std::move(getIfFn));
    auto* getIfPtr = &unit->m_Module.m_Functions.back();
    program.m_BuiltinDeclarations[k_GetIfSlot] = getIfPtr;
    program.m_Units.push_back(std::move(unit));

    const auto k_MakeGetIfCall = [&](bool sideEffect) -> Agni::E
    {
        auto call = Agni::MakeExpr();
        call->m_Kind = Agni::Expr::Kind::Call;
        call->m_Type = Agni::Type::Compose(Agni::Type::Form::Optional,
                                           Agni::Type::Compose(Agni::Type::Form::SharedReference, Agni::Type{"i32"}));
        const auto k_Ic = std::make_shared<Agni::InstanceCall>();
        k_Ic->m_Generic = getIfPtr;
        k_Ic->m_Args = {Agni::Type{"Rec"}, Agni::Type{"u64"}, Agni::Type{"i32"}};
        call->m_InstanceCall = k_Ic;
        auto fieldVar = Agni::MakeExpr();
        fieldVar->m_Kind = Agni::Expr::Kind::Name;
        fieldVar->m_Symbol = 1;
        call->m_Args.push_back(std::move(fieldVar));
        auto obj = Agni::MakeExpr();
        obj->m_Type = Agni::Type::Compose(Agni::Type::Form::SharedReference, Agni::Type{"Rec"});
        if (sideEffect)
        {
            obj->m_Kind = Agni::Expr::Kind::Call;
            obj->m_LinkName = "next_rec";
        }
        else
        {
            obj->m_Kind = Agni::Expr::Kind::Name;
            obj->m_Symbol = 2;
        }
        call->m_Args.push_back(std::move(obj));
        return call;
    };

    Agni::Function fn{};
    fn.m_Name = "get_if_test";
    fn.m_LinkName = "get_if_test";
    fn.m_Result = Agni::Type{"void"};
    auto cf = Agni::MakeStmt();
    cf->m_Kind = Agni::Stmt::Kind::ConstFor;
    cf->m_Symbol = 1;
    cf->m_ConstFor = std::make_shared<Agni::Stmt::ConstForInfo>();
    cf->m_ConstFor->m_Kind = Agni::Stmt::ConstForInfo::Kind::Fields;
    cf->m_ConstFor->m_TargetType = Agni::Type{"Rec"};
    auto cfBody = Agni::MakeStmt();
    cfBody->m_Kind = Agni::Stmt::Kind::Block;

    auto pureIfLet = Agni::MakeStmt();
    pureIfLet->m_Kind = Agni::Stmt::Kind::IfLet;
    pureIfLet->m_Condition = k_MakeGetIfCall(false);
    pureIfLet->m_Body = Agni::MakeStmt();
    pureIfLet->m_Body->m_Kind = Agni::Stmt::Kind::Block;
    auto effIfLet = Agni::MakeStmt();
    effIfLet->m_Kind = Agni::Stmt::Kind::IfLet;
    effIfLet->m_Condition = k_MakeGetIfCall(true);
    effIfLet->m_Body = Agni::MakeStmt();
    effIfLet->m_Body->m_Kind = Agni::Stmt::Kind::Block;
    auto effVal = Agni::MakeStmt();
    effVal->m_Kind = Agni::Stmt::Kind::Expression;
    effVal->m_Expr = k_MakeGetIfCall(true);
    cfBody->m_Statements.push_back(std::move(pureIfLet));
    cfBody->m_Statements.push_back(std::move(effIfLet));
    cfBody->m_Statements.push_back(std::move(effVal));
    cf->m_Body = std::move(cfBody);
    fn.m_Body = std::move(cf);

    Agni::Partition partition;
    Agni::Instantiator inst(program, partition, Agni::InstanceCounters{});
    const Agni::Function* exp = inst.ExpandConcrete(fn, 0);
    if (!exp || !exp->m_Body || exp->m_Body->m_Statements.size() != 1)
    {
        return Fail("CR-310: unexpected expansion") == 0;
    }
    const auto& stmts = exp->m_Body->m_Statements[0]->m_Statements;
    if (stmts[0]->m_Kind != Agni::Stmt::Kind::Block || !stmts[0]->m_Statements.empty())
    {
        return Fail("CR-310: pure mismatched get_if must erase to empty block") == 0;
    }
    if (stmts[1]->m_Kind != Agni::Stmt::Kind::Block || stmts[1]->m_Statements.size() != 1 ||
        !stmts[1]->m_Statements[0]->m_Expr || stmts[1]->m_Statements[0]->m_Expr->m_LinkName != "next_rec")
    {
        return Fail("CR-310: side-effecting mismatched get_if in IfLet must evaluate receiver") == 0;
    }
    const auto& valExpr = *stmts[2]->m_Expr;
    if (valExpr.m_Kind != Agni::Expr::Kind::Match || valExpr.m_Args.size() != 1 ||
        valExpr.m_Args[0]->m_Kind != Agni::Expr::Kind::Present ||
        valExpr.m_Args[0]->m_Args[0]->m_LinkName != "next_rec")
    {
        return Fail("CR-310: side-effecting mismatched get_if value must evaluate receiver") == 0;
    }
    return true;
}

auto TestMetaResolutionScalarBound() -> bool
{
    // CR-311: explicit bound `T: ops::Mul<T>` on f32 lowers to built-in `*`.
    Agni::Program program;
    const auto k_Src = MakeSourceFile();
    auto unit = std::make_unique<Agni::Unit>();
    unit->m_Source = k_Src.get();
    unit->m_Module.m_Name = "m";
    Agni::Interface mulIface{};
    mulIface.m_Name = "Mul";
    program.m_LangInterfaces[static_cast<size_t>(Agni::LangItem::Mul)] = &mulIface;
    program.m_Structures = std::make_unique<Agni::StringUnorderedMap<Agni::Structure*>>();
    program.m_Enumerations = std::make_unique<Agni::StringUnorderedMap<Agni::Enumeration*>>();

    Agni::Function fn{};
    fn.m_Name = "mul_same";
    fn.m_LinkName = "mul_same";
    Agni::GenericParam gp;
    gp.m_Name = "T";
    fn.m_Generics.push_back(gp);
    fn.m_Result = MakeParamType("T");
    auto call = Agni::MakeExpr();
    call->m_Kind = Agni::Expr::Kind::Call;
    call->m_Text = "mul";
    call->m_LinkName = "agni_bound$Mul.mul";
    call->m_BoundInterface = &mulIface;
    call->m_BoundArguments =
        std::make_shared<const std::vector<Agni::Type>>(std::vector<Agni::Type>{MakeParamType("T")});
    call->m_Type = MakeParamType("T");
    auto a = Agni::MakeExpr();
    a->m_Kind = Agni::Expr::Kind::Name;
    a->m_Type = MakeParamType("T");
    auto b = Agni::MakeExpr();
    b->m_Kind = Agni::Expr::Kind::Name;
    b->m_Type = MakeParamType("T");
    call->m_Args.push_back(std::move(a));
    call->m_Args.push_back(std::move(b));
    fn.m_Body = Agni::MakeStmt();
    fn.m_Body->m_Kind = Agni::Stmt::Kind::Expression;
    fn.m_Body->m_Expr = std::move(call);
    unit->m_Module.m_Functions.push_back(std::move(fn));
    const auto* fnPtr = &unit->m_Module.m_Functions.back();
    program.m_Units.push_back(std::move(unit));

    Agni::Partition partition;
    Agni::Instantiator inst(program, partition, Agni::InstanceCounters{});
    const auto k_Ic = std::make_shared<Agni::InstanceCall>();
    k_Ic->m_Generic = fnPtr;
    k_Ic->m_Args = {Agni::Type{"f32"}};
    const size_t k_Idx = inst.Instantiate(k_Ic, {}, 0);
    if (partition.m_Instances.size() <= k_Idx || !partition.m_Instances[k_Idx]->m_Body ||
        !partition.m_Instances[k_Idx]->m_Body->m_Expr)
    {
        return Fail("CR-311: instantiation failed") == 0;
    }
    const auto& lowered = *partition.m_Instances[k_Idx]->m_Body->m_Expr;
    return lowered.m_Kind == Agni::Expr::Kind::Binary && lowered.m_Text == "*" && lowered.m_Type == Agni::Type{"f32"};
}

auto TestMetaMethodPinRejected() -> bool
{
    // CR-312: Method.as_fn rejects methods with `pin` parameters and accepts plain ones.
    Agni::Program program;
    const auto k_Src = MakeSourceFile();
    auto unit = std::make_unique<Agni::Unit>();
    unit->m_Source = k_Src.get();
    unit->m_Module.m_Name = "m";
    program.m_Structures = std::make_unique<Agni::StringUnorderedMap<Agni::Structure*>>();
    Agni::Structure st{};
    st.m_Name = "PinHost";
    st.m_ModuleName = "m";
    st.m_Type = Agni::Type{"PinHost"};
    program.m_Structures->emplace("PinHost", &st);

    const uint8_t k_AsFnSlot = FindBuiltinSlot(Agni::BuiltinFamily::Meta, "Method.as_fn");
    Agni::Function asFnBuiltin{};
    asFnBuiltin.m_Name = "Method.as_fn";
    asFnBuiltin.m_Builtin = true;
    asFnBuiltin.m_BuiltinSlot = k_AsFnSlot;

    Agni::Function pinnedMethod{};
    pinnedMethod.m_Name = "PinHost.pinned";
    pinnedMethod.m_LinkName = "m$PinHost.pinned";
    pinnedMethod.m_MethodType = Agni::Type{"PinHost"};
    Agni::Parameter pinParam{};
    pinParam.m_Name = "self";
    pinParam.m_Type = Agni::Type::Compose(Agni::Type::Form::MutableReference, Agni::Type{"PinHost"});
    pinParam.m_Pinning = true;
    pinnedMethod.m_Parameters.push_back(pinParam);
    pinnedMethod.m_Result = Agni::Type{"void"};

    Agni::Function plainMethod{};
    plainMethod.m_Name = "PinHost.plain";
    plainMethod.m_LinkName = "m$PinHost.plain";
    plainMethod.m_MethodType = Agni::Type{"PinHost"};
    Agni::Parameter plainParam{};
    plainParam.m_Name = "self";
    plainParam.m_Type = Agni::Type::Compose(Agni::Type::Form::MutableReference, Agni::Type{"PinHost"});
    plainMethod.m_Parameters.push_back(plainParam);
    plainMethod.m_Result = Agni::Type{"void"};

    unit->m_Module.m_Functions.push_back(std::move(asFnBuiltin));
    unit->m_Module.m_Functions.push_back(std::move(pinnedMethod));
    unit->m_Module.m_Functions.push_back(std::move(plainMethod));
    const auto* asFnPtr = &unit->m_Module.m_Functions[0];
    program.m_BuiltinDeclarations[k_AsFnSlot] = asFnPtr;
    program.m_Units.push_back(std::move(unit));

    const Agni::Type k_FnType = Agni::Type::FunctionPointer(
        {Agni::Type::Compose(Agni::Type::Form::MutableReference, Agni::Type{"PinHost"})}, Agni::Type{"void"});

    Agni::Function fn{};
    fn.m_Name = "pin_test";
    fn.m_LinkName = "pin_test";
    fn.m_Result = Agni::Type{"void"};
    auto cf = Agni::MakeStmt();
    cf->m_Kind = Agni::Stmt::Kind::ConstFor;
    cf->m_Symbol = 1;
    cf->m_ConstFor = std::make_shared<Agni::Stmt::ConstForInfo>();
    cf->m_ConstFor->m_Kind = Agni::Stmt::ConstForInfo::Kind::Methods;
    cf->m_ConstFor->m_TargetType = Agni::Type{"PinHost"};
    auto call = Agni::MakeExpr();
    call->m_Kind = Agni::Expr::Kind::Call;
    call->m_Type = Agni::Type::Compose(Agni::Type::Form::Optional, k_FnType);
    const auto k_Ic = std::make_shared<Agni::InstanceCall>();
    k_Ic->m_Generic = asFnPtr;
    k_Ic->m_Args = {Agni::Type{"PinHost"}, k_FnType};
    call->m_InstanceCall = k_Ic;
    auto mVar = Agni::MakeExpr();
    mVar->m_Kind = Agni::Expr::Kind::Name;
    mVar->m_Symbol = 1;
    call->m_Args.push_back(std::move(mVar));
    auto cfBody = Agni::MakeStmt();
    cfBody->m_Kind = Agni::Stmt::Kind::Expression;
    cfBody->m_Expr = std::move(call);
    cf->m_Body = std::move(cfBody);
    fn.m_Body = std::move(cf);

    Agni::Partition partition;
    Agni::Instantiator inst(program, partition, Agni::InstanceCounters{});
    const Agni::Function* exp = inst.ExpandConcrete(fn, 0);
    if (!exp || !exp->m_Body || exp->m_Body->m_Statements.size() != 2)
    {
        return Fail("CR-312: expected 2 expanded method entries") == 0;
    }
    const auto& r0 = *exp->m_Body->m_Statements[0]->m_Expr;
    const auto& r1 = *exp->m_Body->m_Statements[1]->m_Expr;
    return r0.m_Kind == Agni::Expr::Kind::Null && r1.m_Kind == Agni::Expr::Kind::Present;
}

auto TestDynConformanceWalkFiltersNonSlots() -> bool
{
    // CR-315: exclude async, associated, by-value self, generic, and Self-in-signature requirements.
    Agni::Program program;
    Agni::Interface iface{};
    iface.m_Name = "Mixed";

    const auto k_MakeReq = [](const char* name, bool hasSelf, bool refSelf, bool asyncFn, bool generic,
                              const Agni::Type& ret) -> Agni::Function
    {
        Agni::Function r{};
        r.m_Name = name;
        r.m_AsyncFunction = asyncFn;
        if (hasSelf)
        {
            Agni::Parameter p{};
            p.m_Name = "self";
            p.m_Type = refSelf ? Agni::Type::Compose(Agni::Type::Form::SharedReference, Agni::Type{"Self"})
                               : Agni::Type{"Self"};
            r.m_Parameters.push_back(p);
        }
        else
        {
            r.m_AssociatedSyntax = true;
        }
        if (generic)
        {
            Agni::GenericParam gp;
            gp.m_Name = "U";
            r.m_Generics.push_back(gp);
        }
        r.m_Result = ret;
        return r;
    };

    iface.m_Requirements.push_back(k_MakeReq("ok", true, true, false, false, Agni::Type{"i32"}));
    iface.m_Requirements.push_back(k_MakeReq("assoc", false, false, false, false, Agni::Type{"i32"}));
    iface.m_Requirements.push_back(k_MakeReq("by_val", true, false, false, false, Agni::Type{"i32"}));
    iface.m_Requirements.push_back(k_MakeReq("async_req", true, true, true, false, Agni::Type{"i32"}));
    iface.m_Requirements.push_back(k_MakeReq("gen_req", true, true, false, true, Agni::Type{"i32"}));
    iface.m_Requirements.push_back(k_MakeReq("ret_self", true, true, false, false, Agni::Type{"Self"}));

    std::vector<std::unique_ptr<Agni::Function>> impls;
    for (const auto& req : iface.m_Requirements)
    {
        auto fn = std::make_unique<Agni::Function>();
        fn->m_Name = req.m_Name;
        program.m_ConformanceMethods.emplace(std::make_tuple(&iface, std::string("Impl"), std::string(), req.m_Name),
                                             std::pair<Agni::Function*, const Agni::Module*>{fn.get(), nullptr});
        impls.push_back(std::move(fn));
    }

    Agni::Expr cast{};
    cast.m_Kind = Agni::Expr::Kind::Cast;
    cast.m_DynInterface = &iface;
    auto arg = Agni::MakeExpr();
    arg->m_Type = Agni::Type::Compose(Agni::Type::Form::SharedReference, Agni::Type{"Impl"});
    cast.m_Args.push_back(std::move(arg));

    std::vector<std::string> visited;
    Agni::ReachInternal::ForEachDynConformanceMethod(program, cast,
                                                     [&](const Agni::Function* m)
                                                     {
                                                         visited.push_back(m->m_Name);
                                                     });
    return visited == std::vector<std::string>{"ok"};
}
} // namespace

auto main() -> int
{
    Agni::Program program;
    program.m_Units.emplace_back(std::make_unique<Agni::Unit>());
    program.m_Units.emplace_back(std::make_unique<Agni::Unit>());
    program.m_Units[1]->m_ShippedStd = true;
    Agni::Partition partition;
    const Agni::Function k_Generic{};
    Agni::Instantiator inst(program, partition, Agni::InstanceCounters{});
    constexpr size_t k_Count = 8;
    for (size_t i = 0; i < k_Count; ++i)
    {
        auto& f = *partition.m_Instances.emplace_back(std::make_unique<Agni::Function>());
        f.m_LinkName = "fn" + std::to_string(i);
        f.m_Result = Agni::Type{"i32"};
        partition.m_InstanceUnits.push_back(i == 4 ? 0 : 1);
        inst.m_Templates.push_back(&k_Generic);
    }
    inst.m_Callees.resize(k_Count);
    inst.m_CalleeUnits.resize(k_Count);
    inst.m_ArgsOf.resize(k_Count);
    // A standard-library cycle remains shareable until a member reaches
    // user code. Body references can contribute edges independently of the
    // generic instance graph.
    inst.m_Callees[0] = {1};
    inst.m_Callees[1] = {2};
    inst.m_Callees[2] = {0};
    inst.m_Callees[3] = {0};
    AddCall(*partition.m_Instances[5], "fn3");
    AddCall(*partition.m_Instances[6], "unresolved");
    const auto k_Classify = [&]
    {
        return Agni::ClassifyStandardInstances(program, inst, partition);
    };
    if (k_Classify() != std::vector<bool>{true, true, true, true, false, true, false, true})
    {
        return Fail("cycle, root unit or unknown external");
    }
    inst.m_CalleeUnits[2].insert(0);
    if (k_Classify() != std::vector<bool>{false, false, false, false, false, false, false, true})
    {
        return Fail("transitive user dependency crossed a shared shard");
    }
    inst.m_CalleeUnits[2].clear();
    inst.m_ArgsOf[2].emplace_back("unknown_user_type");
    if (k_Classify()[0])
    {
        return Fail("unknown nominal argument classified as standard");
    }
    inst.m_ArgsOf[2].clear();
    AddCall(*partition.m_Instances[6], "agni_rt_probe");
    if (!k_Classify()[6])
    {
        return Fail("runtime symbol rejected");
    }
    auto& cast = *partition.m_Instances[6]->m_Body->m_Expr;
    cast.m_Kind = Agni::Expr::Kind::Cast;
    cast.m_CastType = Agni::Type{"i32"};
    cast.m_LinkName = "agni_vt$example";
    cast.m_FieldNames = {"", "fn3"};
    if (!k_Classify()[6])
    {
        return Fail("resolved standard vtable slot rejected");
    }
    cast.m_FieldNames = {"fn4"};
    if (k_Classify()[6])
    {
        return Fail("user vtable slot classified as standard");
    }
    cast.m_FieldNames = {"agni_rt_probe"};
    if (k_Classify()[6])
    {
        return Fail("runtime symbol accepted as a vtable slot");
    }
    if (!TestBodySharingUpdateBase() || !TestConstStructFoldAndRawPlace() || !TestConstForLoopInitOrder() ||
        !TestExpandingGenericsConstFor() || !TestMaxSymbolLinearScaling() ||
        !TestExpandedFunctionUnitsAndAsyncRebind() || !TestPartitionDestructorClearsBoundAsyncOp() ||
        !TestMetaFieldGetIfSideEffects() || !TestMetaResolutionScalarBound() || !TestMetaMethodPinRejected() ||
        !TestDynConformanceWalkFiltersNonSlots())
    {
        return 1;
    }
    return 0;
}
