#include "sema/conformance/Registration.hpp"

#include <exception>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "checked_module.h"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/AsyncOperations.hpp"
#include "sema/body/worker_context.h"
#include "sema/conformance/AssociatedConstants.hpp"
#include "sema/generics/type_parameters.h"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using testing::Require;
void TestConstantClaims()
{
    const auto k_Conflict =
        testing::CheckModule("interface I {const N:u32;} interface J {const N:u32;} struct S impl I,J "
                             "{a:u32;} const S.N:u32=1;",
                             true);
    const auto& error = k_Conflict.units.front()->source->m_Diagnostics.front();
    Require(error.m_Code == "E0416" && error.m_Message.find("declared by both I and J") != std::string::npos,
            "one constant served two interfaces");
    auto program = testing::CheckModule("interface I {const N:u32;} interface J {const M:u32;} struct S impl I,J "
                                        "{a:u32;} const S.N:u32=1; const S.M:u32=2;");
    auto& unit = *program.units.front();
    Require(program.associated_consts.size() == 2, "lost a distinct association");
    auto& interface = unit.module.interfaces.front();
    auto& constant = interface.constants.front();
    constant.resolved.reset();
    constant.type = Type{"Self"};
    const std::vector<GenericParam> k_Outer(1);
    const TypeParameters k_Parameters(program, k_Outer);
    AssociatedConstants claims;
    ClearThreadBail();
    claims.Check(program, unit, &unit, interface, "S", "test.S", "test", {1, 2});
    const bool failed = HasThreadBail();
    ClearThreadBail();
    Require(failed && unit.source->m_Diagnostics.at(0).m_Code == "E0901" && !constant.resolved &&
                program.type_parameters == &k_Outer,
            "failed constant resolution leaked declaration scope");
}
void TestOperationReadiness()
{
    auto program = testing::CheckModule("fn work(){}");
    auto& unit = *program.units.front();
    auto& function = unit.module.functions.front();
    function.async_function = true;
    function.link_name = "crux_fn_test$work";
    const auto k_Count = program.structures->size();
    std::map<std::string, Type> types;
    RecordAssociatedOperation(program, unit, nullptr, function, "work", types);
    Require(types.empty() && !function.async_op, "unprepared declaration created an operation");
    Source source;
    BodyCheckContext context;
    context.program = &program;
    context.unit = &unit;
    context.task_source = &source;
    ClearThreadBail();
    {
        const ScopedWorkerContext k_Worker(context);
        EnsureAsyncOperation(program, unit, source, function);
    }
    const bool deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
    ClearThreadBail();
    Require(deferred && context.defer_non_instance && !function.async_op && program.structures->size() == k_Count &&
                source.m_Diagnostics.empty(),
            "speculative operation miss mutated canonical state");
    auto& ready = unit.module.structures.emplace_back();
    ready.type = Type{"test.work$op"};
    (*program.structures)[ready.type.name] = &ready;
    function.generics.emplace_back();
    RecordAssociatedOperation(program, unit, unit.source, function, "work", types);
    Require(types.at("work.Op") == ready.type && program.structures->size() == k_Count + 1 &&
                unit.source->m_Diagnostics.empty(),
            "existing operation was not reused for the associated output");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestConstantClaims();
        Agni::TestOperationReadiness();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
