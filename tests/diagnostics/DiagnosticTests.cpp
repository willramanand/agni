#include "diagnostics/Diagnostic.hpp"

#include <string>
#include <type_traits>
#include <vector>

#include "diagnostic_related.hpp"

static_assert(std::is_aggregate_v<Agni::Diagnostic>);

auto CheckDiagnosticRecords() -> bool
{
    const Agni::Location k_Site{"unit.agni", {2, 5}, {1, 3}, {1, 6}};
    Agni::Diagnostic error{"E0100", "unknown name", k_Site.m_Bytes, k_Site};
    if (error.m_Sequence != 0 || error.m_LintLevel != Agni::LintLevel::Warn ||
        error.EditRange(k_Site.m_Bytes).m_Start != 2)
    {
        return false;
    }
    error.m_FixRange = {1, 6};
    const auto k_Edit = error.EditRange(k_Site.m_Bytes);
    if (k_Edit.m_Start != 1 || k_Edit.m_End != 6)
    {
        return false;
    }

    // Legacy notes and structured origins can describe the same location.
    error.m_Related.emplace_back(k_Site, "here");
    error.m_Facts.emplace();
    error.m_Facts->m_Origin.push_back({"declaration", k_Site, "here"});
    error.m_Facts->m_Origin.push_back({"use", k_Site, "also here"});
    const auto k_Messages = [&](bool structured)
    {
        std::vector<std::string> result;
        Agni::for_each_related(error, structured,
                               [&](const auto&, const auto& text)
                               {
                                   result.push_back(text);
                               });
        return result;
    };
    return k_Messages(false) == std::vector<std::string>{"here"} &&
           k_Messages(true) == std::vector<std::string>{"here", "also here"};
}
