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
    // Match ProjectOptions::Parse: stop at `--` for passthrough commands (`run`, `fuzz`)
    // and honor the last effective format flag.
    const std::string_view k_Cmd = Command();
    const bool k_PassthroughCmd = k_Cmd == "run" || k_Cmd == "fuzz";
    bool json = false;
    for (std::size_t i = 2; i < m_Arguments.size(); ++i)
    {
        const std::string_view k_Arg = m_Arguments[i];
        if (k_PassthroughCmd && k_Arg == "--")
        {
            break;
        }
        if (k_Arg == "--json")
        {
            json = true;
        }
        else if (k_Arg == "--format" && i + 1 < m_Arguments.size())
        {
            const std::string_view k_Val = m_Arguments[++i];
            if (k_Val == "json")
            {
                json = true;
            }
            else if (k_Val == "human")
            {
                json = false;
            }
        }
    }
    return json;
}
} // namespace Agni::Cli
