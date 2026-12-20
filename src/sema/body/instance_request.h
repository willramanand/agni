#ifndef AGNI_SRC_SEMA_BODY_INSTANCE_REQUEST_H_
#define AGNI_SRC_SEMA_BODY_INSTANCE_REQUEST_H_

#include <cstdint>
#include <string>
#include <vector>

#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni {

// A speculative miss carries value data to the deterministic serial pass.
struct DeferredInstanceRequest {
  enum class Kind : uint8_t {
    kStructureInstance = 0,
    kEnumerationInstance = 1,
    kTuple = 2,
    kResultShape = 3,
  };
  Kind kind{};
  std::string canonical_key;
  std::string template_name;
  std::vector<Type> args;
  Span use_span{};
};

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_INSTANCE_REQUEST_H_
