#include "sema/incremental/stage_bodies.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "analysis/module_admission.h"
#include "analysis/recheck.h"
#include "diagnostics/stop.h"
#include "model/program.h"
#include "model/unit.h"
#include "sema/incremental/body_compatibility.h"
#include "source/source_file.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "syntax/selection.h"
#include "syntax/token.h"
#include "target.hpp"

namespace crux {

std::optional<StagedBodies> StageBodyChanges(
    const Program& program, const std::vector<DirtyUnitInput>& dirty_units) {
  if (dirty_units.empty() || program.units.size() < 2 || !program.structures ||
      !program.enumerations || !program.phases_complete ||
      !program.borrows_checked || program.partition_mutated_async ||
      program.instances_forgotten || program.reclaim_failed ||
      program.snapshot_reclaim_failed) {
    return std::nullopt;
  }

  StagedBodies edits;
  auto& parsed = edits.parsed;
  parsed.reserve(dirty_units.size());
  edits.parsed_pos.reserve(dirty_units.size());
  for (const auto& d : dirty_units) {
    if (d.unit_index == 0 || d.unit_index >= program.units.size() ||
        !edits.parsed_pos.emplace(d.unit_index, parsed.size()).second) {
      return std::nullopt;
    }
    const auto& old_unit = *program.units[d.unit_index];
    if (!old_unit.source || old_unit.shipped_std) {
      return std::nullopt;
    }
    StagedBody item;
    item.unit_index = d.unit_index;
    item.source = std::make_unique<Source>(
        Source{old_unit.source->path, d.source_text, {}});
    std::vector<Token> new_tokens;
    // Wave R6e: remove catch once syntax/source stop throwing
    try {
      item.source->validate();
      new_tokens = Lex(*item.source);
      item.module = Parse(*item.source, new_tokens);
      if (!item.source->diagnostics.empty()) {
        return std::nullopt;
      }
      Unit tmp_unit;
      tmp_unit.source = item.source.get();
      tmp_unit.shipped_std = old_unit.shipped_std;
      tmp_unit.package_id = old_unit.package_id;
      tmp_unit.module = std::move(item.module);
      if (!RefuseStdOnly(tmp_unit)) {
        return std::nullopt;
      }
      std::optional<BuildConfig> pkg_build;
      SelectTarget(*tmp_unit.source, tmp_unit.module,
                   program.build.for_package(old_unit.package_id, pkg_build),
                   item.inactive);
      if (!old_unit.package_id.empty()) {
        tmp_unit.module.name = old_unit.package_id + '.' + tmp_unit.module.name;
      }
      item.module = std::move(tmp_unit.module);
    } catch (const Stop&) {
      return std::nullopt;
    }
    if (!item.source->diagnostics.empty() ||
        !IsBodyOnlyCompatible(old_unit, *item.source, item.module, new_tokens,
                              item.replaceable_fns)) {
      return std::nullopt;
    }
    parsed.push_back(std::move(item));
  }

  // Check budgets & ensure no dirty unit owns a phase_bodies result_shape.
  size_t new_total_bytes = 0;
  for (size_t i = 0; i < program.units.size(); ++i) {
    if (!edits.parsed_pos.contains(i)) {
      new_total_bytes =
          new_total_bytes > SIZE_MAX - program.units[i]->source->text.size()
              ? SIZE_MAX
              : new_total_bytes + program.units[i]->source->text.size();
    }
  }
  for (const auto& p : parsed) {
    new_total_bytes = new_total_bytes > SIZE_MAX - p.source->text.size()
                          ? SIZE_MAX
                          : new_total_bytes + p.source->text.size();
    const auto& mod_name = program.units[p.unit_index]->module.name;
    for (const auto& shape : program.result_shapes) {
      if (!shape->post_check_only && shape->module_name == mod_name &&
          shape->import_phase == Program::phase_bodies) {
        return std::nullopt;
      }
    }
  }
  const size_t per_byte = Program::type_name_bytes_per_source_byte;
  const size_t new_type_name_budget = std::max(
      Program::minimum_type_name_budget, new_total_bytes > SIZE_MAX / per_byte
                                             ? SIZE_MAX
                                             : new_total_bytes * per_byte);
  const size_t new_alias_result_budget =
      std::max(Program::minimum_alias_result_budget, new_total_bytes);
  if (program.type_name_bytes_full > new_type_name_budget / 2 ||
      program.alias_result_positions == SIZE_MAX ||
      program.alias_result_positions > new_alias_result_budget) {
    return std::nullopt;
  }

  edits.type_name_budget = new_type_name_budget;
  edits.alias_result_budget = new_alias_result_budget;
  return edits;
}

}  // namespace crux
