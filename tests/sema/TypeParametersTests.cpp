#include "sema/generics/TypeParameters.hpp"

#include <exception>
#include <iostream>
#include <optional>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "sema/body/WorkerContext.hpp"

namespace Agni {
namespace {
using testing::Require;

void TestRestoration() {
  Program program;
  std::vector<GenericParam> serial;
  std::vector<GenericParam> worker_params;
  std::vector<GenericParam> inner;
  Function plain;
  {
    const TypeParameters outer(program, serial);
    ClearThreadBail();
    {
      const TypeParameters inherited(program, plain);
      Require(ActiveTypeParameters(program) == &serial,
              "nongeneric function erased the outer scope");
      const TypeParameters nested(program, inner);
      Require(ActiveTypeParameters(program) == &inner,
              "serial inner scope missing");
      SetThreadBail(ThreadBailKind::Stop);
    }
    const bool stopped = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(stopped && ActiveTypeParameters(program) == &serial,
            "bail leaked a serial scope");
    BodyCheckContext worker;
    worker.type_parameters = &worker_params;
    {
      const ScopedWorkerContext current(worker);
      ClearThreadBail();
      {
        const TypeParameters nested(program, inner);
        Require(ActiveTypeParameters(program) == &inner &&
                    program.m_TypeParameters == &serial,
                "worker scope touched serial state");
        DeferNonInstanceTask();
      }
      const bool deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
      ClearThreadBail();
      Require(deferred && ActiveTypeParameters(program) == &worker_params,
              "deferral leaked worker parameters");
    }
    Require(ActiveTypeParameters(program) == &serial,
            "worker exit lost serial parameters");
  }
  Require(!program.m_TypeParameters, "outer scope not restored");
}

void TestNestedSlot() {
  Program program;
  std::vector<GenericParam> outer, inner, child;
  BodyCheckContext parent;
  BodyCheckContext nested;
  parent.type_parameters = &outer;
  nested.type_parameters = &child;
  const ScopedWorkerContext worker(parent);
  std::optional<TypeParameters> scope;
  scope.emplace(program, inner);
  Require(ActiveTypeParameters(program) == &inner, "wrong parent slot");
  {
    const ScopedWorkerContext next(nested);
    scope.reset();
    Require(ActiveTypeParameters(program) == &child &&
                parent.type_parameters == &outer,
            "destructor restored the currently active worker instead of the "
            "captured slot");
  }
  Require(ActiveTypeParameters(program) == &outer,
          "parent retained an expired binding");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestRestoration();
    Agni::TestNestedSlot();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
