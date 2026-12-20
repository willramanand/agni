#ifndef AGNI_SRC_SEMA_GENERICS_TYPE_PARAMETERS_H_
#define AGNI_SRC_SEMA_GENERICS_TYPE_PARAMETERS_H_

#include <vector>

#include "model/function.h"
#include "sema/body/worker_context.h"

namespace crux {

struct Program;
struct GenericParam;

// R4c c3 (D115): while a generic fn's signature or body resolves, its type
// parameter names resolve to their opaque types (resolve_type_shape). Restores
// the outer scope on exit / Stop.
class TypeParameters {
  Program& program_;
  const std::vector<GenericParam>* outer_;

 public:
  TypeParameters(Program& owner, const Function& f)
      : program_(owner), outer_(ActiveTypeParameters(owner)) {
    if (!f.generics.empty()) {
      SetActiveTypeParameters(program_, &f.generics);
    }
  }
  TypeParameters(Program& owner, const std::vector<GenericParam>& generics)
      : program_(owner), outer_(ActiveTypeParameters(owner)) {
    SetActiveTypeParameters(program_, &generics);
  }
  TypeParameters(const TypeParameters&) = delete;
  TypeParameters& operator=(const TypeParameters&) = delete;
  ~TypeParameters() { SetActiveTypeParameters(program_, outer_); }
};

}  // namespace crux

#endif  // AGNI_SRC_SEMA_GENERICS_TYPE_PARAMETERS_H_
