#include "sema/generics/ConcreteCalls.hpp"

#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "checked_module.h"
#include "model/BodyChecks.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/worker_outcome.h"
#include "sema/generics/ConstForTarget.hpp"
#include "sema/generics/parameters.h"
#include "sema/generics/VerdictBypass.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using testing::Require;
void TestTransitiveRequirement()
{
    auto program = testing::CheckModule("struct Item {value:u32;} fn entry(){} fn inner(){}");
    auto& unit = *program.units.front();
    auto& entry = unit.module.functions.at(0);
    auto& inner = unit.module.functions.at(1);
    entry.link_name = "probe";
    ProgramConstForReq obligation;
    obligation.fn = &inner;
    obligation.site_module = "test";
    obligation.target = program.structures->at("test.Item")->type;
    obligation.bound.name = "Field";
    obligation.bound.copy_bound = true;
    size_t prefixes = 0;
    CheckConstForTarget(program, obligation, obligation.target, *unit.source, {1, 2},
                        [&]
                        {
                            ++prefixes;
                            return std::string("unused");
                        });
    Require(prefixes == 0, "built diagnostic context for a satisfied requirement");
    obligation.bound.record_bound = true;
    const ConstForRequirements k_Requirements{{&inner, {obligation}}};
    const GenericCallEdges k_Edges{{&entry, {{&entry, &inner, {}}}}, {&inner, {{&inner, &entry, {}}}}};
    const std::vector<ConcreteGenericCall> k_Calls{{&entry, {}, &unit, {2, 3}}};
    size_t passes = 0;
    const auto k_Visit = [&](const auto& pass)
    {
        ++passes;
        pass.Check(k_Calls);
    };
    CheckConcreteCalls(program, {}, {}, k_Visit);
    Require(passes == 0, "empty graph started a pass");
    auto& verdict = program.verified_instance_verdicts["probe()"];
    verdict.passed = true;
    verdict.verdict_key[0] = 1;
    verdict.template_digest[0] = 1;
    verdict.layout_digest[0] = 1;
    verdict.impl_digest[0] = 1;
    verdict.const_digest[0] = 1;
    const VerdictBypassContext k_Bypass(program);
    Require(!k_Bypass.CachedPass(entry, {}, k_Edges), "unchecked source accepted an old verdict");
    CheckConcreteCalls(program, k_Requirements, k_Edges, k_Visit);
    const auto& diagnostics = unit.source->m_Diagnostics;
    Require(passes == 1 && program.instance_verdict_checker_misses == 1 && diagnostics.size() == 1 &&
                diagnostics.front().m_Code == "E0806" && diagnostics.front().m_Span.m_Start == 2 &&
                diagnostics.front().m_Message.find("instantiation chain: entry -> inner") != std::string::npos,
            "cyclic obligations failed to preserve the first path and diagnostic "
            "site");
    unit.snapshot_hydrated = true;
    CheckConcreteCalls(program, k_Requirements, k_Edges, k_Visit);
    Require(passes == 2 && program.instance_verdict_checker_hits == 1 && diagnostics.size() == 1,
            "complete hydrated verdict rechecked obligations");
    verdict.const_digest = {};
    Require(!k_Bypass.CachedPass(entry, {}, k_Edges), "accepted an incomplete cached verdict");
}
void TestDeferredReference()
{
    auto program = testing::CheckModule("fn entry(){} fn inner<T>(){}");
    auto& unit = *program.units.front();
    auto& entry = unit.module.functions.at(0);
    auto& inner = unit.module.functions.at(1);
    auto parameter = ScopedParameter(unit, {1, 2}, "T");
    parameter.traits = std::make_shared<TypeTraits>();
    parameter.traits->borrows = true;
    inner.result = Type::compose(Type::SharedReference, parameter);
    const auto k_Reference = Type::compose(Type::SharedReference, Type{"u32"});
    const GenericCallEdges k_Edges{{&entry, {{&entry, &inner, {k_Reference}}}}};
    const std::vector<ConcreteGenericCall> k_Calls{{&entry, {}, &unit, {4, 5}}};
    CheckConcreteCalls(program, {}, k_Edges,
                       [&](const auto& pass)
                       {
                           pass.Check(k_Calls);
                       });
    const auto& diagnostics = unit.source->m_Diagnostics;
    Require(diagnostics.size() == 1 && diagnostics.front().m_Code == "E0902" && diagnostics.front().m_Span.m_Start == 4,
            "nested reference from an indirect instance missed the outer call site");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestTransitiveRequirement();
        Agni::TestDeferredReference();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
