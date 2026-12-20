#include "sema/generics/ConcreteCalls.hpp"

#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "CheckedModule.hpp"
#include "model/BodyChecks.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerOutcome.hpp"
#include "sema/generics/ConstForTarget.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/VerdictBypass.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestTransitiveRequirement()
{
    auto program = Testing::CheckModule("struct Item {value:u32;} fn entry(){} fn inner(){}");
    auto& unit = *program.m_Units.front();
    auto& entry = unit.m_Module.m_Functions.at(0);
    auto& inner = unit.m_Module.m_Functions.at(1);
    entry.m_LinkName = "probe";
    ProgramConstForReq obligation;
    obligation.m_Fn = &inner;
    obligation.m_SiteModule = "test";
    obligation.m_Target = program.m_Structures->at("test.Item")->m_Type;
    obligation.m_Bound.m_Name = "Field";
    obligation.m_Bound.m_CopyBound = true;
    size_t prefixes = 0;
    CheckConstForTarget(program, obligation, obligation.m_Target, *unit.m_Source, {1, 2},
                        [&]
                        {
                            ++prefixes;
                            return std::string("unused");
                        });
    Require(prefixes == 0, "built diagnostic context for a satisfied requirement");
    obligation.m_Bound.m_RecordBound = true;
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
    auto& verdict = program.m_VerifiedInstanceVerdicts["probe()"];
    verdict.m_Passed = true;
    verdict.m_VerdictKey[0] = 1;
    verdict.m_TemplateDigest[0] = 1;
    verdict.m_LayoutDigest[0] = 1;
    verdict.m_ImplDigest[0] = 1;
    verdict.m_ConstDigest[0] = 1;
    const VerdictBypassContext k_Bypass(program);
    Require(!k_Bypass.CachedPass(entry, {}, k_Edges), "unchecked source accepted an old verdict");
    CheckConcreteCalls(program, k_Requirements, k_Edges, k_Visit);
    const auto& diagnostics = unit.m_Source->m_Diagnostics;
    Require(passes == 1 && program.m_InstanceVerdictCheckerMisses == 1 && diagnostics.size() == 1 &&
                diagnostics.front().m_Code == "E0806" && diagnostics.front().m_Span.m_Start == 2 &&
                diagnostics.front().m_Message.find("instantiation chain: entry -> inner") != std::string::npos,
            "cyclic obligations failed to preserve the first path and diagnostic "
            "site");
    unit.m_SnapshotHydrated = true;
    CheckConcreteCalls(program, k_Requirements, k_Edges, k_Visit);
    Require(passes == 2 && program.m_InstanceVerdictCheckerHits == 1 && diagnostics.size() == 1,
            "complete hydrated verdict rechecked obligations");
    verdict.m_ConstDigest = {};
    Require(!k_Bypass.CachedPass(entry, {}, k_Edges), "accepted an incomplete cached verdict");
}
void TestDeferredReference()
{
    auto program = Testing::CheckModule("fn entry(){} fn inner<T>(){}");
    auto& unit = *program.m_Units.front();
    auto& entry = unit.m_Module.m_Functions.at(0);
    auto& inner = unit.m_Module.m_Functions.at(1);
    auto parameter = ScopedParameter(unit, {1, 2}, "T");
    parameter.m_Traits = std::make_shared<TypeTraits>();
    parameter.m_Traits->m_Borrows = true;
    inner.m_Result = Type::Compose(Type::Form::SharedReference, parameter);
    const auto k_Reference = Type::Compose(Type::Form::SharedReference, Type{"u32"});
    const GenericCallEdges k_Edges{{&entry, {{&entry, &inner, {k_Reference}}}}};
    const std::vector<ConcreteGenericCall> k_Calls{{&entry, {}, &unit, {4, 5}}};
    CheckConcreteCalls(program, {}, k_Edges,
                       [&](const auto& pass)
                       {
                           pass.Check(k_Calls);
                       });
    const auto& diagnostics = unit.m_Source->m_Diagnostics;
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
