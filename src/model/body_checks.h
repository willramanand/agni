#ifndef AGNI_SRC_MODEL_BODY_CHECKS_H_
#define AGNI_SRC_MODEL_BODY_CHECKS_H_

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "model/generic_param.h"
#include "model/type.h"
#include "source/Span.hpp"

namespace Agni {

struct Expr;
struct Function;
// Phase 4A / Phase 8A: non-root / hydrated stdlib units' deferred body checks
// (`const for`, generic call edges, deferred `static_assert`s), shared between
// `checker.cpp` and `std_snapshot`.
struct ProgramConstForReq {
  const Function* fn = nullptr;
  Type target;
  GenericParam bound;
  Span loop_span;
  std::string site_module;
  bool is_enum = false;
};
struct ProgramStaticAssertReq {
  const Function* fn = nullptr;
  const Expr* condition = nullptr;
  std::string message;
  std::string site_module;
  std::shared_ptr<Expr> owned_condition =
      {};  // populated when hydrated from `std.cxmod`
};
struct ProgramGenericCallEdge {
  const Function* caller = nullptr;
  const Function* callee = nullptr;
  std::vector<Type> args;
};
struct ProgramBodyChecks {
  std::vector<ProgramConstForReq> const_for_reqs;
  std::vector<ProgramGenericCallEdge> generic_edges;
  std::vector<ProgramStaticAssertReq> static_assert_reqs;
};

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_BODY_CHECKS_H_
