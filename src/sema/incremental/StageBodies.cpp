#include "sema/incremental/StageBodies.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "analysis/ModuleAdmission.hpp"
#include "analysis/Recheck.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/incremental/BodyCompatibility.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "syntax/Token.hpp"
#include "target.hpp"

namespace Agni {

std::optional<StagedBodies> StageBodyChanges(
    const Program& program, const std::vector<DirtyUnitInput>& dirty_units) {
  if (dirty_units.empty() || program.m_Units.size() < 2 || !program.m_Structures ||
      !program.m_Enumerations || !program.m_PhasesComplete ||
      !program.m_BorrowsChecked || program.m_PartitionMutatedAsync ||
      program.m_InstancesForgotten || program.m_ReclaimFailed ||
      program.m_SnapshotReclaimFailed) {
    return std::nullopt;
  }

  StagedBodies edits;
  auto& parsed = edits.parsed;
  parsed.reserve(dirty_units.size());
  edits.parsed_pos.reserve(dirty_units.size());
  for (const auto& d : dirty_units) {
    if (d.m_UnitIndex == 0 || d.m_UnitIndex >= program.m_Units.size() ||
        !edits.parsed_pos.emplace(d.m_UnitIndex, parsed.size()).second) {
      return std::nullopt;
    }
    const auto& old_unit = *program.m_Units[d.m_UnitIndex];
    if (!old_unit.m_Source || old_unit.m_ShippedStd) {
      return std::nullopt;
    }
    StagedBody item;
    item.unit_index = d.m_UnitIndex;
    item.source = std::make_unique<Source>(
        Source{old_unit.m_Source->m_Path, d.m_SourceText, {}});
    std::vector<Token> new_tokens;
    if (!item.source->TryValidate() || !TryLex(*item.source, new_tokens) ||
        !TryParse(*item.source, new_tokens, item.module) ||
        !item.source->m_Diagnostics.empty()) {
      return std::nullopt;
    }
    Unit tmp_unit;
    tmp_unit.m_Source = item.source.get();
    tmp_unit.m_ShippedStd = old_unit.m_ShippedStd;
    tmp_unit.m_PackageId = old_unit.m_PackageId;
    tmp_unit.m_Module = std::move(item.module);
    if (!RefuseStdOnly(tmp_unit)) {
      return std::nullopt;
    }
    std::optional<BuildConfig> pkg_build;
    if (!TrySelectTarget(
            *tmp_unit.m_Source, tmp_unit.m_Module,
            program.m_Build.for_package(old_unit.m_PackageId, pkg_build),
            item.inactive)) {
      return std::nullopt;
    }
    if (!old_unit.m_PackageId.empty()) {
      tmp_unit.m_Module.m_Name = old_unit.m_PackageId + '.' + tmp_unit.m_Module.m_Name;
    }
    item.module = std::move(tmp_unit.m_Module);
    if (!item.source->m_Diagnostics.empty() ||
        !IsBodyOnlyCompatible(old_unit, *item.source, item.module, new_tokens,
                              item.replaceable_fns)) {
      return std::nullopt;
    }
    parsed.push_back(std::move(item));
  }

  // Check budgets & ensure no dirty unit owns a phase_bodies result_shape.
  size_t new_total_bytes = 0;
  for (size_t i = 0; i < program.m_Units.size(); ++i) {
    if (!edits.parsed_pos.contains(i)) {
      new_total_bytes =
          new_total_bytes > SIZE_MAX - program.m_Units[i]->m_Source->m_Text.size()
              ? SIZE_MAX
              : new_total_bytes + program.m_Units[i]->m_Source->m_Text.size();
    }
  }
  for (const auto& p : parsed) {
    new_total_bytes = new_total_bytes > SIZE_MAX - p.source->m_Text.size()
                          ? SIZE_MAX
                          : new_total_bytes + p.source->m_Text.size();
    const auto& mod_name = program.m_Units[p.unit_index]->m_Module.m_Name;
    for (const auto& shape : program.m_ResultShapes) {
      if (!shape->m_PostCheckOnly && shape->m_ModuleName == mod_name &&
          shape->m_ImportPhase == Program::k_PhaseBodies) {
        return std::nullopt;
      }
    }
  }
  const size_t per_byte = Program::k_TypeNameBytesPerSourceByte;
  const size_t new_type_name_budget = std::max(
      Program::k_MinimumTypeNameBudget, new_total_bytes > SIZE_MAX / per_byte
                                             ? SIZE_MAX
                                             : new_total_bytes * per_byte);
  const size_t new_alias_result_budget =
      std::max(Program::k_MinimumAliasResultBudget, new_total_bytes);
  if (program.m_TypeNameBytesFull > new_type_name_budget / 2 ||
      program.m_AliasResultPositions == SIZE_MAX ||
      program.m_AliasResultPositions > new_alias_result_budget) {
    return std::nullopt;
  }

  edits.type_name_budget = new_type_name_budget;
  edits.alias_result_budget = new_alias_result_budget;
  return edits;
}

}  // namespace Agni
