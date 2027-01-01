#include "sema/generics/Bounds.hpp"

#include <string>
#include <utility>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/SelfTypes.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
auto Parameters(const Unit& unit, std::vector<std::string> bounds) -> std::vector<GenericParam>
{
    std::vector<GenericParam> params(1);
    auto& p = params.front();
    p.m_Span = {0, 1};
    p.m_Name = "T";
    p.m_Type = ScopedParameter(unit, p.m_Span, p.m_Name);
    p.m_Bounds = std::move(bounds);
    return params;
}
auto Rejects(Program& program, Unit& unit, std::vector<GenericParam>& params, BoundSite site) -> bool
{
    ClearThreadBail();
    ResolveBounds(program, unit, params, site);
    const bool k_Stopped = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    return k_Stopped;
}
void TestLocalBounds()
{
    auto program = Testing::CheckModule("");
    auto& unit = *program.m_Units.front();
    Source local;
    local.m_Text = "T";
    BodyCheckContext context;
    context.m_Program = &program;
    context.m_Unit = &unit;
    context.m_TaskSource = &local;
    AssociatedType associated;
    associated.m_Bound = Parameters(unit, {"Plain"});
    {
        const ScopedWorkerContext k_Worker(context);
        auto params = Parameters(unit, {"Copy", "Copy"});
        Require(Rejects(program, unit, params, BoundSite::Local) && local.m_Diagnostics.at(0).m_Code == "E0101" &&
                    local.m_Diagnostics[0].m_Message == "duplicate bound 'Copy'" &&
                    unit.m_Source->m_Diagnostics.empty(),
                "worker wrote a bound diagnostic to the shared source");
        ClearThreadBail();
        (void)AssociatedTypeBound(program, unit, associated);
        const bool k_Deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
        ClearThreadBail();
        Require(k_Deferred && context.m_DeferNonInstance && !associated.m_BoundResolved,
                "worker mutated the associated bound cache");
    }
    const auto k_Outer = Parameters(unit, {});
    const TypeParameters k_Scope(program, k_Outer);
    const auto* resolved = AssociatedTypeBound(program, unit, associated);
    Require(resolved && resolved->m_PlainBound && associated.m_BoundResolved &&
                ActiveTypeParameters(program) == &k_Outer,
            "serial replay lost parameter context or resolved bound");
    {
        const ScopedWorkerContext k_Worker(context);
        Require(AssociatedTypeBound(program, unit, associated) == resolved,
                "worker did not reuse resolved associated bound");
    }
    AssociatedType invalid;
    invalid.m_Bound = Parameters(unit, {"Linear"});
    ClearThreadBail();
    AssociatedTypeBound(program, unit, invalid);
    const bool k_Rejected = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Rejected && ActiveTypeParameters(program) == &k_Outer, "failed bound resolution leaked the active scope");
}
void TestDeclaredBounds()
{
    auto program = Testing::CheckModule("");
    auto& unit = *program.m_Units.front();
    auto& iface = unit.m_Module.m_Interfaces.emplace_back();
    iface.m_Name = "Old";
    iface.m_ModuleName = unit.m_Module.m_Name;
    auto& annotation = iface.m_Annotations.emplace_back();
    annotation.m_Space = "lint";
    annotation.m_Name = "deprecated";
    auto params = Parameters(unit, {"Old"});
    ResolveBounds(program, unit, params, BoundSite::Local);
    Require(params[0].m_Interfaces.size() == 1 && unit.m_Source->m_Warnings.empty(),
            "local interface resolution changed");
    ResolveBounds(program, unit, params, BoundSite::Type);
    Require(params[0].m_Interfaces.size() == 1 && unit.m_Source->m_Warnings.at(0).m_Code == "W0937",
            "declaration lost interface deprecation");
    params[0].m_Bounds.clear();
    params[0].m_CopyBound = true;
    params[0].m_Type.m_Traits.reset();
    ResolveBounds(program, unit, params, BoundSite::Local);
    Require(!params[0].m_Type.m_Traits, "local projection reset its precomputed traits");
    ResolveBounds(program, unit, params, BoundSite::Function);
    Require(params[0].m_Type.m_Traits && params[0].m_Type.m_Traits->m_Copyable,
            "declaration did not synchronize the inherited projection");
}
void TestClosureBounds()
{
    auto program = Testing::CheckModule("");
    auto& unit = *program.m_Units.front();
    auto params = Parameters(unit, {"FnOnce"});
    params[0].m_FnBound = Type::FunctionPointer({}, Type{"u32"});
    ResolveBounds(program, unit, params, BoundSite::Function);
    Require(params[0].m_FnBoundOnce && params[0].m_FnSignature && params[0].m_Type.BorrowParameter(),
            "function lost its closure signature");
    params[0].m_Bounds.emplace_back("Transfer");
    ResolveBounds(program, unit, params, BoundSite::RefStruct);
    Require(params[0].m_FnBoundOnce && params[0].m_TransferBound && !params[0].m_Type.BorrowParameter(),
            "transfer closure implied a borrow");
    Require(Rejects(program, unit, params, BoundSite::Local) && unit.m_Source->m_Diagnostics.back().m_Code == "E0901",
            "local bound accepted a closure");
    Require(Rejects(program, unit, params, BoundSite::Type) && unit.m_Source->m_Diagnostics.back().m_Code == "E0901",
            "ordinary structure accepted a closure");
}
void TestAsyncProjections()
{
    auto program = Testing::CheckModule("");
    auto& unit = *program.m_Units.front();
    auto params = Parameters(unit, {});
    Interface iface;
    auto& associated = iface.m_Types.emplace_back();
    associated.m_Name = "Item";
    associated.m_Ref = true;
    auto& method = iface.m_Requirements.emplace_back();
    method.m_Name = "get";
    method.m_AsyncFunction = true;
    method.m_Parameters.emplace_back().m_Type = Type{"Self.Item"};
    const TypeParameters k_Scope(program, params);
    AppendAsyncOpProjections(program, params[0], params[0].m_Type, &unit, iface, {}, "T.");
    const auto& projected = params[0].m_Projections.at(0);
    Require(projected.m_Name == "T.get.Op" && projected.m_Type.BorrowParameter() &&
                ActiveTypeParameters(program) == &params,
            "async projection lost associated borrows or scope");
    iface.m_Poisoned = true;
    Require(!AsyncRequirementBorrows(program, &unit, iface, method), "poisoned async requirement reported borrows");
}
void TestOrderExplicitSelfEq()
{
    // CR-158: compare Eq argument with current parameter instead of checking presence.
    auto program = Testing::CheckModule("interface Eq<Rhs = Self> {} interface Order {}");
    auto& unit = *program.m_Units.front();
    const auto& eq = unit.m_Module.m_Interfaces.at(0);
    const auto& order = unit.m_Module.m_Interfaces.at(1);
    program.m_LangInterfaces[static_cast<size_t>(LangItem::Eq)] = &eq;
    program.m_LangInterfaces[static_cast<size_t>(LangItem::Order)] = &order;

    const auto k_MakeTwoParams = [&](const std::optional<Type>& eqArg) -> std::vector<GenericParam>
    {
        std::vector<GenericParam> params(2);
        params[0].m_Name = "T";
        params[0].m_Span = {0, 1};
        params[0].m_Type = ScopedParameter(unit, params[0].m_Span, "T");
        params[0].m_Bounds = {"Order", "Eq"};
        params[0].m_BoundArgs.push_back(nullptr);
        if (eqArg.has_value())
        {
            auto args = std::make_shared<TypeArguments>();
            args->push_back(TypeArgument{*eqArg, nullptr, {2, 3}});
            params[0].m_BoundArgs.push_back(std::move(args));
        }
        else
        {
            params[0].m_BoundArgs.push_back(nullptr);
        }
        params[1].m_Name = "U";
        params[1].m_Span = {4, 5};
        params[1].m_Type = ScopedParameter(unit, params[1].m_Span, "U");
        return params;
    };

    // Implicit Eq<Self>.
    auto implicitParams = k_MakeTwoParams(std::nullopt);
    {
        const TypeParameters k_Scope(program, implicitParams);
        Require(!Rejects(program, unit, implicitParams, BoundSite::Function), "implicit Eq with Order rejected");
    }
    // Explicit Eq<T> (self parameter).
    auto selfParams = k_MakeTwoParams(Type{"T"});
    {
        const TypeParameters k_Scope(program, selfParams);
        Require(!Rejects(program, unit, selfParams, BoundSite::Function), "explicit Eq<T> with Order rejected");
    }
    // Distinct type parameter Eq<U>.
    auto otherParam = k_MakeTwoParams(Type{"U"});
    {
        const TypeParameters k_Scope(program, otherParam);
        Require(Rejects(program, unit, otherParam, BoundSite::Function) &&
                    unit.m_Source->m_Diagnostics.back().m_Code == "E0101",
                "distinct Eq<U> with Order accepted");
    }
    // Distinct concrete type Eq<u32>.
    auto concreteParam = k_MakeTwoParams(Type{"u32"});
    {
        const TypeParameters k_Scope(program, concreteParam);
        Require(Rejects(program, unit, concreteParam, BoundSite::Function) &&
                    unit.m_Source->m_Diagnostics.back().m_Code == "E0101",
                "distinct Eq<u32> with Order accepted");
    }
}
void TestDeepAcyclicBoundExpansion()
{
    std::string src = "interface I0 {}\n";
    for (size_t i = 1; i <= 33; ++i)
    {
        src += "interface I" + std::to_string(i) + ": I" + std::to_string(i - 1) + " {}\n";
    }
    auto program = Testing::CheckModule(src);
    auto& unit = *program.m_Units.front();
    auto params = Parameters(unit, {"I33"});
    ResolveBounds(program, unit, params, BoundSite::Function);
    Require(params[0].m_Interfaces.size() == 34, "ResolveBounds truncated 33-level acyclic chain");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    Agni::TestLocalBounds();
    Agni::TestDeclaredBounds();
    Agni::TestClosureBounds();
    Agni::TestAsyncProjections();
    Agni::TestOrderExplicitSelfEq();
    Agni::TestDeepAcyclicBoundExpansion();
    return 0;
}
