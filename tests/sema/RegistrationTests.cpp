#include "sema/conformance/Registration.hpp"

#include <exception>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/AsyncOperations.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/conformance/AssociatedConstants.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestConstantClaims()
{
    const auto k_Conflict =
        Testing::CheckModule("interface I {const N:u32;} interface J {const N:u32;} struct S impl I,J "
                             "{a:u32;} const S.N:u32=1;",
                             true);
    const auto& error = k_Conflict.m_Units.front()->m_Source->m_Diagnostics.front();
    Require(error.m_Code == "E0416" && error.m_Message.find("declared by both I and J") != std::string::npos,
            "one constant served two interfaces");
    auto program = Testing::CheckModule("interface I {const N:u32;} interface J {const M:u32;} struct S impl I,J "
                                        "{a:u32;} const S.N:u32=1; const S.M:u32=2;");
    auto& unit = *program.m_Units.front();
    Require(program.m_AssociatedConsts.size() == 2, "lost a distinct association");
    auto& interface = unit.m_Module.m_Interfaces.front();
    auto& constant = interface.m_Constants.front();
    constant.m_Resolved.Reset();
    constant.m_Type = Type{"Self"};
    const std::vector<GenericParam> k_Outer(1);
    const TypeParameters k_Parameters(program, k_Outer);
    AssociatedConstants claims;
    ClearThreadBail();
    claims.Check(program, unit, &unit, interface, "S", "test.S", "test", {1, 2});
    const bool k_Failed = HasThreadBail();
    ClearThreadBail();
    Require(k_Failed && unit.m_Source->m_Diagnostics.at(0).m_Code == "E0901" && !constant.m_Resolved &&
                program.m_TypeParameters == &k_Outer,
            "failed constant resolution leaked declaration scope");
}
void TestOperationReadiness()
{
    auto program = Testing::CheckModule("fn work(){}");
    auto& unit = *program.m_Units.front();
    auto& function = unit.m_Module.m_Functions.front();
    function.m_AsyncFunction = true;
    function.m_LinkName = "crux_fn_test$work";
    const auto k_Count = program.m_Structures->size();
    std::map<std::string, Type> types;
    RecordAssociatedOperation(program, unit, nullptr, function, "work", types);
    Require(types.empty() && !function.m_AsyncOp, "unprepared declaration created an operation");
    Source source;
    BodyCheckContext context;
    context.m_Program = &program;
    context.m_Unit = &unit;
    context.m_TaskSource = &source;
    ClearThreadBail();
    {
        const ScopedWorkerContext k_Worker(context);
        EnsureAsyncOperation(program, unit, source, function);
    }
    const bool k_Deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
    ClearThreadBail();
    Require(k_Deferred && context.m_DeferNonInstance && !function.m_AsyncOp &&
                program.m_Structures->size() == k_Count && source.m_Diagnostics.empty(),
            "speculative operation miss mutated canonical state");
    auto& ready = unit.m_Module.m_Structures.emplace_back();
    ready.m_Type = Type{"test.work$op"};
    (*program.m_Structures)[ready.m_Type.m_Name] = &ready;
    function.m_Generics.emplace_back();
    RecordAssociatedOperation(program, unit, unit.m_Source, function, "work", types);
    Require(types.at("work.Op") == ready.m_Type && program.m_Structures->size() == k_Count + 1 &&
                unit.m_Source->m_Diagnostics.empty(),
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
