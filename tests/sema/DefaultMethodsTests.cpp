#include "sema/conformance/DefaultMethods.hpp"

#include <exception>
#include <iostream>
#include <vector>

#include "CheckedModule.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/conformance/AssociatedChecks.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/StorePlan.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestDefaultMethodArena()
{
    auto program = Testing::CheckModule("interface Value {fn get(self:&Self):u32{return 7;}} struct Item {}");
    auto& unit = *program.m_Units.front();
    const auto& interface = unit.m_Module.m_Interfaces.front();
    const auto& requirement = interface.m_Requirements.front();
    const auto& target = program.m_Structures->at("test.Item")->m_Type;
    std::vector<DefaultConformanceUse> uses;
    Require(requirement.m_DefaultTemplate, "missing checked default template");
    {
        AstArena scratch;
        const AstArenaScope k_Active(&scratch);
        auto* method = SynthesizeDefaultMethod(program, uses, unit, interface, requirement, target, "Item", "item_get",
                                               {1, 2}, false, nullptr, {}, {});
        Require(g_CurrentAstArena == &scratch && scratch.AllocatedBytes() == 0 &&
                    method == unit.m_Module.m_SynthesizedMethods.back().get() && method->m_Body.IsArena() &&
                    uses.size() == 1 && uses.front().m_Synthesized == method &&
                    uses.front().m_DefaultTemplate == requirement.m_DefaultTemplate && uses.front().m_Unit == &unit,
                "default method lost module ownership or the enclosing arena");
    }
    const auto& method = *uses.front().m_Synthesized;
    const auto& call = method.m_Body->m_Statements.at(0)->m_Expr;
    Require(call && call->m_Kind == Expr::Kind::Call && call->m_InstanceCall &&
                call->m_InstanceCall->m_Generic == requirement.m_DefaultTemplate &&
                call->m_InstanceCall->m_Args.at(0) == target && call->m_Args.at(0)->m_Kind == Expr::Kind::Name &&
                method.m_Parameters.front().m_Type == Type::Compose(Type::Form::SharedReference, target),
            "default receiver or template dispatch changed after leaving the "
            "enclosing arena");
}
void TestStorePlan()
{
    auto program = Testing::CheckModule("");
    const auto& unit = *program.m_Units.front();
    Function function;
    auto& generic = function.m_Generics.emplace_back();
    generic.m_Name = "T";
    generic.m_Ref = true;
    generic.m_Type = ScopedParameter(unit, {1, 2}, "T");
    function.m_Parameters.resize(3);
    function.m_Parameters[0].m_Type = Type::Compose(Type::Form::MutableReference, generic.m_Type);
    function.m_Parameters[1].m_Type = generic.m_Type;
    function.m_Parameters[2].m_Type = Type::Compose(Type::Form::SharedReference, generic.m_Type);
    const auto k_Direct = BuildStorePlan(program, function);
    Require(k_Direct && k_Direct->size() == 1 && k_Direct->front().m_Exact && k_Direct->front().m_Dest == 0 &&
                k_Direct->front().m_Sources.size() == 2 &&
                k_Direct->front().m_Sources[0].m_Kind == StoreInto::Kind::Value &&
                k_Direct->front().m_Sources[1].m_Kind == StoreInto::Kind::Referent,
            "direct store plan lost its source kinds");
    const auto k_Callable =
        Type::FnInterfaceType("Fn", {function.m_Parameters[0].m_Type, generic.m_Type}, Type{"void"});
    const auto k_Bound = BuildStorePlan(program, function, &k_Callable);
    Require(k_Bound && k_Bound->front().m_Dest == 1 && k_Bound->front().m_Sources.at(0).m_Index == 2,
            "bound call overwrote its closure slot");
    function.m_Parameters.resize(1);
    Require(!BuildStorePlan(program, function), "empty plan allocated a result");
}
void TestMarkerDeferral()
{
    auto program = Testing::CheckModule("interface Backend {type Item: Plain;} struct Padded {tag:u8; "
                                        "value:u32;}");
    auto& unit = *program.m_Units.front();
    AssociatedChecks checks;
    checks.Enqueue({&unit,
                    &unit,
                    &unit.m_Module.m_Interfaces.front(),
                    "Item",
                    program.m_Structures->at("test.Padded")->m_Type,
                    {1, 2}});
    Require(checks.CheckBounds(program) == SemaBailKind::None, "marker check stopped unexpectedly");
    Require(unit.m_Source->m_Diagnostics.empty(), "marker checked before traits were final");
    checks.CheckMarkers(program);
    Require(checks.CheckBounds(program) == SemaBailKind::None, "marker recheck stopped unexpectedly");
    checks.CheckMarkers(program);
    const auto& diagnostics = unit.m_Source->m_Diagnostics;
    Require(diagnostics.size() == 1 && diagnostics.front().m_Code == "E0414" && diagnostics.front().m_Span.m_Start == 1,
            "deferred marker was lost or repeated");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestDefaultMethodArena();
        Agni::TestStorePlan();
        Agni::TestMarkerDeferral();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
