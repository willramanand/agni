#ifndef AGNI_SRC_SEMA_INCREMENTAL_STAGE_BODIES_H_
#define AGNI_SRC_SEMA_INCREMENTAL_STAGE_BODIES_H_

#include <cstddef>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

#include "model/Module.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

struct Program;
struct DirtyUnitInput;

struct StagedBody {
  size_t unit_index = 0;
  std::unique_ptr<Source> source;
  Module module;
  std::vector<Span> inactive;
  std::vector<size_t> replaceable_fns;
};

struct StagedBodies {
  // Keep input order so each edit is paired with its original read metadata.
  std::vector<StagedBody> parsed;
  std::unordered_map<size_t, size_t> parsed_pos;
  size_t type_name_budget = 0;
  size_t alias_result_budget = 0;
};

// A failed preflight leaves all checked state intact. No edit can be
// installed until all affected units and the combined budgets are valid.
std::optional<StagedBodies> StageBodyChanges(
    const Program& program, const std::vector<DirtyUnitInput>& dirty_units);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_INCREMENTAL_STAGE_BODIES_H_
