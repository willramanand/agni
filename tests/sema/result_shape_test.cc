#include <exception>
#include <iostream>
#include <memory>

#include "base/StringHash.hpp"
#include "checked_module.h"
#include "model/Declarations.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/body/instance_request.h"
#include "sema/body/worker_context.h"
#include "sema/effects/capture.h"
#include "sema/types/construction.h"
namespace Agni {
namespace {
using testing::Require;
void TestResultShape() {
  Program program;
  program.units.push_back(testing::ParseModule("", "root", false));
  program.units.push_back(testing::ParseModule("", "lib", false));
  program.enumerations = std::make_unique<StringUnorderedMap<Enumeration*>>();
  const auto& root = *program.units[0];
  const auto& lib = *program.units[1];
  Type result = Type::result(Type{"void"}, Type{"i32"});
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
              program.result_shapes.empty(),
          "worker published a result or lost its miss");
  program.checking_phase = Program::phase_bodies;
  ResolveResultShape(program, lib, result, {});
  auto& shape = *program.result_shapes.at(0);
  Require(shape.import_phase == Program::phase_bodies && !shape.root_seen &&
              shape.variants.size() == 2 && shape.variants[0].fields.empty() &&
              shape.variants[1].fields.size() == 1,
          "wrong result payload or owner");
  program.checking_phase = Program::phase_signatures;
  ClearThreadBail();
  {
    const ScopedWorkerContext scope(worker);
    (void)ResolveResultShape(program, lib, result, {});
  }
  deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
  ClearThreadBail();
  Require(deferred && worker.defer_non_instance && !worker.miss_request &&
              shape.import_phase == Program::phase_bodies,
          "worker changed the earliest import phase");
  ResolveResultShape(program, lib, result, {});
  Require(shape.import_phase == Program::phase_signatures &&
              program.result_shapes.size() == 1,
          "serial duplicate or lost phase");
  program.root_rechecking = true;
  shape.reclaim = true;
  ResolveResultShape(program, root, result, {});
  Require(shape.root_seen && !shape.reclaim && !program.reclaim_failed,
          "matching signature failed to reclaim");
  shape.root_seen = false;
  shape.reclaim = true;
  auto changed = result;
  changed.spelling = "OtherSpelling";
  ResolveResultShape(program, root, changed, {});
  Require(program.reclaim_failed && program.result_shapes.size() == 1,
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
