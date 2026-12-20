#include "sema/types/Resolve.hpp"

#include <cstddef>
#include <exception>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/DeferredChecks.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/types/Simd.hpp"
#include "sema/types/TemplateResolution.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestTemplates()
{
    auto program = Testing::CheckModule("struct Box<T:Copy>{value:T;} type Number = u32;");
    auto& unit = *program.m_Units.front();
    Module* owner = nullptr;
    auto [structure, enumeration] = FindTemplate(program, unit, "Box", &owner);
    Require(owner == &unit.m_Module && structure == program.m_Structures->at("test.Box") && !enumeration,
            "wrong template owner");
    Type named{"Box"};
    const auto k_Args = std::make_shared<TypeArguments>(1);
    k_Args->at(0).m_Type = Type{"Number"};
    named.m_Args = k_Args;
    const auto k_First = ResolveType(program, unit, named, {1, 2});
    const auto k_Count = program.m_Structures->size();
    const auto k_Next = ResolveTemplateType(program, unit, named, {1, 2}, nullptr);
    Require(k_First == k_Next && program.m_Structures->size() == k_Count &&
                program.m_Structures->contains(k_First.m_Name) && named.m_Args->at(0).m_Type.m_Name == "Number",
            "repeated generic lookup changed written arguments or instance");
    const auto k_Number = ResolveType(program, unit, Type{"Number"}, {1, 2});
    Require(DisplayWithAlias(program, k_Number) == "Number (= u32)", "alias spelling lost in diagnostic");
}
void TestSimd()
{
    auto program = Testing::CheckModule("");
    auto& unit = *program.m_Units.front();
    Require(SimdAlias("u8x8") && !SimdAlias("u8x08") && !SimdAlias("u8x7"), "compact lane spelling changed");
    Require(ResolveType(program, unit, Type{"u8x8"}, {1, 2}) == Type::SimdOf(Type{"u8"}, 8),
            "compact vector resolution failed");
    std::vector<GenericParam> params(1);
    params.front().m_Name = "u8x8";
    {
        const TypeParameters k_Scope(program, params);
        Require(ShadowsSimd(program, unit, "u8x8"), "vector fallback shadowed a parameter");
    }
    Require(!ShadowsSimd(program, unit, "u8x8"), "vector fallback remained shadowed");
    ClearThreadBail();
    SimdType(*unit.m_Source, Type{"u8"}, 65, {1, 2});
    const bool k_Stopped = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Stopped && unit.m_Source->m_Diagnostics.back().m_Code == "E0850", "invalid lane count accepted");
}
void TestWorkerStorage()
{
    auto program = Testing::CheckModule("");
    auto& unit = *program.m_Units.front();
    Source task;
    BodyCheckContext context;
    context.m_Program = &program;
    context.m_Unit = &unit;
    context.m_TaskSource = &task;
    context.m_InstanceNesting = 1;
    context.m_TypeNesting = std::numeric_limits<size_t>::max();
    const auto k_Pending = program.m_DeferredStorage.size();
    {
        const ScopedWorkerContext k_Worker(context);
        ClearThreadBail();
        ResolveType(program, unit, Type{"u32"}, {1, 2});
        const bool k_Stopped = CurrentThreadBail() == ThreadBailKind::Stop;
        ClearThreadBail();
        Require(k_Stopped && task.m_Diagnostics.size() == 1 && task.m_Diagnostics.front().m_Code == "E0002" &&
                    context.m_TypeNesting == std::numeric_limits<size_t>::max() && context.m_DeferredStorage.empty(),
                "type limit leaked bookkeeping or diagnostics");
        context.m_TypeNesting = 0;
        const auto k_Resolved = ResolveType(program, unit, Type{"u32"}, {2, 3});
        Require(context.m_TypeNesting == 0 && context.m_DeferredStorage.size() == 1 &&
                    context.m_DeferredStorage.front().m_Unit == &unit &&
                    context.m_DeferredStorage.front().m_Type == k_Resolved,
                "worker failed to defer field storage after recovery");
    }
    Require(program.m_DeferredStorage.size() == k_Pending && unit.m_Source->m_Diagnostics.empty() &&
                ActiveTypeNesting(program) == 0,
            "worker storage or diagnostics escaped to the program");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestTemplates();
        Agni::TestSimd();
        Agni::TestWorkerStorage();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
