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
namespace Agni {
namespace {
using testing::Require;
void TestResultShape() {
  Program program;
  program.m_Units.push_back(testing::ParseModule("", "root", false));
  program.m_Units.push_back(testing::ParseModule("", "lib", false));
  program.m_Enumerations = std::make_unique<StringUnorderedMap<Enumeration*>>();
  const auto& root = *program.m_Units[0];
  const auto& lib = *program.m_Units[1];
  Type result = Type::Result(Type{"void"}, Type{"i32"});
  BodyCheckContext worker;
  worker.speculative = true;
  worker.recording_plain = true;
  worker.current_plain_fn = "caller";
  ClearThreadBail();
  {
    const ScopedWorkerContext scope(worker);
    const EffectCaptureScope outer(program);
    Require(outer.Recorder().has_value(), "outer effect disabled");
    {
      const EffectCaptureScope nested(program);
      Require(!nested.Recorder(), "nested effect double-recorded");
    }
    (void)ResolveResultShape(program, root, result, {});
  }
  bool deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
  ClearThreadBail();
  Require(deferred && worker.effect_scope_depth == 0 && worker.miss_request &&
              worker.miss_request->kind ==
                  DeferredInstanceRequest::Kind::kResultShape &&
              worker.miss_request->args.size() == 2 &&
              program.m_ResultShapes.empty(),
          "worker published a result or lost its miss");
  program.m_CheckingPhase = Program::k_PhaseBodies;
  ResolveResultShape(program, lib, result, {});
  auto& shape = *program.m_ResultShapes.at(0);
  Require(shape.m_ImportPhase == Program::k_PhaseBodies && !shape.m_RootSeen &&
              shape.m_Variants.size() == 2 && shape.m_Variants[0].m_Fields.empty() &&
              shape.m_Variants[1].m_Fields.size() == 1,
          "wrong result payload or owner");
  program.m_CheckingPhase = Program::k_PhaseSignatures;
  ClearThreadBail();
  {
    const ScopedWorkerContext scope(worker);
    (void)ResolveResultShape(program, lib, result, {});
  }
  deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
  ClearThreadBail();
  Require(deferred && worker.defer_non_instance && !worker.miss_request &&
              shape.m_ImportPhase == Program::k_PhaseBodies,
          "worker changed the earliest import phase");
  ResolveResultShape(program, lib, result, {});
  Require(shape.m_ImportPhase == Program::k_PhaseSignatures &&
              program.m_ResultShapes.size() == 1,
          "serial duplicate or lost phase");
  program.m_RootRechecking = true;
  shape.m_Reclaim = true;
  ResolveResultShape(program, root, result, {});
  Require(shape.m_RootSeen && !shape.m_Reclaim && !program.m_ReclaimFailed,
          "matching signature failed to reclaim");
  shape.m_RootSeen = false;
  shape.m_Reclaim = true;
  auto changed = result;
  changed.m_Spelling = "OtherSpelling";
  ResolveResultShape(program, root, changed, {});
  Require(program.m_ReclaimFailed && program.m_ResultShapes.size() == 1,
          "reclaimed changed root spelling");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestResultShape();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
