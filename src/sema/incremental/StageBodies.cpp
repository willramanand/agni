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

namespace Agni
{

auto StageBodyChanges(const Program& program, const std::vector<DirtyUnitInput>& dirtyUnits)
    -> std::optional<StagedBodies>
{
    if (dirtyUnits.empty() || program.m_Units.size() < 2 || !program.m_Structures || !program.m_Enumerations ||
        !program.m_PhasesComplete || !program.m_BorrowsChecked || program.m_PartitionMutatedAsync ||
        program.m_InstancesForgotten || program.m_ReclaimFailed || program.m_SnapshotReclaimFailed)
    {
        return std::nullopt;
    }

    StagedBodies edits;
    auto& parsed = edits.m_Parsed;
    parsed.reserve(dirtyUnits.size());
    edits.m_ParsedPos.reserve(dirtyUnits.size());
    for (const auto& d : dirtyUnits)
    {
        if (d.m_UnitIndex == 0 || d.m_UnitIndex >= program.m_Units.size() ||
            !edits.m_ParsedPos.emplace(d.m_UnitIndex, parsed.size()).second)
        {
            return std::nullopt;
        }
        const auto& oldUnit = *program.m_Units[d.m_UnitIndex];
        if (!oldUnit.m_Source || oldUnit.m_ShippedStd)
        {
            return std::nullopt;
        }
        StagedBody item;
        item.m_UnitIndex = d.m_UnitIndex;
        item.m_Source = std::make_unique<Source>(Source{oldUnit.m_Source->m_Path, d.m_SourceText, {}});
        std::vector<Token> newTokens;
        if (!item.m_Source->TryValidate() || !TryLex(*item.m_Source, newTokens) ||
            !TryParse(*item.m_Source, newTokens, item.m_Module) || !item.m_Source->m_Diagnostics.empty())
        {
            return std::nullopt;
        }
        Unit tmpUnit;
        tmpUnit.m_Source = item.m_Source.get();
        tmpUnit.m_ShippedStd = oldUnit.m_ShippedStd;
        tmpUnit.m_PackageId = oldUnit.m_PackageId;
        tmpUnit.m_Module = std::move(item.m_Module);
        if (!RefuseStdOnly(tmpUnit))
        {
            return std::nullopt;
        }
        std::optional<BuildConfig> pkgBuild;
        if (!TrySelectTarget(*tmpUnit.m_Source, tmpUnit.m_Module,
                             program.m_Build.for_package(oldUnit.m_PackageId, pkgBuild), item.m_Inactive))
        {
            return std::nullopt;
        }
        if (!oldUnit.m_PackageId.empty())
        {
            tmpUnit.m_Module.m_Name = oldUnit.m_PackageId + '.' + tmpUnit.m_Module.m_Name;
        }
        item.m_Module = std::move(tmpUnit.m_Module);
        if (!item.m_Source->m_Diagnostics.empty() ||
            !IsBodyOnlyCompatible(oldUnit, *item.m_Source, item.m_Module, newTokens, item.m_ReplaceableFns))
        {
            return std::nullopt;
        }
        parsed.push_back(std::move(item));
    }

    // Check budgets & ensure no dirty unit owns a phase_bodies result_shape.
    size_t newTotalBytes = 0;
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        if (!edits.m_ParsedPos.contains(i))
        {
            newTotalBytes = newTotalBytes > SIZE_MAX - program.m_Units[i]->m_Source->m_Text.size()
                                ? SIZE_MAX
                                : newTotalBytes + program.m_Units[i]->m_Source->m_Text.size();
        }
    }
    for (const auto& p : parsed)
    {
        newTotalBytes =
            newTotalBytes > SIZE_MAX - p.m_Source->m_Text.size() ? SIZE_MAX : newTotalBytes + p.m_Source->m_Text.size();
        const auto& modName = program.m_Units[p.m_UnitIndex]->m_Module.m_Name;
        for (const auto& shape : program.m_ResultShapes)
        {
            if (!shape->m_PostCheckOnly && shape->m_ModuleName == modName &&
                shape->m_ImportPhase == Program::k_PhaseBodies)
            {
                return std::nullopt;
            }
        }
    }
    const size_t k_PerByte = Program::k_TypeNameBytesPerSourceByte;
    const size_t k_NewTypeNameBudget = std::max(
        Program::k_MinimumTypeNameBudget, newTotalBytes > SIZE_MAX / k_PerByte ? SIZE_MAX : newTotalBytes * k_PerByte);
    const size_t k_NewAliasResultBudget = std::max(Program::k_MinimumAliasResultBudget, newTotalBytes);
    if (program.m_TypeNameBytesFull > k_NewTypeNameBudget / 2 || program.m_AliasResultPositions == SIZE_MAX ||
        program.m_AliasResultPositions > k_NewAliasResultBudget)
    {
        return std::nullopt;
    }

    edits.m_TypeNameBudget = k_NewTypeNameBudget;
    edits.m_AliasResultBudget = k_NewAliasResultBudget;
    return edits;
}

} // namespace Agni
