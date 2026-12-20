#include "sema/types/ResolveAlias.hpp"

#include <cstdint>
#include <exception>
#include <iostream>
#include <string>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/types/TypeLimits.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestAliasScope()
{
    auto program = Testing::CheckModule("type Value = u32; type Id<T> = T;");
    auto& unit = *program.m_Units.front();
    Module* owner = nullptr;
    Require(!FindGenericAlias(program, unit, "Value", &owner) && !owner, "ordinary alias treated as generic");
    auto* value = FindGenericAlias(program, unit, "Value", &owner, true);
    Require(value && owner == &unit.m_Module && value->m_Resolved && value->m_Level == 1 && value->m_Depth == 1,
            "ordinary alias resolution lost owner or depth");
    auto* generic = FindGenericAlias(program, unit, "Id", &owner);
    Require(generic && generic->m_Resolved && generic->m_Generics.size() == 1,
            "generic alias template was not resolved");
    std::vector<GenericParam> outer(1);
    outer[0].m_Name = "T";
    outer[0].m_Type = ScopedParameter(unit, {2, 3}, "T");
    const TypeParameters k_Scope(program, outer);
    ActiveAliasLevel(program) = 5;
    const auto k_Expanded = ExpandGenericAlias(program, unit, *generic, {Type{"bool"}}, Type{"Id"});
    Require(k_Expanded.m_Name == "bool" && k_Expanded.m_Spelling == "Id" && ActiveTypeParameters(program) == &outer &&
                ActiveAliasLevel(program) == 5,
            "generic alias expansion changed its caller or used outer parameters");
    TypeAlias broken;
    broken.m_Name = "Broken";
    broken.m_Span = {0, 1};
    broken.m_Target = Type{"NoSuchType"};
    ClearThreadBail();
    ResolveAlias(program, unit, broken);
    const bool k_Failed = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Failed && broken.m_Poisoned && !broken.m_Active && !broken.m_Resolved &&
                ActiveTypeParameters(program) == &outer && ActiveAliasLevel(program) == 5 &&
                ActiveAliasTargetsResolving(program) == 0,
            "failed alias left active state behind");
    const auto k_Count = unit.m_Source->m_Diagnostics.size();
    ClearThreadBail();
    ResolveAlias(program, unit, broken);
    const bool k_Poisoned = CurrentThreadBail() == ThreadBailKind::Poisoned;
    ClearThreadBail();
    Require(k_Poisoned && unit.m_Source->m_Diagnostics.size() == k_Count, "poisoned alias rediagnosed as a cycle");
}
void TestWorkerReplay()
{
    auto program = Testing::CheckModule("");
    auto& unit = *program.m_Units.front();
    BodyCheckContext context;
    context.m_Program = &program;
    context.m_Unit = &unit;
    TypeAlias alias;
    alias.m_Name = "Leaf";
    alias.m_Target = Type{"u32"};
    ClearThreadBail();
    {
        const ScopedWorkerContext k_Worker(context);
        ResolveAlias(program, unit, alias);
    }
    const bool k_Deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
    ClearThreadBail();
    Require(k_Deferred && context.m_DeferNonInstance && !alias.m_Active && !alias.m_Poisoned && !alias.m_Resolved,
            "worker mutated unresolved alias state");
    ResolveAlias(program, unit, alias);
    context.m_DeferNonInstance = false;
    {
        const ScopedWorkerContext k_Worker(context);
        ResolveAlias(program, unit, alias);
    }
    Require(alias.m_Resolved && alias.m_Resolved->m_Name == "u32" && !context.m_DeferNonInstance,
            "resolved alias failed worker reuse");
}
void TestTypeBudget()
{
    auto program = Testing::CheckModule("");
    program.m_TypeNameBytesStart = SIZE_MAX;
    program.m_TypeNameBytesPrior = 7;
    Require(TypeNamesSpent(program) == 7, "foreign interner underflow charged names");
    program.m_TypeNameBytesStart = InternedTypeNameBytes();
    program.m_TypeNameBytesPrior = SIZE_MAX;
    const Type k_Additional{"SomeVeryLongDistinctAliasNameForBudgetAccounting"};
    Require(!k_Additional.m_Name.Empty() && TypeNamesSpent(program) == SIZE_MAX,
            "type name charge wrapped across rechecks");
    program.m_TypeNameBudget = 0;
    auto& unit = *program.m_Units.front();
    TypeAlias exhausted;
    exhausted.m_Name = "Overflow";
    exhausted.m_Target = Type{"u32"};
    exhausted.m_Span = {0, 1};
    ClearThreadBail();
    ResolveAlias(program, unit, exhausted);
    const bool k_Failed = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Failed && unit.m_Source->m_Diagnostics.back().m_Code == "E0002" && exhausted.m_Poisoned &&
                !exhausted.m_Active && ActiveTypeNesting(program) == 0 && ActiveAliasTargetsResolving(program) == 0,
            "budget failure leaked a recursive frame");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestAliasScope();
        Agni::TestWorkerReplay();
        Agni::TestTypeBudget();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
