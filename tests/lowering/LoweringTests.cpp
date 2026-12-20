#include <cstdio>
#include <memory>
#include <string>
#include "ir/builder.h"
#include "ir/text_sink.h"
#include "lowering/api/emit.h"
#include "lowering/api/lower.h"
#include "lowering/api/options.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "partition/partition.h"
#include "source/source_file.h"
#include "target.hpp"

namespace
{
bool CheckLowering()
{
    crux::Program program;
    auto& unit = *program.units.emplace_back(std::make_unique<crux::Unit>());
    unit.storage = std::make_unique<crux::Source>();
    unit.source = unit.storage.get();
    unit.source->path = "src/probe.agni";
    auto& function = unit.module.functions.emplace_back();
    function.name = "probe";
    function.link_name = "probe";
    function.body = crux::make_stmt();
    function.body->kind = crux::Stmt::Block;
    function.result = crux::Type("void");

    crux::Partition partition;
    auto& cgu = partition.cgus.emplace_back();
    cgu.fns.push_back({0, &function});
    partition.functions.emplace(function.link_name, &function);
    partition.function_units.emplace(&function, 0);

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
} // namespace

int main()
{
    if (!CheckLowering())
    {
        std::fputs("CGU lowering or textual IR mismatch\n", stderr);
        return 1;
    }
    return 0;
}
