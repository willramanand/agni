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
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/Partition.hpp"
#include "source/SourceFile.hpp"
#include "target.hpp"

namespace
{
auto AddFunction(Agni::Program& program, Agni::Partition& partition, const std::string& name) -> Agni::Function&
{
    if (!program.m_Structures)
    {
        program.m_Structures = std::make_unique<Agni::StringUnorderedMap<Agni::Structure*>>();
    }
    const auto k_Index = program.m_Units.size();
    auto& unit = *program.m_Units.emplace_back(std::make_unique<Agni::Unit>());
    unit.m_Storage = std::make_unique<Agni::Source>();
    unit.m_Source = unit.m_Storage.get();
    unit.m_Source->m_Path = "src/" + name + ".agni";
    auto& function = unit.m_Module.m_Functions.emplace_back();
    function.m_Name = name;
    function.m_LinkName = name;
    function.m_Body = Agni::MakeStmt();
    function.m_Body->m_Kind = Agni::Stmt::Kind::Block;
    function.m_Result = Agni::Type("void");
    function.m_Span = {0, 128};
    partition.functions.emplace(function.m_LinkName, &function);
    partition.function_units.emplace(&function, k_Index);
    partition.unit_buckets.push_back(1);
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
    auto& function = AddFunction(program, partition, "probe");
    auto& cgu = partition.cgus.emplace_back();
    cgu.fns.push_back({0, &function});

    Agni::LoweringOptions options;
    options.remap.emplace_back("src", "mapped");
    const auto& target = *program.m_Target;
    Agni::Lowering::IrTypes types;
    Agni::Lowering::TextSink sink(types, target.llvm_datalayout, target.llvm_triple);
    const auto k_Outcome = Agni::Lowering::Lower(program, partition, 0, options, types, sink);
    const auto& k_Counts = k_Outcome.counts;
    const auto k_Text = sink.finish();
    const auto k_Ir = Agni::llvm_ir(program, partition, 0, options);
    // TextSink renders each byte of "mapped/probe.agni" as a hex escape.
    constexpr auto k_Source = R"(\6d\61\70\70\65\64\2f\70\72\6f\62\65\2e\61\67\6e\69\00)";
    if (!k_Outcome.ok() || !k_Ir.ok() || types.on_named || k_Counts.functions != 1 || k_Counts.instructions != 1 ||
        !k_Counts.cross_unit_callees.empty() || k_Text != k_Ir.text ||
        k_Text.find(std::string("target triple = \"") + target.llvm_triple + "\"\n") == std::string::npos ||
        k_Text.find(k_Source) == std::string::npos ||
        k_Text.find("define internal void @probe()") == std::string::npos ||
        k_Text.find("  ret void\n") == std::string::npos)
    {
        std::fputs(k_Text.c_str(), stderr);
        return false;
    }
    // Unreferenced definitions are not roots in whole-program mode.
    cgu.whole_program = true;
    const auto k_Whole = Agni::llvm_ir(program, partition, 0, options);
    return k_Whole.ok() && k_Whole.text.find("@probe(") == std::string::npos;
}

[[nodiscard]]
auto CheckImports() -> bool
{
    Agni::Program program;
    Agni::Partition partition;
    partition.cross_unit_inline = true;
    auto& root = AddFunction(program, partition, "root");
    auto& outer = AddFunction(program, partition, "outer");
    auto& inner = AddFunction(program, partition, "inner");
    outer.m_PublicSymbol = true;
    inner.m_PublicSymbol = true;
    partition.cgus.emplace_back().fns.push_back({0, &root});
    Call(root, outer);
    Call(root, outer);
    Call(outer, inner);

    const auto& target = *program.m_Target;
    const auto k_Check = [&](const std::vector<std::string>& expected, const std::string& declaration)
    {
        Agni::Lowering::IrTypes types;
        Agni::Lowering::TextSink sink(types, target.llvm_datalayout, target.llvm_triple);
        const auto k_Outcome = Agni::Lowering::Lower(program, partition, 0, {}, types, sink);
        const auto k_Text = sink.finish();
        if (!k_Outcome.ok() || k_Outcome.counts.cross_unit_callees != expected ||
            k_Text.find(declaration) == std::string::npos)
        {
            std::fputs(k_Text.c_str(), stderr);
            return false;
        }
        return true;
    };

    // A repeated call imports a single definition. The next depth keeps
    // the external symbol, but still contributes a sorted cache dependency.
    auto& budget = partition.cross_unit_budget;
    budget.root_max_depth = 1;
    if (!k_Check({"inner", "outer"}, "declare hidden void @inner()"))
    {
        return false;
    }
    budget.root_max_depth = 2;
    if (!k_Check({"inner", "outer"}, "define internal void @inner.copy()"))
    {
        return false;
    }
    // Each body spans 128 bytes. Charge the first imported body once,
    // even though both call sites resolve to its definition.
    budget.max_bytes_per_cgu = 255;
    if (!k_Check({"inner", "outer"}, "declare hidden void @inner()"))
    {
        return false;
    }
    budget.max_bytes_per_cgu = 256;
    if (!k_Check({"inner", "outer"}, "define internal void @inner.copy()"))
    {
        return false;
    }
    budget.max_clones_per_cgu = 1;
    if (!k_Check({"inner", "outer"}, "declare hidden void @inner()"))
    {
        return false;
    }
    budget.max_clones_per_cgu = 0;
    if (!k_Check({"outer"}, "declare hidden void @outer()"))
    {
        return false;
    }
    outer.m_InlineHint = "inline";
    if (!k_Check({"inner", "outer"}, "define internal void @outer.copy()"))
    {
        return false;
    }
    budget.hot_max_bytes_per_cgu = 127;
    if (!k_Check({"outer"}, "declare hidden void @outer()"))
    {
        return false;
    }
    budget.hot_max_bytes_per_cgu = 128;
    if (!k_Check({"inner", "outer"}, "define internal void @outer.copy()"))
    {
        return false;
    }
    budget.hot_max_clones_per_cgu = 0;
    budget.hot_max_bytes_per_cgu = budget.loop_hot_max_bytes;
    if (!k_Check({"outer"}, "declare hidden void @outer()"))
    {
        return false;
    }

    // Tiny copies consume neither pool. Required private definitions must
    // still be copied even when both budgets are exhausted.
    outer.m_Span.m_End = budget.tiny_callee_max_bytes;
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
    outer.m_Span.m_End = budget.root_callee_max_bytes + 1;
    if (!k_Check({"*outer"}, "declare hidden void @outer()"))
    {
        return false;
    }
    budget.hot_max_clones_per_cgu = 1;
    if (!k_Check({"*outer", "inner"}, "define internal void @outer.copy()"))
    {
        return false;
    }

    inner.m_SummarySkipped = true;
    Agni::Lowering::IrTypes types;
    Agni::Lowering::TextSink sink(types, target.llvm_datalayout, target.llvm_triple);
    const auto k_Stale = Agni::Lowering::Lower(program, partition, 0, {}, types, sink);
    return k_Stale.summary_stale() && !types.on_named;
}

[[nodiscard]]
auto CheckDropQueue() -> bool
{
    Agni::Program program;
    Agni::Partition partition;
    auto& root = AddFunction(program, partition, "release");
    partition.cgus.emplace_back().fns.push_back({0, &root});
    // The array helper creates another drop request while the queue is
    // being drained. Its element helper owns the erased payload pointer.
    auto& parameter = root.m_Parameters.emplace_back();
    parameter.m_Symbol = 0;
    parameter.m_Name = "items";
    parameter.m_Type = Agni::Type::Array(Agni::Type::Compose(Agni::Type::Form::Owner, Agni::Type("i32")), 2);

    const auto& target = *program.m_Target;
    Agni::Lowering::IrTypes types;
    Agni::Lowering::TextSink sink(types, target.llvm_datalayout, target.llvm_triple);
    const auto k_Outcome = Agni::Lowering::Lower(program, partition, 0, {}, types, sink);
    const auto k_Text = sink.finish();
    if (!k_Outcome.ok() || k_Outcome.counts.functions != 3 ||
        k_Text.find("call void @crux_deallocate(") == std::string::npos ||
        k_Text.find(R"ir(call void @"crux_drop$(own (i32))[2]")ir") == std::string::npos ||
        k_Text.find(R"ir(call void @"crux_drop$own (i32)")ir") == std::string::npos)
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
    partition.cgus.emplace_back().fns.push_back({0, &root});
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
        cast.m_Type = Type::Compose(Type::Form::SharedReference, Type::FnInterfaceType("Fn", k_Parameters, Type("i32")));
        cast.m_LinkName = std::string(Agni::k_FnPointerVtable);
        auto& local = *cast.m_Args.emplace_back(Agni::MakeExpr());
        local.m_Kind = Agni::Expr::Kind::Name;
        local.m_Type = parameter.m_Type;
        local.m_Symbol = parameter.m_Symbol;
        local.m_IsPlace = true;
    }

    const auto& target = *program.m_Target;
    Agni::Lowering::IrTypes types;
    Agni::Lowering::TextSink sink(types, target.llvm_datalayout, target.llvm_triple);
    const auto k_Outcome = Agni::Lowering::Lower(program, partition, 0, {}, types, sink);
    const auto k_Text = sink.finish();
    if (!k_Outcome.ok() || k_Outcome.counts.functions != 2 || k_Text.find("crux_fnthunk$") == std::string::npos ||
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
    auto& cgu = partition.cgus.emplace_back();
    Agni::LoweringOptions options;
    options.test = true;
    options.verify_fault = true;
    const auto k_Plain = Agni::llvm_ir(program, partition, 0, options);
    if (!k_Plain.ok() || k_Plain.text.find("@crux.fault") != std::string::npos)
    {
        return false;
    }
    options.fatal_fault = true;
    const auto k_Worker = Agni::llvm_ir(program, partition, 0, options);
    if (!k_Worker.ok() || k_Worker.text.find("define internal void @crux.fault.fatal()") == std::string::npos ||
        k_Worker.text.find("@crux.fault()") != std::string::npos)
    {
        return false;
    }
    cgu.entry = true;
    options.fatal_fault = false;
    const auto k_Entry = Agni::llvm_ir(program, partition, 0, options);
    return k_Entry.ok() && k_Entry.text.find("define internal void @crux.fault()") != std::string::npos &&
           k_Entry.text.find("@crux.fault.fatal()") == std::string::npos;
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
    return 0;
}
