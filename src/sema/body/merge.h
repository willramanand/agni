#ifndef AGNI_SRC_SEMA_BODY_MERGE_H_
#define AGNI_SRC_SEMA_BODY_MERGE_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "sema/body/instance_request.h"
#include "sema/body/result.h"

namespace crux {

struct Program;

struct BodyMergeStats {
    size_t tasks_merged = 0;
    size_t stopped_count = 0;
    size_t symbol_overflow_count = 0;
    size_t diagnostics_merged = 0;
    size_t warnings_merged = 0;
    size_t unique_instances_committed = 0;
    size_t duplicate_instances_deduped = 0;
    size_t closures_committed = 0;
    size_t async_polls_committed = 0;
    size_t effects_merged = 0;
    BodyTelemetry telemetry{};
};

BodyMergeStats merge_body_results(Program& program, std::vector<BodyResult>& results,
                   const std::function<void(const BodyResult&, const DeferredInstanceRequest&)>&
                       on_unique_instance = {},
                   const std::function<void(const BodyResult&)>& on_unit_effects = {});

}  // namespace crux

#endif  // AGNI_SRC_SEMA_BODY_MERGE_H_
