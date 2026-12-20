#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "ir/builder.h"
#include "ir/text_sink.h"
#include "lowering/api/emit.h"
#include "lowering/api/lower.h"
#include "lowering/api/options.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/function.h"
#include "model/program.h"
#include "model/summary_stale.h"
#include "model/type.h"
#include "model/unit.h"
#include "partition/partition.h"
#include "source/source_file.h"
#include "target.hpp"

namespace
{
auto AddFunction(crux::Program& program, crux::Partition& partition, const std::string& name) -> crux::Function&
{
    const auto k_Index = program.units.size();
    auto& unit = *program.units.emplace_back(std::make_unique<crux::Unit>());
    unit.storage = std::make_unique<crux::Source>();
    unit.source = unit.storage.get();
    unit.source->path = "src/" + name + ".agni";
    auto& function = unit.module.functions.emplace_back();
    function.name = name;
    function.link_name = name;
    function.body = crux::make_stmt();
    function.body->kind = crux::Stmt::Block;
    function.result = crux::Type("void");
    function.span = {0, 128};
    partition.functions.emplace(function.link_name, &function);
    partition.function_units.emplace(&function, k_Index);
    partition.unit_buckets.push_back(1);
    return function;
}

void Call(crux::Function& caller, const crux::Function& callee)
{
    auto& statement = *caller.body->statements.emplace_back(crux::make_stmt());
    statement.kind = crux::Stmt::Expression;
    statement.expr = crux::make_expr();
    statement.expr->kind = crux::Expr::Call;
    statement.expr->link_name = callee.link_name;
    statement.expr->type = callee.result;
}

[[nodiscard]]
auto CheckLowering() -> bool
{
    crux::Program program;
    crux::Partition partition;
    auto& function = AddFunction(program, partition, "probe");
    auto& cgu = partition.cgus.emplace_back();
    cgu.fns.push_back({0, &function});

    crux::LoweringOptions options;
    options.remap.emplace_back("src", "mapped");
    const auto& target = *program.target;
    crux::lowering::IrTypes types;
    crux::lowering::TextSink sink(types, target.llvm_datalayout, target.llvm_triple);
    const auto k_Counts = crux::lowering::Lower(program, partition, 0, options, types, sink);
    const auto k_Text = sink.finish();
    // TextSink renders each byte of "mapped/probe.agni" as a hex escape.
    constexpr auto k_Source = R"(\6d\61\70\70\65\64\2f\70\72\6f\62\65\2e\61\67\6e\69\00)";
    if (types.on_named || k_Counts.functions != 1 || k_Counts.instructions != 1 ||
        !k_Counts.cross_unit_callees.empty() || k_Text != crux::llvm_ir(program, partition, 0, options) ||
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
    return crux::llvm_ir(program, partition, 0, options).find("@probe(") == std::string::npos;
}

[[nodiscard]]
auto CheckImports() -> bool
{
    crux::Program program;
    crux::Partition partition;
    partition.cross_unit_inline = true;
    auto& root = AddFunction(program, partition, "root");
    auto& outer = AddFunction(program, partition, "outer");
    auto& inner = AddFunction(program, partition, "inner");
    outer.public_symbol = true;
    inner.public_symbol = true;
    partition.cgus.emplace_back().fns.push_back({0, &root});
    Call(root, outer);
    Call(root, outer);
    Call(outer, inner);

    const auto& target = *program.target;
    const auto k_Check = [&](const std::vector<std::string>& expected, const std::string& declaration)
    {
        crux::lowering::IrTypes types;
        crux::lowering::TextSink sink(types, target.llvm_datalayout, target.llvm_triple);
        const auto k_Counts = crux::lowering::Lower(program, partition, 0, {}, types, sink);
        const auto k_Text = sink.finish();
        if (k_Counts.cross_unit_callees != expected || k_Text.find(declaration) == std::string::npos)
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
    outer.inline_hint = "inline";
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
    outer.span.end = budget.tiny_callee_max_bytes;
    inner.public_symbol = false;
    if (!k_Check({"inner", "outer"}, "define internal void @inner()"))
    {
        return false;
    }
    // Loop eligibility is local to direct calls. The cache marker must
    // survive a refused copy as well as an admitted one.
    auto loop = crux::make_stmt();
    loop->kind = crux::Stmt::For;
    loop->body = std::move(root.body);
    root.body = std::move(loop);
    outer.inline_hint.clear();
    outer.span.end = budget.root_callee_max_bytes + 1;
    if (!k_Check({"*outer"}, "declare hidden void @outer()"))
    {
        return false;
    }
    budget.hot_max_clones_per_cgu = 1;
    if (!k_Check({"*outer", "inner"}, "define internal void @outer.copy()"))
    {
        return false;
    }

    inner.summary_skipped = true;
    crux::lowering::IrTypes types;
    crux::lowering::TextSink sink(types, target.llvm_datalayout, target.llvm_triple);
    try
    {
        crux::lowering::Lower(program, partition, 0, {}, types, sink);
    }
    catch (const crux::SummaryStale&)
    {
        return !types.on_named;
    }
    return false;
}

[[nodiscard]]
auto CheckFaultRouting() -> bool
{
    crux::Program program;
    crux::Partition partition;
    AddFunction(program, partition, "root");
    auto& cgu = partition.cgus.emplace_back();
    crux::LoweringOptions options;
    options.test = true;
    options.verify_fault = true;
    if (crux::llvm_ir(program, partition, 0, options).find("@crux.fault") != std::string::npos)
    {
        return false;
    }
    options.fatal_fault = true;
    const auto k_Worker = crux::llvm_ir(program, partition, 0, options);
    if (k_Worker.find("define internal void @crux.fault.fatal()") == std::string::npos ||
        k_Worker.find("@crux.fault()") != std::string::npos)
    {
        return false;
    }
    cgu.entry = true;
    options.fatal_fault = false;
    const auto k_Entry = crux::llvm_ir(program, partition, 0, options);
    return k_Entry.find("define internal void @crux.fault()") != std::string::npos &&
           k_Entry.find("@crux.fault.fatal()") == std::string::npos;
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
    if (!CheckFaultRouting())
    {
        std::fputs("Fault emitted in the wrong CGU\n", stderr);
        return 1;
    }
    return 0;
}
