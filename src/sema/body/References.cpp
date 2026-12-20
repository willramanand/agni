#include "sema/body/References.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <utility>

#include "analysis/ResolutionIndex.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

auto FindUnitByModule(const Program& program, const std::string& moduleName) -> const Unit*
{
    for (const auto& candidate : program.m_Units)
    {
        if (candidate->m_Module.m_Name == moduleName)
        {
            return candidate.get();
        }
    }
    return nullptr;
}

auto IndexLink(const Program& program, const Source& s, Span use, SymbolReference target) -> std::optional<size_t>
{
    if (!program.m_Resolutions || use.m_End <= use.m_Start)
    {
        return std::nullopt;
    }
    target.m_File = s.m_Path;
    target.m_Span = use;
    program.m_Resolutions->m_References.push_back(std::move(target));
    return program.m_Resolutions->m_References.size() - 1;
}

} // namespace Agni
