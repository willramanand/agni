#ifndef AGNI_SRC_SEMA_GENERICS_TYPE_PARAMETERS_H_
#define AGNI_SRC_SEMA_GENERICS_TYPE_PARAMETERS_H_

#include <vector>

#include "model/Function.hpp"
#include "sema/body/worker_context.h"

namespace Agni {

struct Program;
struct GenericParam;

// R4c c3 (D115): while a generic fn's signature or body resolves, its type
// parameter names resolve to their opaque types (resolve_type_shape). Restores
// the outer scope on exit / Stop.
class TypeParameters {
  const std::vector<GenericParam>*& slot_;
  const std::vector<GenericParam>* outer_;

 public:
  TypeParameters(Program& owner, const Function& f)
      : slot_(ActiveTypeParameterSlot(owner)), outer_(slot_) {
    if (!f.m_Generics.empty()) {
      slot_ = &f.m_Generics;
    }
  }
  TypeParameters(Program& owner, const std::vector<GenericParam>& generics)
      : slot_(ActiveTypeParameterSlot(owner)), outer_(slot_) {
    slot_ = &generics;
  }
  TypeParameters(const TypeParameters&) = delete;
  TypeParameters& operator=(const TypeParameters&) = delete;
  ~TypeParameters() { slot_ = outer_; }
};

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_GENERICS_TYPE_PARAMETERS_H_
