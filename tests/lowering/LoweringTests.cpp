#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "base/StringHash.hpp"
#include "ir/builder.h"
#include "ir/text_sink.h"
#include "lowering/api/emit.h"
#include "lowering/api/lower.h"
#include "lowering/api/options.h"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/partition.h"
#include "source/SourceFile.hpp"
#include "target.hpp"

namespace
{
auto AddFunction(Agni::Program& program, Agni::Partition& partition, const std::string& name) -> Agni::Function&
{
    if (!program.structures)
    {
        program.structures = std::make_unique<Agni::StringUnorderedMap<Agni::Structure*>>();
    }
    const auto k_Index = program.units.size();
    auto& unit = *program.units.emplace_back(std::make_unique<Agni::Unit>());
    unit.storage = std::make_unique<Agni::Source>();
    unit.source = unit.storage.get();
    unit.source->m_Path = "src/" + name + ".agni";
    auto& function = unit.module.functions.emplace_back();
    function.name = name;
    function.link_name = name;
    function.body = Agni::make_stmt();
    function.body->kind = Agni::Stmt::Block;
    function.result = Agni::Type("void");
    function.span = {0, 128};
    partition.functions.emplace(function.link_name, &function);
    partition.function_units.emplace(&function, k_Index);
    partition.unit_buckets.push_back(1);
    return function;
}

void Call(Agni::Function& caller, const Agni::Function& callee)
{
    auto& statement = *caller.body->statements.emplace_back(Agni::make_stmt());
    statement.kind = Agni::Stmt::Expression;
    statement.expr = Agni::make_expr();
    statement.expr->kind = Agni::Expr::Call;
    statement.expr->link_name = callee.link_name;
    statement.expr->type = callee.result;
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
    const auto& target = *program.target;
    Agni::lowering::IrTypes types;
    Agni::lowering::TextSink sink(types, target.llvm_datalayout, target.llvm_triple);
    const auto k_Outcome = Agni::lowering::Lower(program, partition, 0, options, types, sink);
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
    outer.public_symbol = true;
    inner.public_symbol = true;
    partition.cgus.emplace_back().fns.push_back({0, &root});
    Call(root, outer);
    Call(root, outer);
    Call(outer, inner);

    const auto& target = *program.target;
    const auto k_Check = [&](const std::vector<std::string>& expected, const std::string& declaration)
    {
        Agni::lowering::IrTypes types;
        Agni::lowering::TextSink sink(types, target.llvm_datalayout, target.llvm_triple);
        const auto k_Outcome = Agni::lowering::Lower(program, partition, 0, {}, types, sink);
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
    outer.span.m_End = budget.tiny_callee_max_bytes;
    inner.public_symbol = false;
    if (!k_Check({"inner", "outer"}, "define internal void @inner()"))
    {
        return false;
    }
    // Loop eligibility is local to direct calls. The cache marker must
    // survive a refused copy as well as an admitted one.
    auto loop = Agni::make_stmt();
    loop->kind = Agni::Stmt::For;
    loop->body = std::move(root.body);
    root.body = std::move(loop);
    outer.inline_hint.clear();
    outer.span.m_End = budget.root_callee_max_bytes + 1;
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
    Agni::lowering::IrTypes types;
    Agni::lowering::TextSink sink(types, target.llvm_datalayout, target.llvm_triple);
    const auto k_Stale = Agni::lowering::Lower(program, partition, 0, {}, types, sink);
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
    auto& parameter = root.parameters.emplace_back();
    parameter.symbol = 0;
    parameter.name = "items";
    parameter.type = Agni::Type::array(Agni::Type::compose(Agni::Type::Owner, Agni::Type("i32")), 2);

    const auto& target = *program.target;
    Agni::lowering::IrTypes types;
    Agni::lowering::TextSink sink(types, target.llvm_datalayout, target.llvm_triple);
    const auto k_Outcome = Agni::lowering::Lower(program, partition, 0, {}, types, sink);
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
    const std::vector<Type> k_Parameters{Type("i32"), Type::array(Type("u8"), 36)};
    auto& parameter = root.parameters.emplace_back();
    parameter.symbol = 0;
    parameter.name = "callback";
    parameter.type = Type::compose(Type::SharedReference, Type::function_pointer(k_Parameters, Type("i32")));
    for (int i = 0; i < 2; ++i)
    {
        auto& statement = *root.body->statements.emplace_back(Agni::make_stmt());
        statement.kind = Agni::Stmt::Discard;
        statement.expr = Agni::make_expr();
        auto& cast = *statement.expr;
        cast.kind = Agni::Expr::Cast;
        cast.type = Type::compose(Type::SharedReference, Type::fn_interface_type("Fn", k_Parameters, Type("i32")));
        cast.link_name = std::string(Agni::fn_pointer_vtable);
        auto& local = *cast.args.emplace_back(Agni::make_expr());
        local.kind = Agni::Expr::Name;
        local.type = parameter.type;
        local.symbol = parameter.symbol;
        local.is_place = true;
    }

    const auto& target = *program.target;
    Agni::lowering::IrTypes types;
    Agni::lowering::TextSink sink(types, target.llvm_datalayout, target.llvm_triple);
    const auto k_Outcome = Agni::lowering::Lower(program, partition, 0, {}, types, sink);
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
