#include <exception>
#include <iostream>
#include <memory>

#include "base/StringHash.hpp"
#include "CheckedModule.hpp"
#include "model/Declarations.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/body/InstanceRequest.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/effects/Capture.hpp"
#include "sema/types/Construction.hpp"
namespace Agni
{
namespace
{
using Testing::Require;
void TestResultShape()
{
    Program program;
    program.m_Units.push_back(Testing::ParseModule("", "root", false));
    program.m_Units.push_back(Testing::ParseModule("", "lib", false));
    program.m_Enumerations = std::make_unique<StringUnorderedMap<Enumeration*>>();
    const auto& root = *program.m_Units[0];
    const auto& lib = *program.m_Units[1];
    const Type k_Result = Type::Result(Type{"void"}, Type{"i32"});
    BodyCheckContext worker;
    worker.m_Speculative = true;
    worker.m_RecordingPlain = true;
    worker.m_CurrentPlainFn = "caller";
    ClearThreadBail();
    {
        const ScopedWorkerContext k_Scope(worker);
        const EffectCaptureScope k_Outer(program);
        Require(k_Outer.Recorder().has_value(), "outer effect disabled");
        {
            const EffectCaptureScope k_Nested(program);
            Require(!k_Nested.Recorder(), "nested effect double-recorded");
        }
        (void)ResolveResultShape(program, root, k_Result, {});
    }
    bool deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
    ClearThreadBail();
    Require(deferred && worker.m_EffectScopeDepth == 0 && worker.m_MissRequest &&
                worker.m_MissRequest->m_Kind == DeferredInstanceRequest::Kind::ResultShape &&
                worker.m_MissRequest->m_Args.size() == 2 && program.m_ResultShapes.empty(),
            "worker published a result or lost its miss");
    program.m_CheckingPhase = Program::k_PhaseBodies;
    ResolveResultShape(program, lib, k_Result, {});
    auto& shape = *program.m_ResultShapes.at(0);
    Require(shape.m_ImportPhase == Program::k_PhaseBodies && !shape.m_RootSeen && shape.m_Variants.size() == 2 &&
                shape.m_Variants[0].m_Fields.empty() && shape.m_Variants[1].m_Fields.size() == 1,
            "wrong result payload or owner");
    program.m_CheckingPhase = Program::k_PhaseSignatures;
    ClearThreadBail();
    {
        const ScopedWorkerContext k_Scope(worker);
        (void)ResolveResultShape(program, lib, k_Result, {});
    }
    deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
    ClearThreadBail();
    Require(deferred && worker.m_DeferNonInstance && !worker.m_MissRequest &&
                shape.m_ImportPhase == Program::k_PhaseBodies,
            "worker changed the earliest import phase");
    ResolveResultShape(program, lib, k_Result, {});
    Require(shape.m_ImportPhase == Program::k_PhaseSignatures && program.m_ResultShapes.size() == 1,
            "serial duplicate or lost phase");
    program.m_RootRechecking = true;
    shape.m_Reclaim = true;
    ResolveResultShape(program, root, k_Result, {});
    Require(shape.m_RootSeen && !shape.m_Reclaim && !program.m_ReclaimFailed, "matching signature failed to reclaim");
    shape.m_RootSeen = false;
    shape.m_Reclaim = true;
    auto changed = k_Result;
    changed.m_Spelling = "OtherSpelling";
    ResolveResultShape(program, root, changed, {});
    Require(program.m_ReclaimFailed && program.m_ResultShapes.size() == 1, "reclaimed changed root spelling");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestResultShape();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
