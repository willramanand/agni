#include "sema/generics/type_parameters.h"

#include <exception>
#include <iostream>
#include <optional>
#include <vector>

#include "checked_module.h"
#include "diagnostics/stop.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/program.h"
#include "sema/body/worker_context.h"

namespace crux {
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
    bool stopped = false;
    try {
      const TypeParameters inherited(program, plain);
      Require(ActiveTypeParameters(program) == &serial,
              "nongeneric function erased the outer scope");
      const TypeParameters nested(program, inner);
      Require(ActiveTypeParameters(program) == &inner,
              "serial inner scope missing");
      throw Stop{};
    } catch (const Stop&) {
      stopped = true;
    }
    Require(stopped && ActiveTypeParameters(program) == &serial,
            "exception leaked a serial scope");
    BodyCheckContext worker;
    worker.type_parameters = &worker_params;
    {
      const ScopedWorkerContext current(worker);
      bool deferred = false;
      try {
        const TypeParameters nested(program, inner);
        Require(ActiveTypeParameters(program) == &inner &&
                    program.type_parameters == &serial,
                "worker scope touched serial state");
        DeferNonInstanceTask();
      } catch (const DeferBodyTask&) {
        deferred = true;
      }
      Require(deferred && ActiveTypeParameters(program) == &worker_params,
              "deferral leaked worker parameters");
    }
    Require(ActiveTypeParameters(program) == &serial,
            "worker exit lost serial parameters");
  }
  Require(!program.type_parameters, "outer scope not restored");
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
}  // namespace crux
int main() {
  try {
    crux::TestRestoration();
    crux::TestNestedSlot();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
