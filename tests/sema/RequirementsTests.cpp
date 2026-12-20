#include "sema/conformance/Requirements.hpp"

#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <string>

#include "checked_module.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/conformance/InterfaceResolution.hpp"
#include "sema/conformance/Targets.hpp"
#include "source/source_file.h"
namespace crux
{
namespace
{
using testing::Require;
void TestInterfaceArguments()
{
    auto program = testing::CheckModule("interface Pair<Rhs=Self> {} struct Item {x:u32;}");
    auto& unit = *program.units.front();
    const auto k_Target = ResolveConformanceTarget(program, unit, Type{"Item"}, {1, 2});
    size_t calls = 0;
    const auto k_Self = [&]
    {
        ++calls;
        return k_Target;
    };
    const auto k_Omitted = ResolveInterface(program, unit, Type{"Pair"}, {1, 2}, k_Self);
    Require(calls == 1 && k_Omitted.m_Owner == &unit && k_Omitted.m_Home == &unit.module &&
                k_Omitted.m_Interface == &unit.module.interfaces.front() &&
                k_Omitted.m_Arguments.at("Rhs") == k_Target && k_Omitted.m_InstanceArguments.at(0) == k_Target,
            "omitted interface parameter was not resolved as Self");
    Type written{"Pair"};
    auto arguments = std::make_shared<TypeArguments>(1);
    arguments->at(0).type = Type{"u32"};
    written.args = arguments;
    const auto k_Explicit = ResolveInterface(program, unit, written, {1, 2}, k_Self);
    Require(calls == 1 && k_Explicit.m_Arguments.at("Rhs") == Type{"u32"} && !k_Explicit.m_LocalArgument,
            "explicit interface argument evaluated the default");
    CheckConformanceSafety(*unit.source, true, *k_Explicit.m_Interface, {2, 3});
    Require(unit.source->diagnostics.size() == 1 && unit.source->diagnostics.front().code == "E0102",
            "unsafe marker lost its recoverable diagnostic");
    Require(IsStatementMethodTarget(program, Type{"u32"}) && !IsStatementMethodTarget(program, k_Target),
            "record and scalar methods followed the same lookup path");
}
void TestRequirementParts()
{
    auto program = testing::CheckModule("interface Read {type Item; fn read(self:&Self,n:u32):Self.Item;} struct "
                                        "Box {v:u32;} fn readBox(self:&Box,n:u32):u32{return self.v;}");
    auto& unit = *program.units.front();
    const auto& interface = unit.module.interfaces.front();
    const auto& requirement = interface.requirements.front();
    const auto& method = unit.module.functions.front();
    const auto& target = program.structures->at("test.Box")->type;
    RequirementMatcher matcher(program);
    for (const auto& parameter : requirement.parameters)
        matcher.Resolve(unit, interface, parameter.type, parameter.span);
    matcher.Resolve(unit, interface, requirement.result, requirement.span);
    const auto& concrete = requirement.parameters.at(1).type;
    Require(matcher.Parts().at({&interface, &concrete}) == Type{"u32"} &&
                !matcher.Parts().contains({&interface, &requirement.result}),
            "resolver cached unresolved Self parts");
    RequirementBindings bindings{&unit, &target, {{"Item", Type{"u32"}}}, &interface, {}};
    Require(matcher.Matches(requirement, method, bindings), "substituted method was rejected");
    bindings.m_Types.at("Item") = Type{"bool"};
    Require(!matcher.Matches(requirement, method, bindings), "stale projection reused across matches");
}
} // namespace
} // namespace crux
auto main() -> int
{
    try
    {
        crux::TestInterfaceArguments();
        crux::TestRequirementParts();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
