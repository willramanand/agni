#ifndef AGNI_SRC_SEMA_BODY_WORKER_OUTCOME_H_
#define AGNI_SRC_SEMA_BODY_WORKER_OUTCOME_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "model/BodyChecks.hpp"
#include "model/BodyEffects.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"
#include "sema/body/instance_request.h"
#include "source/Span.hpp"

namespace Agni {

struct Unit;
struct Program;
struct Source;
struct Module;
struct Structure;
struct Enumeration;
struct InstanceCall;
struct GenericParam;

struct ConcreteGenericCall {
  const Function* fn = nullptr;
  std::vector<Type> args;
  Unit* unit = nullptr;
  Span call_span;
};
struct VoidCallback {
  size_t slot;
  Span use;
  const GenericParam* bound;
};
struct VoidCall {
  std::shared_ptr<const InstanceCall> call;
  Span use;
  std::vector<VoidCallback> callbacks;
  const Source* declaration;

  const VoidCallback* CallbackFor(size_t slot) const {
    const VoidCallback* match = nullptr;
    for (const auto& callback : callbacks) {
      if (callback.slot == slot) {
        if (match) {
          return nullptr;  // Several callbacks share this result slot.
        }
        match = &callback;
      }
    }
    return match;
  }
};

// Each task owns a draft and the side effects to adopt if it commits.
// Declaration pointers refer to the canonical program across worker joins.
struct WorkerOutcome {
  bool skipped = false;
  bool deferred = false;
  bool defer_non_instance = false;
  bool checked = false;
  bool stopped = false;
  bool plain = false;
  bool capture_failed = false;
  uint64_t non_replayable_effects = 0;
  BodyEffects active_effects;
  std::optional<DeferredInstanceRequest> miss_request;
  std::unique_ptr<Function> draft;
  std::vector<ProgramConstForReq> const_for_reqs;
  std::vector<ProgramStaticAssertReq> static_assert_reqs;
  std::vector<ConcreteGenericCall> concrete_calls;
  std::vector<ProgramGenericCallEdge> generic_edges;
  std::vector<VoidCall> void_calls_out;
  std::vector<std::pair<const Function*, std::string>> self_hits;
  std::vector<const Structure*> touched_non_root_structs;
  std::vector<const Enumeration*> touched_non_root_enums;
  std::vector<const Module*> implicit_import_uses;
  size_t delta_alias_result_positions = 0;
  size_t delta_root_result_positions = 0;
  size_t delta_std_result_positions = 0;
  bool has_const_for = false;
  bool reclaim_failed = false;
  bool snapshot_reclaim_failed = false;
  size_t diag_count = 0;
  size_t warn_count = 0;
};

// Clone the body onto the heap even when a unit arena is active. Commit
// transfers only checked fields and moves local IDs into the serial range.
std::unique_ptr<Function> CloneFunctionForBody(const Function& f);
void CommitFunctionDraft(Function& orig, Function& draft, int32_t old_base,
                         int32_t next_local_symbol, int& next_id);
void ApplyWorkerState(Program& program, Unit& unit, const WorkerOutcome& out);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_WORKER_OUTCOME_H_
