#include <cstddef>
#include <exception>
#include <iostream>
#include <string>

#include "CheckedModule.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/CallableBounds.hpp"
#include "sema/generics/InterfaceBounds.hpp"
#include "sema/types/EnumBacking.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestConditionalConformance()
{
    Interface order;
    order.m_Name = "Order";
    Interface conditional;
    conditional.m_Name = "Conditional";
    auto program = Testing::CheckModule("");
    program.m_LangInterfaces[static_cast<size_t>(LangItem::Order)] = &order;
    const Type k_Integer{"u32"};
    const Type k_Real{"f32"};
    const Type k_Ordered = Type::Compose(Type::Form::Optional, k_Integer);
    const Type k_Unordered = Type::Compose(Type::Form::Optional, k_Real);
    Require(IsBackingInteger(k_Integer) && !IsBackingInteger(k_Real) && !BackedEnumeration(program, k_Integer),
            "invalid backing rules");
    Require(ConformanceKey(program, k_Ordered) == "Option" && ConformanceKey(program, k_Unordered) == "Option",
            "instance did not use template key");
    program.m_Conformances.emplace(&conditional, "Option");
    auto& heads = program.m_ConformanceConditions[{&conditional, "Option"}];
    heads[""] = {{{&order, {}}}};
    Require(SatisfiesBound(program, k_Ordered, &conditional, {}) &&
                !SatisfiesBound(program, k_Unordered, &conditional, {}),
            "conditional head did not inspect argument");
    conditional.m_Generics.emplace_back();
    conditional.m_Generics[0].m_DefaultType = Type{"Self"};
    const auto k_Self = BoundArgumentsText(conditional, {}, k_Ordered);
    const auto k_Other = BoundArgumentsText(conditional, {k_Real}, k_Ordered);
    Require(!k_Self.empty() && k_Self != k_Other && k_Self == BoundArgumentsText(conditional, {k_Ordered}, k_Ordered),
            "omitted Self substitution changed identity");
    program.m_ConformanceHomes[{&conditional, "Option", k_Self}] = nullptr;
    Require(SatisfiesBound(program, k_Ordered, &conditional, {}) &&
                !SatisfiesBound(program, k_Ordered, &conditional, {k_Real}),
            "specialization key did not select exact operand");
}
void TestCallableKind()
{
    auto program = Testing::CheckModule("");
    const Type k_Value{"u32"};
    const Type k_Signature = Type::FunctionPointer({k_Value}, k_Value);
    GenericParam p;
    Require(SatisfiesFnBound(program, p, k_Signature, k_Signature) &&
                !SatisfiesFnBound(program, p, k_Signature, Type::FunctionPointer({k_Value}, k_Value, true)) &&
                !SatisfiesFnBound(program, p, k_Signature, Type::FunctionPointer({}, k_Value)),
            "callable ABI or arity mismatch");
    const Type k_Fn = Type::FnInterfaceType("FnMut", {k_Value}, k_Value);
    const Type k_Shared = Type::Compose(Type::Form::SharedReference, k_Fn);
    const Type k_Exclusive = Type::Compose(Type::Form::MutableReference, k_Fn);
    p.m_FnBoundMutable = true;
    Require(!SatisfiesFnBound(program, p, k_Signature, k_Shared) &&
                SatisfiesFnBound(program, p, k_Signature, k_Exclusive),
            "shared view acquired exclusive access");
    p.m_FnBoundLending = true;
    Require(!SatisfiesFnBound(program, p, k_Signature, k_Exclusive), "interface view admitted as lending");
}
void TestClosure()
{
    Function closure;
    auto program = Testing::CheckModule("struct Environment{value:u32;}");
    auto& env = program.m_Units[0]->m_Module.m_Structures[0];
    const Type k_Value{"u32"};
    const Type k_Signature = Type::FunctionPointer({}, k_Value);
    closure.m_Parameters.emplace_back();
    closure.m_Parameters[0].m_Name = "$env";
    closure.m_Parameters[0].m_Type = Type::Compose(Type::Form::SharedReference, env.m_Type);
    closure.m_BorrowSource = 0;
    closure.m_Result = k_Value;
    env.m_Closure = &closure;
    env.m_ClosureOnce = true;
    GenericParam p;
    p.m_FnBoundOnce = true;
    Require(!SatisfiesFnBound(program, p, k_Signature, env.m_Type), "non-lending callback admitted environment borrow");
    p.m_FnBoundLending = true;
    Require(SatisfiesFnBound(program, p, k_Signature, env.m_Type), "lending once callback rejected");
    p.m_FnBoundOnce = false;
    Require(!SatisfiesFnBound(program, p, k_Signature, env.m_Type), "once closure admitted repeated calls");
    const auto k_Result = ClosureFnConformance(program, env.m_Type);
    Require(k_Result && k_Result->m_Signature == k_Signature && k_Result->m_Literal == &closure && k_Result->m_OnceBody,
            "closure signature leaked environment");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestConditionalConformance();
        Agni::TestCallableKind();
        Agni::TestClosure();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
