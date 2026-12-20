#ifndef AGNI_SRC_SEMA_BODY_WORKER_CONTEXT_H_
#define AGNI_SRC_SEMA_BODY_WORKER_CONTEXT_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/StringHash.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/BodyEffects.hpp"
#include "model/DeferredChecks.hpp"
#include "model/Program.hpp"
#include "model/TypeFacts.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "sema/body/instance_request.h"
#include "sema/types/nominal_layout.h"

namespace Agni {

struct BodyResult;
struct GenericParam;
struct Structure;
struct Enumeration;
struct Function;
struct Module;
struct Source;

// One draft owns its mutable caches, diagnostics destination and deferred
// requests. Canonical declarations remain with the program through the join.
struct BodyCheckContext {
  const Program* program = nullptr;
  Unit* unit = nullptr;
  Source* task_source = nullptr;
  BodyResult* result = nullptr;
  const Function* canonical_fn = nullptr;
  Function* draft_fn = nullptr;
  bool speculative = true;

  const Unit* checking_unit = nullptr;
  const std::vector<GenericParam>* type_parameters = nullptr;
  bool opaque_pointee = false;
  size_t type_nesting = 0;
  size_t alias_level = 0;
  size_t alias_targets_resolving = 0;
  int instance_nesting = 0;
  std::vector<std::string> unsettled_instances;
  std::vector<DeferredStorageCheck> deferred_storage;
  std::vector<DeferredCopyCheck> deferred_copy;
  std::vector<DeferredBoundCheck> deferred_bounds;

  size_t base_alias_result_positions = 0;
  size_t delta_alias_result_positions = 0;
  size_t delta_root_result_positions = 0;
  size_t delta_std_result_positions = 0;

  std::unordered_map<uint64_t, std::pair<TypeName, size_t>>
      local_result_position_memo;
  std::unordered_map<uint64_t, TypeFacts> local_type_facts;
  WorkerLayouts layout_cache;

  std::vector<const Structure*> touched_non_root_structs;
  std::vector<const Enumeration*> touched_non_root_enums;
  std::vector<const Module*> implicit_import_uses;
  bool has_const_for = false;
  bool reclaim_failed = false;
  bool snapshot_reclaim_failed = false;

  std::optional<DeferredInstanceRequest> miss_request;
  bool defer_non_instance = false;

  bool recording_plain = false;
  bool replaying_effects = false;
  bool capture_failed = false;
  bool trace_effects = false;
  std::string current_plain_fn;
  uint32_t effect_scope_depth = 0;
  uint64_t non_replayable_effects = 0;
  BodyEffects active_effects;
};

inline thread_local BodyCheckContext* active_body_ctx = nullptr;

inline WorkerLayouts* ActiveWorkerLayouts() {
  return active_body_ctx ? &active_body_ctx->layout_cache : nullptr;
}

inline const Unit* ActiveCheckingUnit(const Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->checking_unit
                         : program.m_CheckingUnit;
}

inline const std::vector<GenericParam>* ActiveTypeParameters(
    const Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->type_parameters
                         : program.m_TypeParameters;
}

// A scope guard pins this slot on entry. Its worker or program must outlive
// the guard, even if another worker becomes active before restoration.
inline const std::vector<GenericParam>*& ActiveTypeParameterSlot(
    Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->type_parameters
                         : program.m_TypeParameters;
}

inline void SetActiveTypeParameters(
    Program& program, const std::vector<GenericParam>* params) noexcept {
  ActiveTypeParameterSlot(program) = params;
}

inline bool& ActiveOpaquePointee(Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->opaque_pointee
                         : program.m_OpaquePointee;
}

inline size_t& ActiveTypeNesting(Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->type_nesting : program.m_TypeNesting;
}

inline size_t& ActiveAliasLevel(Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->alias_level : program.m_AliasLevel;
}

inline size_t& ActiveAliasTargetsResolving(Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->alias_targets_resolving
                         : program.m_AliasTargetsResolving;
}

inline int& ActiveInstanceNesting(Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->instance_nesting
                         : program.m_InstanceNesting;
}

inline std::vector<std::string>& ActiveUnsettledInstances(
    Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->unsettled_instances
                         : program.m_UnsettledInstances;
}

inline std::vector<DeferredStorageCheck>& ActiveDeferredStorage(
    Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->deferred_storage
                         : program.m_DeferredStorage;
}

inline std::vector<DeferredCopyCheck>& ActiveDeferredCopy(
    Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->deferred_copy
                         : program.m_DeferredCopy;
}

inline std::vector<DeferredBoundCheck>& ActiveDeferredBounds(
    Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->deferred_bounds
                         : program.m_DeferredBounds;
}

inline size_t ActiveAliasResultPositions(const Program& program) noexcept {
  if (!active_body_ctx) {
    return program.m_AliasResultPositions;
  }
  const size_t base = active_body_ctx->base_alias_result_positions;
  const size_t delta = active_body_ctx->delta_alias_result_positions;
  return delta > SIZE_MAX - base ? SIZE_MAX : base + delta;
}

inline void DeferNonInstanceTask() noexcept {
  if (active_body_ctx) {
    active_body_ctx->miss_request.reset();
    active_body_ctx->defer_non_instance = true;
  }
  RecordThreadDeferred();
}

inline void DeferInstanceTask(DeferredInstanceRequest req) noexcept {
  if (active_body_ctx) {
    active_body_ctx->miss_request = std::move(req);
    active_body_ctx->defer_non_instance = false;
  }
  RecordThreadDeferred();
}

inline Source* ActiveUnitSource(const Unit& u) noexcept {
  if (auto* ctx = active_body_ctx; ctx && ctx->speculative) {
    if (ctx->unit == &u && ctx->task_source) {
      return ctx->task_source;
    }
    DeferNonInstanceTask();
    return nullptr;
  }
  return u.m_Source;
}

// Install only for the lifetime of this task. Exceptions and deferred misses
// must restore the calling thread's previous context, including nested checks.
class ScopedWorkerContext {
 public:
  explicit ScopedWorkerContext(BodyCheckContext& current) noexcept
      : previous_(std::exchange(active_body_ctx, &current)) {}
  ScopedWorkerContext(const ScopedWorkerContext&) = delete;
  ScopedWorkerContext& operator=(const ScopedWorkerContext&) = delete;
  ~ScopedWorkerContext() { active_body_ctx = previous_; }

 private:
  BodyCheckContext* previous_;
};

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_WORKER_CONTEXT_H_
