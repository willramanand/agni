#include "sema/body/WorkerContext.hpp"

#include <cstdint>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <utility>

#include "diagnostics/Recovery.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/body/InstanceRequest.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
void Require(bool ok, const char* message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

void TestWorkerLifetime() {
  Program program;
  Unit home;
  Unit other;
  Source canonical;
  Source worker;
  home.m_Source = &canonical;
  program.m_AliasResultPositions = 17;
  BodyCheckContext context;
  context.unit = &home;
  context.task_source = &worker;
  context.base_alias_result_positions = SIZE_MAX - 2;
  context.delta_alias_result_positions = 4;
  Require(
      ActiveWorkerLayouts() == nullptr && ActiveUnitSource(home) == &canonical,
      "serial source routed to worker");
  {
    const ScopedWorkerContext install(context);
    Require(ActiveUnitSource(home) == &worker &&
                ActiveWorkerLayouts() == &context.layout_cache,
            "worker did not own diagnostics and layouts");
    Require(ActiveAliasResultPositions(program) == SIZE_MAX,
            "worker result budget wrapped");
    ActiveTypeNesting(program) = 3;
    Require(context.type_nesting == 3 && program.m_TypeNesting == 0,
            "worker wrote shared type state");
    bool separate = false;
    std::thread sibling([&] {
      separate = ActiveWorkerLayouts() == nullptr &&
                 ActiveUnitSource(home) == &canonical;
    });
    sibling.join();
    Require(separate, "worker context leaked across threads");
    BodyCheckContext nested;
    ClearThreadBail();
    {
      const ScopedWorkerContext inner(nested);
      DeferredInstanceRequest request;
      request.kind = DeferredInstanceRequest::Kind::kTuple;
      request.canonical_key = "T";
      DeferInstanceTask(std::move(request));
    }
    const bool deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
    ClearThreadBail();
    Require(deferred && nested.miss_request &&
                nested.miss_request->kind ==
                    DeferredInstanceRequest::Kind::kTuple &&
                nested.miss_request->canonical_key == "T" &&
                !nested.defer_non_instance,
            "instance deferral lost request");
    Require(ActiveWorkerLayouts() == &context.layout_cache,
            "unwinding failed to restore outer worker");
    context.miss_request.emplace();
    ClearThreadBail();
    Require(ActiveUnitSource(other) == nullptr &&
                CurrentThreadBail() == ThreadBailKind::Deferred,
            "foreign diagnostic did not defer");
    ClearThreadBail();
    Require(context.defer_non_instance && !context.miss_request,
            "foreign source retained a stale request");
  }
  Require(ActiveWorkerLayouts() == nullptr &&
              ActiveUnitSource(home) == &canonical &&
              ActiveAliasResultPositions(program) == 17,
          "serial context not restored");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestWorkerLifetime();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
