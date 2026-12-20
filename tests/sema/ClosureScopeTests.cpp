#include "sema/body/ClosureScope.hpp"

#include <memory>
#include <type_traits>

#include "CheckedModule.hpp"
#include "model/Function.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "sema/body/BindingScopes.hpp"
#include "sema/body/FunctionContext.hpp"
#include "sema/body/WorkerContext.hpp"
namespace Agni
{
namespace
{
using Testing::Require;
static_assert(!std::is_copy_constructible_v<ClosureScope>);
static_assert(std::is_nothrow_destructible_v<ClosureScope>);

void TestPooledScopes()
{
    BindingScopes scopes;
    scopes.ModuleScope()["module"].m_Id = 8;
    scopes.Push();
    scopes.Current()["temporary"].m_Id = 1;
    scopes.Pop();
    scopes.Push();
    Require(scopes.Current().empty(), "reused a dead binding");
    scopes.Current()["other"].m_Id = 9;
    auto inner = scopes.ReverseBegin();
    Require(inner->at("other").m_Id == 9, "active scope lost");
    ++inner;
    Require(inner->at("module").m_Id == 8, "module scope lost");
    ++inner;
    Require(inner == scopes.ReverseEnd(), "retired bindings visible");
}

void TestScopeRestoration()
{
    Function outer;
    Function nested;
    FunctionContext context;
    context.m_CurrentFunction = &outer;
    context.m_Result = Type{"u32"};
    context.m_Scopes.ModuleScope()["shared"].m_Id = 1;
    context.m_Scopes.Push();
    context.m_Scopes.Current()["local"].m_Id = 2;
    context.m_ScopeFloor = 2;
    context.m_UnsafeDepth = 5;
    context.m_DeferDepth = 3;
    context.m_LoopBreaks.emplace_back();
    context.m_OwningClosureContext = true;
    context.m_HintCache[1].emplace(nullptr, Type{"u8"});
    context.m_CastSite.m_Callee = &outer;
    context.m_FeatureGuards = {{"feature"}};
    context.m_StatementForms.push_back(nullptr);
    std::weak_ptr<TypeTraits> intermediate;
    std::weak_ptr<TypeTraits> leaf;
    {
        const ClosureScope k_First(context);
        Require(!context.m_CurrentFunction && context.m_Scopes.Size() == 1 &&
                    context.m_Scopes.ModuleScope().at("shared").m_Id == 1,
                "outer body leaked into closure");
        Require(context.m_ScopeFloor == 1 && !context.m_UnsafeDepth && !context.m_DeferDepth &&
                    context.m_LoopBreaks.empty() && !context.m_OwningClosureContext && context.m_HintCache[1].empty() &&
                    !context.m_CastSite.m_Callee && context.m_FeatureGuards.empty() && context.m_StatementForms.empty(),
                "expression state leaked");
        context.m_CurrentFunction = &nested;
        context.m_Scopes.Push();
        context.m_Scopes.Current()["local"].m_Id = 4;
        context.m_Result.m_Traits = std::make_shared<TypeTraits>();
        intermediate = context.m_Result.m_Traits;
        {
            const ClosureScope k_Second(context);
            Require(context.m_Scopes.Size() == 1 && !context.m_CurrentFunction && !intermediate.expired(),
                    "nested context not isolated");
            context.m_Scopes.ModuleScope()["shared"].m_Id = 7;
            context.m_Result.m_Traits = std::make_shared<TypeTraits>();
            leaf = context.m_Result.m_Traits;
        }
        Require(context.m_CurrentFunction == &nested && context.m_Scopes.Current().at("local").m_Id == 4 &&
                    !intermediate.expired() && leaf.expired(),
                "inner lifetime or local restoration changed");
    }
    Require(intermediate.expired() && leaf.expired(), "scope exit retained closure-owned objects");
    Require(context.m_Scopes.Size() == 2 && context.m_Scopes.ModuleScope().at("shared").m_Id == 7 &&
                context.m_Scopes.Current().at("local").m_Id == 2,
            "restoration lost shared module changes or local bindings");
    const auto& hint = context.m_HintCache[1].at(nullptr);
    Require(context.m_CurrentFunction == &outer && context.m_Result.m_Name == "u32" && hint && hint->m_Name == "u8" &&
                context.m_CastSite.m_Callee == &outer && context.m_FeatureGuards.at(0).at(0) == "feature" &&
                context.m_StatementForms.size() == 1,
            "saved expressions lost");
    Require(context.m_ScopeFloor == 2 && context.m_UnsafeDepth == 5 && context.m_DeferDepth == 3 &&
                context.m_LoopBreaks.size() == 1 && context.m_OwningClosureContext,
            "saved control state lost");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    Agni::TestPooledScopes();
    Agni::TestScopeRestoration();
    return 0;
}
