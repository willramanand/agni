#include "sema/conformance/DefaultMethods.hpp"

#include <exception>
#include <iostream>
#include <vector>

#include "checked_module.h"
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
#include "sema/generics/parameters.h"
#include "sema/generics/StorePlan.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using testing::Require;
void TestDefaultMethodArena()
{
    auto program = testing::CheckModule("interface Value {fn get(self:&Self):u32{return 7;}} struct Item {}");
    auto& unit = *program.units.front();
    const auto& interface = unit.module.interfaces.front();
    const auto& requirement = interface.requirements.front();
    const auto& target = program.structures->at("test.Item")->type;
    std::vector<DefaultConformanceUse> uses;
    Require(requirement.default_template, "missing checked default template");
    {
        AstArena scratch;
        const AstArenaScope k_Active(&scratch);
        auto* method = SynthesizeDefaultMethod(program, uses, unit, interface, requirement, target, "Item", "item_get",
                                               {1, 2}, false, nullptr, {}, {});
        Require(current_ast_arena == &scratch && scratch.allocated_bytes() == 0 &&
                    method == unit.module.synthesized_methods.back().get() && method->body.is_arena() &&
                    uses.size() == 1 && uses.front().m_Synthesized == method &&
                    uses.front().m_DefaultTemplate == requirement.default_template && uses.front().m_Unit == &unit,
                "default method lost module ownership or the enclosing arena");
    }
    const auto& method = *uses.front().m_Synthesized;
    const auto& call = method.body->statements.at(0)->expr;
    Require(call && call->kind == Expr::Call && call->instance_call &&
                call->instance_call->generic == requirement.default_template &&
                call->instance_call->args.at(0) == target && call->args.at(0)->kind == Expr::Name &&
                method.parameters.front().type == Type::compose(Type::SharedReference, target),
            "default receiver or template dispatch changed after leaving the "
            "enclosing arena");
}
void TestStorePlan()
{
    auto program = testing::CheckModule("");
    auto& unit = *program.units.front();
    Function function;
    auto& generic = function.generics.emplace_back();
    generic.name = "T";
    generic.ref = true;
    generic.type = ScopedParameter(unit, {1, 2}, "T");
    function.parameters.resize(3);
    function.parameters[0].type = Type::compose(Type::MutableReference, generic.type);
    function.parameters[1].type = generic.type;
    function.parameters[2].type = Type::compose(Type::SharedReference, generic.type);
    const auto k_Direct = BuildStorePlan(program, function);
    Require(k_Direct && k_Direct->size() == 1 && k_Direct->front().exact && k_Direct->front().dest == 0 &&
                k_Direct->front().sources.size() == 2 && k_Direct->front().sources[0].kind == StoreInto::Value &&
                k_Direct->front().sources[1].kind == StoreInto::Referent,
            "direct store plan lost its source kinds");
    const auto k_Callable = Type::fn_interface_type("Fn", {function.parameters[0].type, generic.type}, Type{"void"});
    const auto k_Bound = BuildStorePlan(program, function, &k_Callable);
    Require(k_Bound && k_Bound->front().dest == 1 && k_Bound->front().sources.at(0).index == 2,
            "bound call overwrote its closure slot");
    function.parameters.resize(1);
    Require(!BuildStorePlan(program, function), "empty plan allocated a result");
}
void TestMarkerDeferral()
{
    auto program = testing::CheckModule("interface Backend {type Item: Plain;} struct Padded {tag:u8; "
                                        "value:u32;}");
    auto& unit = *program.units.front();
    AssociatedChecks checks;
    checks.Enqueue(
        {&unit, &unit, &unit.module.interfaces.front(), "Item", program.structures->at("test.Padded")->type, {1, 2}});
    Require(checks.CheckBounds(program) == SemaBailKind::None, "marker check stopped unexpectedly");
    Require(unit.source->m_Diagnostics.empty(), "marker checked before traits were final");
    checks.CheckMarkers(program);
    Require(checks.CheckBounds(program) == SemaBailKind::None, "marker recheck stopped unexpectedly");
    checks.CheckMarkers(program);
    const auto& diagnostics = unit.source->m_Diagnostics;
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
