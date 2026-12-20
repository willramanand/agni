#include "sema/body/ClosureScope.hpp"

#include <iostream>
#include <memory>
#include <type_traits>

#include "CheckedModule.hpp"
#include "model/Function.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "sema/body/BindingScopes.hpp"
#include "sema/body/FunctionContext.hpp"
#include "sema/body/WorkerContext.hpp"
namespace Agni {
namespace {
using testing::Require;
static_assert(!std::is_copy_constructible_v<ClosureScope>);
static_assert(std::is_nothrow_destructible_v<ClosureScope>);

void TestPooledScopes() {
  BindingScopes scopes;
  scopes.ModuleScope()["module"].id = 8;
  scopes.Push();
  scopes.Current()["temporary"].id = 1;
  scopes.Pop();
  scopes.Push();
  Require(scopes.Current().empty(), "reused a dead binding");
  scopes.Current()["other"].id = 9;
  auto inner = scopes.ReverseBegin();
  Require(inner->at("other").id == 9, "active scope lost");
  ++inner;
  Require(inner->at("module").id == 8, "module scope lost");
  ++inner;
  Require(inner == scopes.ReverseEnd(), "retired bindings visible");
}

void TestScopeRestoration() {
  Function outer;
  Function nested;
  FunctionContext context;
  context.current_function = &outer;
  context.result = Type{"u32"};
  context.scopes.ModuleScope()["shared"].id = 1;
  context.scopes.Push();
  context.scopes.Current()["local"].id = 2;
  context.scope_floor = 2;
  context.unsafe_depth = 5;
  context.defer_depth = 3;
  context.loop_breaks.emplace_back();
  context.owning_closure_context = true;
  context.hint_cache[1].emplace(nullptr, Type{"u8"});
  context.cast_site.callee = &outer;
  context.feature_guards = {{"feature"}};
  context.statement_forms.push_back(nullptr);
  std::weak_ptr<TypeTraits> intermediate;
  std::weak_ptr<TypeTraits> leaf;
  {
    const ClosureScope first(context);
    Require(!context.current_function && context.scopes.Size() == 1 &&
                context.scopes.ModuleScope().at("shared").id == 1,
            "outer body leaked into closure");
    Require(context.scope_floor == 1 && !context.unsafe_depth &&
                !context.defer_depth && context.loop_breaks.empty() &&
                !context.owning_closure_context &&
                context.hint_cache[1].empty() && !context.cast_site.callee &&
                context.feature_guards.empty() &&
                context.statement_forms.empty(),
            "expression state leaked");
    context.current_function = &nested;
    context.scopes.Push();
    context.scopes.Current()["local"].id = 4;
    context.result.m_Traits = std::make_shared<TypeTraits>();
    intermediate = context.result.m_Traits;
    {
      const ClosureScope second(context);
      Require(context.scopes.Size() == 1 && !context.current_function &&
                  !intermediate.expired(),
              "nested context not isolated");
      context.scopes.ModuleScope()["shared"].id = 7;
      context.result.m_Traits = std::make_shared<TypeTraits>();
      leaf = context.result.m_Traits;
    }
    Require(context.current_function == &nested &&
                context.scopes.Current().at("local").id == 4 &&
                !intermediate.expired() && leaf.expired(),
            "inner lifetime or local restoration changed");
  }
  Require(intermediate.expired() && leaf.expired(),
          "scope exit retained closure-owned objects");
  Require(context.scopes.Size() == 2 &&
              context.scopes.ModuleScope().at("shared").id == 7 &&
              context.scopes.Current().at("local").id == 2,
          "restoration lost shared module changes or local bindings");
  Require(context.current_function == &outer && context.result.m_Name == "u32" &&
              context.hint_cache[1].at(nullptr)->m_Name == "u8" &&
              context.cast_site.callee == &outer &&
              context.feature_guards.at(0).at(0) == "feature" &&
              context.statement_forms.size() == 1,
          "saved expressions lost");
  Require(context.scope_floor == 2 && context.unsafe_depth == 5 &&
              context.defer_depth == 3 && context.loop_breaks.size() == 1 &&
              context.owning_closure_context,
          "saved control state lost");
}
}  // namespace
}  // namespace Agni
int main() {
  Agni::TestPooledScopes();
  Agni::TestScopeRestoration();
  return 0;
}
