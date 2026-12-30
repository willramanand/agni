#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

#include "model/Module.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct DirtyUnitInput;

struct StagedBody
{
    size_t m_UnitIndex = 0;
    std::unique_ptr<Source> m_Source;
    Module m_Module;
    std::vector<Span> m_Inactive;
    std::vector<size_t> m_ReplaceableFns;
};

struct StagedBodies
{
    // Keep input order so each edit is paired with its original read metadata.
    std::vector<StagedBody> m_Parsed;
    std::unordered_map<size_t, size_t> m_ParsedPos;
    size_t m_TypeNameBudget = 0;
    size_t m_AliasResultBudget = 0;
};

// A failed preflight leaves all checked state intact. No edit can be
// installed until all affected units and the combined budgets are valid.
auto StageBodyChanges(const Program& program, const std::vector<DirtyUnitInput>& dirtyUnits)
    -> std::optional<StagedBodies>;

} // namespace Agni
