#include "driver/FileExport.hpp"

#include <expected>

namespace Agni
{
auto FileExport::Validate(bool standaloneCheck) const -> std::expected<bool, const char*>
{
    if (m_Selector.empty() && m_Output.empty())
    {
        return false;
    }
    if (!standaloneCheck || m_Selector.empty() || m_Output.empty())
    {
        return std::unexpected(m_Exporter.m_Usage);
    }
    return true;
}
} // namespace Agni
