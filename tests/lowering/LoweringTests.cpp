#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "base/StringHash.hpp"
#include "ir/Builder.hpp"
#include "ir/TextSink.hpp"
#include "lowering/api/Emit.hpp"
#include "lowering/api/Lower.hpp"
#include "lowering/api/Options.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/Partition.hpp"
#include "source/SourceFile.hpp"
#include "Target.hpp"

namespace
{
auto AddFunction(Agni::Program& program, Agni::Partition& partition, const std::string& name) -> Agni::Function&
{
    if (!program.m_Structures)
    {
        program.m_Structures = std::make_unique<Agni::StringUnorderedMap<Agni::Structure*>>();
    }
    if (!program.m_Enumerations)
    {
        program.m_Enumerations = std::make_unique<Agni::StringUnorderedMap<Agni::Enumeration*>>();
    }
    if (!program.m_NominalLayouts)
    {
        program.m_NominalLayouts = std::make_unique<Agni::StringUnorderedMap<Agni::StorageLayout>>();
    }
    if (!program.m_NominalDepths)
    {
        program.m_NominalDepths = std::make_unique<Agni::StringUnorderedMap<size_t>>();
    }
    const auto k_Index = program.m_Units.size();
    auto& unit = *program.m_Units.emplace_back(std::make_unique<Agni::Unit>());
    unit.m_Storage = std::make_unique<Agni::Source>();
    unit.m_Source = unit.m_Storage.get();
    unit.m_Source->m_Path = "src/" + name + ".agni";
    unit.m_Module.m_Functions.reserve(4);
    auto& function = unit.m_Module.m_Functions.emplace_back();
    function.m_Name = name;
    function.m_LinkName = name;
    function.m_Body = Agni::MakeStmt();
    function.m_Body->m_Kind = Agni::Stmt::Kind::Block;
    function.m_Result = Agni::Type("void");
    function.m_Span = {0, 128};
    partition.m_Functions.emplace(function.m_LinkName, &function);
    partition.m_FunctionUnits.emplace(&function, k_Index);
    partition.m_UnitBuckets.push_back(1);
    return function;
}

void Call(Agni::Function& caller, const Agni::Function& callee)
{
    auto& statement = *caller.m_Body->m_Statements.emplace_back(Agni::MakeStmt());
    statement.m_Kind = Agni::Stmt::Kind::Expression;
    statement.m_Expr = Agni::MakeExpr();
    statement.m_Expr->m_Kind = Agni::Expr::Kind::Call;
    statement.m_Expr->m_LinkName = callee.m_LinkName;
    statement.m_Expr->m_Type = callee.m_Result;
}

[[nodiscard]]
auto CheckLowering() -> bool
{
    Agni::Program program;
    Agni::Partition partition;
    const auto& function = AddFunction(program, partition, "probe");
    auto& cgu = partition.m_Cgus.emplace_back();
    cgu.m_Fns.push_back({0, &function});

    Agni::LoweringOptions options;
    options.m_Remap.emplace_back("src", "mapped");
    const auto& target = *program.m_Target;
    Agni::Lowering::IrTypes types;
    Agni::Lowering::TextSink sink(types, target.m_LlvmDatalayout, target.m_LlvmTriple);
    const auto k_Outcome = Agni::Lowering::Lower(program, partition, 0, options, types, sink);
    const auto& kCounts = k_Outcome.m_Counts;
    const auto k_Text = sink.Finish();
    const auto k_Ir = Agni::LlvmIr(program, partition, 0, options);
    // TextSink renders each byte of "mapped/probe.agni" as a hex escape.
    constexpr auto k_Source = R"(\6d\61\70\70\65\64\2f\70\72\6f\62\65\2e\61\67\6e\69\00)";
    if (!k_Outcome.Ok() || !k_Ir.Ok() || types.m_OnNamed || kCounts.m_Functions != 1 || kCounts.m_Instructions != 1 ||
        !kCounts.m_CrossUnitCallees.empty() || k_Text != k_Ir.m_Text ||
        k_Text.find(std::string("target triple = \"") + target.m_LlvmTriple + "\"\n") == std::string::npos ||
        k_Text.find(k_Source) == std::string::npos ||
        k_Text.find("define internal void @probe()") == std::string::npos ||
        k_Text.find("  ret void\n") == std::string::npos)
    {
        std::fputs(k_Text.c_str(), stderr);
        return false;
    }
    // Unreferenced definitions are not roots in whole-program mode.
    cgu.m_WholeProgram = true;
    const auto k_Whole = Agni::LlvmIr(program, partition, 0, options);
    return k_Whole.Ok() && k_Whole.m_Text.find("@probe(") == std::string::npos;
}

[[nodiscard]]
auto CheckImports() -> bool
{
    Agni::Program program;
    Agni::Partition partition;
    partition.m_CrossUnitInline = true;
    auto& root = AddFunction(program, partition, "root");
    auto& outer = AddFunction(program, partition, "outer");
    auto& inner = AddFunction(program, partition, "inner");
    outer.m_PublicSymbol = true;
    inner.m_PublicSymbol = true;
    partition.m_Cgus.emplace_back().m_Fns.push_back({0, &root});
    Call(root, outer);
    Call(root, outer);
    Call(outer, inner);

    const auto& target = *program.m_Target;
    const auto k_Check = [&](const std::vector<std::string>& expected, const std::string& declaration)
    {
        Agni::Lowering::IrTypes types;
        Agni::Lowering::TextSink sink(types, target.m_LlvmDatalayout, target.m_LlvmTriple);
        const auto k_Outcome = Agni::Lowering::Lower(program, partition, 0, {}, types, sink);
        const auto k_Text = sink.Finish();
        if (!k_Outcome.Ok() || k_Outcome.m_Counts.m_CrossUnitCallees != expected ||
            k_Text.find(declaration) == std::string::npos)
        {
            std::fputs(k_Text.c_str(), stderr);
            return false;
        }
        return true;
    };

    // A repeated call imports a single definition. The next depth keeps
    // the external symbol, but still contributes a sorted cache dependency.
    auto& budget = partition.m_CrossUnitBudget;
    budget.m_RootMaxDepth = 1;
    if (!k_Check({"inner", "outer"}, "declare hidden void @inner()"))
    {
        return false;
    }
    budget.m_RootMaxDepth = 2;
    if (!k_Check({"inner", "outer"}, "define internal void @inner.copy()"))
    {
        return false;
    }
    // Each body spans 128 bytes. Charge the first imported body once,
    // even though both call sites resolve to its definition.
    budget.m_MaxBytesPerCgu = 255;
    if (!k_Check({"inner", "outer"}, "declare hidden void @inner()"))
    {
        return false;
    }
    budget.m_MaxBytesPerCgu = 256;
    if (!k_Check({"inner", "outer"}, "define internal void @inner.copy()"))
    {
        return false;
    }
    budget.m_MaxClonesPerCgu = 1;
    if (!k_Check({"inner", "outer"}, "declare hidden void @inner()"))
    {
        return false;
    }
    budget.m_MaxClonesPerCgu = 0;
    if (!k_Check({"outer"}, "declare hidden void @outer()"))
    {
        return false;
    }
    outer.m_InlineHint = "inline";
    if (!k_Check({"inner", "outer"}, "define internal void @outer.copy()"))
    {
        return false;
    }
    budget.m_HotMaxBytesPerCgu = 127;
    if (!k_Check({"outer"}, "declare hidden void @outer()"))
    {
        return false;
    }
    budget.m_HotMaxBytesPerCgu = 128;
    if (!k_Check({"inner", "outer"}, "define internal void @outer.copy()"))
    {
        return false;
    }
    budget.m_HotMaxClonesPerCgu = 0;
    budget.m_HotMaxBytesPerCgu = budget.m_LoopHotMaxBytes;
    if (!k_Check({"outer"}, "declare hidden void @outer()"))
    {
        return false;
    }

    // Tiny copies consume neither pool. Required private definitions must
    // still be copied even when both budgets are exhausted.
    outer.m_Span.m_End = budget.m_TinyCalleeMaxBytes;
    inner.m_PublicSymbol = false;
    if (!k_Check({"inner", "outer"}, "define internal void @inner()"))
    {
        return false;
    }
    // Loop eligibility is local to direct calls. The cache marker must
    // survive a refused copy as well as an admitted one.
    auto loop = Agni::MakeStmt();
    loop->m_Kind = Agni::Stmt::Kind::For;
    loop->m_Body = std::move(root.m_Body);
    root.m_Body = std::move(loop);
    outer.m_InlineHint.clear();
    outer.m_Span.m_End = budget.m_RootCalleeMaxBytes + 1;
    if (!k_Check({"*outer"}, "declare hidden void @outer()"))
    {
        return false;
    }
    budget.m_HotMaxClonesPerCgu = 1;
    if (!k_Check({"*outer", "inner"}, "define internal void @outer.copy()"))
    {
        return false;
    }

    inner.m_SummarySkipped = true;
    Agni::Lowering::IrTypes types;
    Agni::Lowering::TextSink sink(types, target.m_LlvmDatalayout, target.m_LlvmTriple);
    const auto k_Stale = Agni::Lowering::Lower(program, partition, 0, {}, types, sink);
    return k_Stale.SummaryStale() && !types.m_OnNamed;
}

[[nodiscard]]
auto CheckDropQueue() -> bool
{
    Agni::Program program;
    Agni::Partition partition;
    auto& root = AddFunction(program, partition, "release");
    partition.m_Cgus.emplace_back().m_Fns.push_back({0, &root});
    // The array helper creates another drop request while the queue is
    // being drained. Its element helper owns the erased payload pointer.
    auto& parameter = root.m_Parameters.emplace_back();
    parameter.m_Symbol = 0;
    parameter.m_Name = "items";
    parameter.m_Type = Agni::Type::Array(Agni::Type::Compose(Agni::Type::Form::Owner, Agni::Type("i32")), 2);

    const auto& target = *program.m_Target;
    Agni::Lowering::IrTypes types;
    Agni::Lowering::TextSink sink(types, target.m_LlvmDatalayout, target.m_LlvmTriple);
    const auto k_Outcome = Agni::Lowering::Lower(program, partition, 0, {}, types, sink);
    const auto k_Text = sink.Finish();
    if (!k_Outcome.Ok() || k_Outcome.m_Counts.m_Functions != 3 ||
        k_Text.find("call void @agni_deallocate(") == std::string::npos ||
        k_Text.find(R"ir(call void @"agni_drop$(own (i32))[2]")ir") == std::string::npos ||
        k_Text.find(R"ir(call void @"agni_drop$own (i32)")ir") == std::string::npos)
    {
        std::fputs(k_Text.c_str(), stderr);
        return false;
    }
    return true;
}

[[nodiscard]]
auto CheckPointerThunk() -> bool
{
    using Agni::Type;
    Agni::Program program;
    Agni::Partition partition;
    auto& root = AddFunction(program, partition, "adapt");
    partition.m_Cgus.emplace_back().m_Fns.push_back({0, &root});
    // Coercing the same pointer twice must register one thunk. Its
    // signature forwards both the scalar and the indirectly passed array.
    const std::vector<Type> k_Parameters{Type("i32"), Type::Array(Type("u8"), 36)};
    auto& parameter = root.m_Parameters.emplace_back();
    parameter.m_Symbol = 0;
    parameter.m_Name = "callback";
    parameter.m_Type = Type::Compose(Type::Form::SharedReference, Type::FunctionPointer(k_Parameters, Type("i32")));
    for (int i = 0; i < 2; ++i)
    {
        auto& statement = *root.m_Body->m_Statements.emplace_back(Agni::MakeStmt());
        statement.m_Kind = Agni::Stmt::Kind::Discard;
        statement.m_Expr = Agni::MakeExpr();
        auto& cast = *statement.m_Expr;
        cast.m_Kind = Agni::Expr::Kind::Cast;
        cast.m_Type =
            Type::Compose(Type::Form::SharedReference, Type::FnInterfaceType("Fn", k_Parameters, Type("i32")));
        cast.m_LinkName = std::string(Agni::k_FnPointerVtable);
        auto& local = *cast.m_Args.emplace_back(Agni::MakeExpr());
        local.m_Kind = Agni::Expr::Kind::Name;
        local.m_Type = parameter.m_Type;
        local.m_Symbol = parameter.m_Symbol;
        local.m_IsPlace = true;
    }

    const auto& target = *program.m_Target;
    Agni::Lowering::IrTypes types;
    Agni::Lowering::TextSink sink(types, target.m_LlvmDatalayout, target.m_LlvmTriple);
    const auto k_Outcome = Agni::Lowering::Lower(program, partition, 0, {}, types, sink);
    const auto k_Text = sink.Finish();
    if (!k_Outcome.Ok() || k_Outcome.m_Counts.m_Functions != 2 || k_Text.find("agni_fnthunk$") == std::string::npos ||
        k_Text.find("call i32 %") == std::string::npos ||
        k_Text.find("(i32 %a0, ptr nonnull noundef dereferenceable(36) %a1)") == std::string::npos)
    {
        std::fputs(k_Text.c_str(), stderr);
        return false;
    }
    return true;
}

[[nodiscard]]
auto CheckFaultRouting() -> bool
{
    Agni::Program program;
    Agni::Partition partition;
    AddFunction(program, partition, "root");
    auto& cgu = partition.m_Cgus.emplace_back();
    Agni::LoweringOptions options;
    options.m_Test = true;
    options.m_VerifyFault = true;
    const auto k_Plain = Agni::LlvmIr(program, partition, 0, options);
    if (!k_Plain.Ok() || k_Plain.m_Text.find("@agni.fault") != std::string::npos)
    {
        return false;
    }
    options.m_FatalFault = true;
    const auto k_Worker = Agni::LlvmIr(program, partition, 0, options);
    if (!k_Worker.Ok() || k_Worker.m_Text.find("define internal void @agni.fault.fatal()") == std::string::npos ||
        k_Worker.m_Text.find("@agni.fault()") != std::string::npos)
    {
        return false;
    }
    cgu.m_Entry = true;
    options.m_FatalFault = false;
    const auto k_Entry = Agni::LlvmIr(program, partition, 0, options);
    return k_Entry.Ok() && k_Entry.m_Text.find("define internal void @agni.fault()") != std::string::npos &&
           k_Entry.m_Text.find("@agni.fault.fatal()") == std::string::npos;
}

[[nodiscard]]
auto CheckSysvNullablePointerRegisters() -> bool
{
    using Agni::Type;
    const auto* sysv = Agni::FindTarget("linux-x64");
    const auto* win64 = Agni::FindTarget("windows-x64");
    if (!sysv || !win64)
    {
        return false;
    }
    const auto k_Emit = [](const Agni::TargetDescription& target) -> std::string
    {
        Agni::Program program;
        program.m_Target = &target;
        Agni::Partition partition;
        auto& root = AddFunction(program, partition, "caller");
        program.m_Order = {0};
        auto& unit = *program.m_Units[0];
        unit.m_Module.m_Structures.reserve(4);
        auto& twoWord = unit.m_Module.m_Structures.emplace_back();
        twoWord.m_Name = "TwoWord";
        twoWord.m_CLayout = true;
        twoWord.m_Fields.push_back({"x", Type("i64"), {}});
        twoWord.m_Fields.push_back({"y", Type("i64"), {}});
        twoWord.m_Type = Type("TwoWord");
        program.m_Structures->emplace("TwoWord", &twoWord);
        program.m_NominalLayouts->emplace("TwoWord", Agni::StorageLayout{16, 8});
        partition.m_MemoryNames.insert(twoWord.m_Name);

        auto& ext = unit.m_Module.m_Functions.emplace_back();
        ext.m_Name = "null3_two";
        ext.m_LinkName = "null3_two";
        ext.m_CAbi = Agni::Function::CAbi::Extern;
        ext.m_Abi = Agni::Abi::C;
        ext.m_Result = Type("i64");
        const Type k_NullablePtr = Type::Compose(Type::Form::Optional, Type::Compose(Type::Form::Pointer, Type("i32")));
        for (const char* name : {"a", "b", "c"})
        {
            Agni::Parameter p{};
            p.m_Name = name;
            p.m_Type = k_NullablePtr;
            ext.m_Parameters.push_back(std::move(p));
        }
        Agni::Parameter last{};
        last.m_Name = "w";
        last.m_Type = Type("TwoWord");
        ext.m_Parameters.push_back(std::move(last));
        partition.m_Functions.emplace(ext.m_LinkName, &ext);
        partition.m_FunctionUnits.emplace(&ext, 0);

        auto& callStmt = *root.m_Body->m_Statements.emplace_back(Agni::MakeStmt());
        callStmt.m_Kind = Agni::Stmt::Kind::Discard;
        callStmt.m_Expr = Agni::MakeExpr();
        auto& call = *callStmt.m_Expr;
        call.m_Kind = Agni::Expr::Kind::Call;
        call.m_LinkName = ext.m_LinkName;
        call.m_Type = Type("i64");
        int symbol = 0;
        for (const auto& p : ext.m_Parameters)
        {
            Agni::Parameter callerParam{};
            callerParam.m_Symbol = symbol;
            callerParam.m_Name = p.m_Name;
            callerParam.m_Type = p.m_Type;
            root.m_Parameters.push_back(std::move(callerParam));

            auto& arg = *call.m_Args.emplace_back(Agni::MakeExpr());
            arg.m_Kind = Agni::Expr::Kind::Name;
            arg.m_Symbol = symbol;
            arg.m_Type = p.m_Type;
            arg.m_IsPlace = true;
            ++symbol;
        }
        partition.m_Cgus.emplace_back().m_Fns.push_back({0, &root});
        const auto k_Ir = Agni::LlvmIr(program, partition, 0, {});
        return k_Ir.Ok() ? k_Ir.m_Text : std::string{};
    };
    const std::string k_SysvIr = k_Emit(*sysv);
    const std::string k_Win64Ir = k_Emit(*win64);
    // On SysV, 3 nullable pointers consume 3 integer registers (leaving 3 free), so the
    // 16-byte TwoWord integer record fits in registers (i64, i64) instead of byval stack.
    if (k_SysvIr.find("declare i64 @null3_two(ptr, ptr, ptr, i64, i64)") == std::string::npos ||
        k_SysvIr.find("byval(") != std::string::npos)
    {
        std::fputs(k_SysvIr.c_str(), stderr);
        return false;
    }
    // Win64 control: 16-byte TwoWord passes indirectly as ptr without byval.
    if (k_Win64Ir.find("declare i64 @null3_two(ptr, ptr, ptr, ptr)") == std::string::npos)
    {
        std::fputs(k_Win64Ir.c_str(), stderr);
        return false;
    }
    return true;
}

[[nodiscard]]
auto CheckPointerThunkSretAlignment() -> bool
{
    using Agni::Type;
    Agni::Program program;
    Agni::Partition partition;
    auto& root = AddFunction(program, partition, "sret_thunks");
    auto& unit = *program.m_Units[0];
    unit.m_Module.m_Structures.reserve(4);
    const auto k_MakeRecord = [&](const char* name, unsigned long long align) -> Type
    {
        auto& record = unit.m_Module.m_Structures.emplace_back();
        record.m_Name = name;
        record.m_Fields.push_back({"bytes", Type::Array(Type("u8"), 36), {}});
        Agni::BuiltinAnnotation ann{};
        ann.m_Space = "layout";
        ann.m_Name = "align";
        ann.m_Number = align;
        record.m_Annotations.push_back(std::move(ann));
        record.m_Type = Type(name);
        program.m_Structures->emplace(name, &record);
        const uint64_t k_Size = ((36 + align - 1) / align) * align;
        program.m_NominalLayouts->emplace(name, Agni::StorageLayout{k_Size, align});
        return Type(name);
    };
    const Type k_Align4 = k_MakeRecord("Ret.Align", 4);
    const Type k_Align16 = k_MakeRecord("Ret_Align", 16);
    const auto k_AddCoerce = [&](int symbol, const char* paramName, const Type& ret)
    {
        const std::vector<Type> k_EmptyParams;
        auto& parameter = root.m_Parameters.emplace_back();
        parameter.m_Symbol = symbol;
        parameter.m_Name = paramName;
        parameter.m_Type = Type::Compose(Type::Form::SharedReference, Type::FunctionPointer(k_EmptyParams, ret));
        auto& statement = *root.m_Body->m_Statements.emplace_back(Agni::MakeStmt());
        statement.m_Kind = Agni::Stmt::Kind::Discard;
        statement.m_Expr = Agni::MakeExpr();
        auto& cast = *statement.m_Expr;
        cast.m_Kind = Agni::Expr::Kind::Cast;
        cast.m_Type = Type::Compose(Type::Form::SharedReference, Type::FnInterfaceType("Fn", k_EmptyParams, ret));
        cast.m_LinkName = std::string(Agni::k_FnPointerVtable);
        auto& local = *cast.m_Args.emplace_back(Agni::MakeExpr());
        local.m_Kind = Agni::Expr::Kind::Name;
        local.m_Type = parameter.m_Type;
        local.m_Symbol = parameter.m_Symbol;
        local.m_IsPlace = true;
    };
    k_AddCoerce(0, "cb4a", k_Align4);
    k_AddCoerce(1, "cb4b", k_Align4);  // exact equivalent: must reuse thunk
    k_AddCoerce(2, "cb16", k_Align16); // collides with Ret.Align under '_' normalization, differs in sret align
    partition.m_Cgus.emplace_back().m_Fns.push_back({0, &root});

    const auto& target = *program.m_Target;
    Agni::Lowering::IrTypes types;
    Agni::Lowering::TextSink sink(types, target.m_LlvmDatalayout, target.m_LlvmTriple);
    const auto k_Outcome = Agni::Lowering::Lower(program, partition, 0, {}, types, sink);
    const auto k_Text = sink.Finish();
    // root + 2 distinct thunks (cb4a/cb4b share one, cb16 gets its own with align 16).
    if (!k_Outcome.Ok() || k_Outcome.m_Counts.m_Functions != 3 ||
        k_Text.find("nonnull noundef align 4 dereferenceable(36)") == std::string::npos ||
        k_Text.find("nonnull noundef align 16 dereferenceable(48)") == std::string::npos)
    {
        std::fputs(k_Text.c_str(), stderr);
        return false;
    }
    // Also verify two records with colliding punctuation (Ret.Align vs Ret_Align) produce
    // distinct thunk definitions even when their sret alignment is identical.
    Agni::Program sameAlignProgram;
    Agni::Partition sameAlignPartition;
    auto& sameRoot = AddFunction(sameAlignProgram, sameAlignPartition, "sret_collision");
    auto& sameUnit = *sameAlignProgram.m_Units[0];
    sameUnit.m_Module.m_Structures.reserve(4);
    const auto k_MakeSame = [&](const char* name) -> Type
    {
        auto& record = sameUnit.m_Module.m_Structures.emplace_back();
        record.m_Name = name;
        record.m_Fields.push_back({"bytes", Type::Array(Type("u8"), 36), {}});
        Agni::BuiltinAnnotation ann{};
        ann.m_Space = "layout";
        ann.m_Name = "align";
        ann.m_Number = 4;
        record.m_Annotations.push_back(std::move(ann));
        record.m_Type = Type(name);
        sameAlignProgram.m_Structures->emplace(name, &record);
        sameAlignProgram.m_NominalLayouts->emplace(name, Agni::StorageLayout{36, 4});
        return Type(name);
    };
    const Type k_Dot = k_MakeSame("Ret.Align");
    const Type k_Underscore = k_MakeSame("Ret_Align");
    const auto k_AddSame = [&](int symbol, const char* paramName, const Type& ret)
    {
        const std::vector<Type> k_EmptyParams;
        auto& parameter = sameRoot.m_Parameters.emplace_back();
        parameter.m_Symbol = symbol;
        parameter.m_Name = paramName;
        parameter.m_Type = Type::Compose(Type::Form::SharedReference, Type::FunctionPointer(k_EmptyParams, ret));
        auto& statement = *sameRoot.m_Body->m_Statements.emplace_back(Agni::MakeStmt());
        statement.m_Kind = Agni::Stmt::Kind::Discard;
        statement.m_Expr = Agni::MakeExpr();
        auto& cast = *statement.m_Expr;
        cast.m_Kind = Agni::Expr::Kind::Cast;
        cast.m_Type = Type::Compose(Type::Form::SharedReference, Type::FnInterfaceType("Fn", k_EmptyParams, ret));
        cast.m_LinkName = std::string(Agni::k_FnPointerVtable);
        auto& local = *cast.m_Args.emplace_back(Agni::MakeExpr());
        local.m_Kind = Agni::Expr::Kind::Name;
        local.m_Type = parameter.m_Type;
        local.m_Symbol = parameter.m_Symbol;
        local.m_IsPlace = true;
    };
    k_AddSame(0, "a", k_Dot);
    k_AddSame(1, "b", k_Underscore);
    sameAlignPartition.m_Cgus.emplace_back().m_Fns.push_back({0, &sameRoot});
    Agni::Lowering::IrTypes sameTypes;
    Agni::Lowering::TextSink sameSink(sameTypes, target.m_LlvmDatalayout, target.m_LlvmTriple);
    const auto k_SameOutcome = Agni::Lowering::Lower(sameAlignProgram, sameAlignPartition, 0, {}, sameTypes, sameSink);
    const auto k_SameText = sameSink.Finish();
    if (!k_SameOutcome.Ok() || k_SameOutcome.m_Counts.m_Functions != 3)
    {
        std::fputs(k_SameText.c_str(), stderr);
        return false;
    }
    // Same struct name and IR type text with differing sret alignment (4 vs 16) must mangle distinctly.
    const auto k_ThunkName = [&](unsigned long long align) -> std::string
    {
        Agni::Program p;
        Agni::Partition part;
        auto& fn = AddFunction(p, part, "sret_same_name");
        auto& u = *p.m_Units[0];
        auto& record = u.m_Module.m_Structures.emplace_back();
        record.m_Name = "Pair";
        record.m_Fields.push_back({"bytes", Type::Array(Type("u8"), 36), {}});
        Agni::BuiltinAnnotation ann{};
        ann.m_Space = "layout";
        ann.m_Name = "align";
        ann.m_Number = align;
        record.m_Annotations.push_back(std::move(ann));
        record.m_Type = Type("Pair");
        p.m_Structures->emplace("Pair", &record);
        const uint64_t k_PairSize = ((36 + align - 1) / align) * align;
        p.m_NominalLayouts->emplace("Pair", Agni::StorageLayout{k_PairSize, align});
        const std::vector<Type> k_EmptyParams;
        auto& parameter = fn.m_Parameters.emplace_back();
        parameter.m_Symbol = 0;
        parameter.m_Name = "cb";
        parameter.m_Type =
            Type::Compose(Type::Form::SharedReference, Type::FunctionPointer(k_EmptyParams, Type("Pair")));
        auto& statement = *fn.m_Body->m_Statements.emplace_back(Agni::MakeStmt());
        statement.m_Kind = Agni::Stmt::Kind::Discard;
        statement.m_Expr = Agni::MakeExpr();
        auto& cast = *statement.m_Expr;
        cast.m_Kind = Agni::Expr::Kind::Cast;
        cast.m_Type =
            Type::Compose(Type::Form::SharedReference, Type::FnInterfaceType("Fn", k_EmptyParams, Type("Pair")));
        cast.m_LinkName = std::string(Agni::k_FnPointerVtable);
        auto& local = *cast.m_Args.emplace_back(Agni::MakeExpr());
        local.m_Kind = Agni::Expr::Kind::Name;
        local.m_Type = parameter.m_Type;
        local.m_Symbol = 0;
        local.m_IsPlace = true;
        part.m_Cgus.emplace_back().m_Fns.push_back({0, &fn});
        Agni::Lowering::IrTypes irTypes;
        Agni::Lowering::TextSink irSink(irTypes, target.m_LlvmDatalayout, target.m_LlvmTriple);
        if (!Agni::Lowering::Lower(p, part, 0, {}, irTypes, irSink).Ok())
        {
            return {};
        }
        const std::string k_Ir = irSink.Finish();
        const auto k_Start = k_Ir.find("@agni_fnthunk$");
        if (k_Start == std::string::npos)
        {
            return {};
        }
        const auto k_End = k_Ir.find('(', k_Start);
        return k_End == std::string::npos ? std::string{} : k_Ir.substr(k_Start, k_End - k_Start);
    };
    const std::string k_Pair4 = k_ThunkName(4);
    const std::string k_Pair16 = k_ThunkName(16);
    if (k_Pair4.empty() || k_Pair16.empty() || k_Pair4 == k_Pair16)
    {
        std::fprintf(stderr, "sret align collision: '%s' vs '%s'\n", k_Pair4.c_str(), k_Pair16.c_str());
        return false;
    }
    return true;
}
} // namespace

auto main() -> int
{
    if (!CheckLowering())
    {
        std::fputs("CGU lowering or textual IR mismatch\n", stderr);
        return 1;
    }
    if (!CheckImports())
    {
        std::fputs("Cross-unit copy or stale summary mismatch\n", stderr);
        return 1;
    }
    if (!CheckDropQueue())
    {
        std::fputs("Nested drop helper mismatch\n", stderr);
        return 1;
    }
    if (!CheckPointerThunk())
    {
        std::fputs("Function pointer thunk forwarding mismatch\n", stderr);
        return 1;
    }
    if (!CheckFaultRouting())
    {
        std::fputs("Fault emitted in the wrong CGU\n", stderr);
        return 1;
    }
    if (!CheckSysvNullablePointerRegisters())
    {
        std::fputs("SysV nullable pointer register accounting mismatch\n", stderr);
        return 1;
    }
    if (!CheckPointerThunkSretAlignment())
    {
        std::fputs("Function pointer thunk sret alignment mangling mismatch\n", stderr);
        return 1;
    }
    return 0;
}
