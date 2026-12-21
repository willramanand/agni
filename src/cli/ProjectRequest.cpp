#include "cli/ProjectRequest.hpp"

#include <cstddef>
#include <string_view>

namespace Agni::Cli
{
auto ProjectRequest::Command() const -> std::string_view
{
    return m_Arguments.size() > 1 ? m_Arguments[1] : "help";
}

auto ProjectRequest::WantsJson() const -> bool
{
    // Select a diagnostic format even if option parsing fails immediately.
    const bool k_Run = Command() == "run";
    for (std::size_t i = 2; i < m_Arguments.size(); ++i)
    {
        const std::string_view k_Arg = m_Arguments[i];
        if (k_Run && k_Arg == "--")
        {
            break;
        }
        if (k_Arg == "--json" ||
            (k_Arg == "--format" && i + 1 < m_Arguments.size() && std::string_view(m_Arguments[i + 1]) == "json"))
        {
            return true;
        }
    }
    return false;
}
} // namespace Agni::Cli
