#ifndef AGNI_SRC_SEMA_BODY_WORKER_CONTEXT_H_
#define AGNI_SRC_SEMA_BODY_WORKER_CONTEXT_H_

#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/string_hash.h"
#include "model/body_effects.h"
#include "model/deferred_checks.h"
#include "model/program.h"
#include "model/type_facts.h"
#include "model/type_name.h"
#include "model/unit.h"
#include "sema/body/instance_request.h"
#include "sema/types/nominal_layout.h"

namespace crux {

struct BodyResult;
struct GenericParam;
struct Structure;
struct Enumeration;
struct Function;
struct Module;
struct Source;

struct DeferBodyTask final : std::exception {
  const char* what() const noexcept override {
    return "body task deferred to merge/serial pass";
  }
};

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
  StringUnorderedMap<bool> local_nominal_contains_array;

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
                         : program.checking_unit;
}

inline const std::vector<GenericParam>* ActiveTypeParameters(
    const Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->type_parameters
                         : program.type_parameters;
}

// A scope guard pins this slot on entry. Its worker or program must outlive
// the guard, even if another worker becomes active before restoration.
inline const std::vector<GenericParam>*& ActiveTypeParameterSlot(
    Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->type_parameters
                         : program.type_parameters;
}

inline void SetActiveTypeParameters(
    Program& program, const std::vector<GenericParam>* params) noexcept {
  ActiveTypeParameterSlot(program) = params;
}

inline bool& ActiveOpaquePointee(Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->opaque_pointee
                         : program.opaque_pointee;
}

inline size_t& ActiveTypeNesting(Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->type_nesting : program.type_nesting;
}

inline size_t& ActiveAliasLevel(Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->alias_level : program.alias_level;
}

inline size_t& ActiveAliasTargetsResolving(Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->alias_targets_resolving
                         : program.alias_targets_resolving;
}

inline int& ActiveInstanceNesting(Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->instance_nesting
                         : program.instance_nesting;
}

inline std::vector<std::string>& ActiveUnsettledInstances(
    Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->unsettled_instances
                         : program.unsettled_instances;
}

inline std::vector<DeferredStorageCheck>& ActiveDeferredStorage(
    Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->deferred_storage
                         : program.deferred_storage;
}

inline std::vector<DeferredCopyCheck>& ActiveDeferredCopy(
    Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->deferred_copy
                         : program.deferred_copy;
}

inline std::vector<DeferredBoundCheck>& ActiveDeferredBounds(
    Program& program) noexcept {
  return active_body_ctx ? active_body_ctx->deferred_bounds
                         : program.deferred_bounds;
}

inline size_t ActiveAliasResultPositions(const Program& program) noexcept {
  if (!active_body_ctx) {
    return program.alias_result_positions;
  }
  const size_t base = active_body_ctx->base_alias_result_positions;
  const size_t delta = active_body_ctx->delta_alias_result_positions;
  return delta > SIZE_MAX - base ? SIZE_MAX : base + delta;
}

[[noreturn]] inline void DeferNonInstanceTask() {
  if (active_body_ctx) {
    active_body_ctx->miss_request.reset();
    active_body_ctx->defer_non_instance = true;
  }
  throw DeferBodyTask{};
}

[[noreturn]] inline void DeferInstanceTask(DeferredInstanceRequest req) {
  if (active_body_ctx) {
    active_body_ctx->miss_request = std::move(req);
    active_body_ctx->defer_non_instance = false;
  }
  throw DeferBodyTask{};
}

inline Source& ActiveUnitSource(const Unit& u) {
  if (auto* ctx = active_body_ctx; ctx && ctx->speculative) {
    if (ctx->unit == &u && ctx->task_source) {
      return *ctx->task_source;
    }
    DeferNonInstanceTask();
  }
  return *u.source;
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

}  // namespace crux

#endif  // AGNI_SRC_SEMA_BODY_WORKER_CONTEXT_H_
