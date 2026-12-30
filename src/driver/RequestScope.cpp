#include "driver/RequestScope.hpp"

#include <expected>
#include <filesystem>
#include <ios>
#include <iostream>
#include <sstream>
#include <string>
#include <system_error>

#include "platform/Environment.hpp"

namespace Agni
{
namespace
{
void RestoreStream(std::ostream& stream, std::streambuf* original) noexcept
{
    // Clear stream exception flags so flushing or detaching a disconnected
    // stream never throws during rollback.
    stream.exceptions(std::ios_base::goodbit);
    stream.flush();
    stream.rdbuf(original);
}
} // namespace

void RequestScope::Capture(std::ostringstream& output, std::ostringstream& errors)
{
    m_Output = &output;
    m_Errors = &errors;
    m_SavedOutput = std::cout.rdbuf(output.rdbuf());
    m_SavedErrors = std::cerr.rdbuf(errors.rdbuf());
}

auto RequestScope::EnterDirectory(const std::filesystem::path& directory) -> std::error_code
{
    std::error_code error;
    if (directory.empty())
    {
        return error;
    }
    m_Directory = std::filesystem::current_path(error);
    if (!error)
    {
        std::filesystem::current_path(directory, error);
    }
    return error;
}

auto RequestScope::ApplyEnvironment(const ForwardedEnvironment& baseline, const ForwardedEnvironment& request)
    -> std::expected<void, std::string>
{
    // Complete every allocation for the undo log before mutating the process.
    // Windows conversion is done here too, never during stack unwinding.
    m_Restore.reserve(baseline.size() + request.size());
    for (const auto& [k_Key, k_Variable] : baseline)
    {
        m_Restore.emplace_back(k_Variable.first, k_Variable.second);
    }
    for (const auto& [k_Key, k_Variable] : request)
    {
        if (!baseline.contains(k_Key))
        {
            m_Restore.emplace_back(k_Variable.first);
        }
    }
    for (const auto& [k_Key, k_Variable] : baseline)
    {
        if (!request.contains(k_Key) && !ProcessVariable(k_Variable.first).Apply())
        {
            return std::unexpected("cannot clear forwarded process variable");
        }
    }
    for (const auto& [k_Key, k_Variable] : request)
    {
        if (!ProcessVariable(k_Variable.first, k_Variable.second).Apply())
        {
            return std::unexpected("cannot set forwarded process variable");
        }
    }
    return {};
}

void RequestScope::DiscardOutput()
{
    std::cout.clear();
    std::cerr.clear();
    std::cout.flush();
    std::cerr.flush();
    m_Output->str("");
    m_Output->clear();
    m_Errors->str("");
    m_Errors->clear();
}

RequestScope::~RequestScope()
{
    if (m_Errors)
    {
        RestoreStream(std::cerr, m_SavedErrors);
    }
    if (m_Output)
    {
        RestoreStream(std::cout, m_SavedOutput);
    }
    for (const auto& variable : m_Restore)
    {
        if (!variable.Apply())
        {
            m_Reusable = false;
        }
    }
    if (!m_Directory.empty())
    {
        std::error_code error;
        std::filesystem::current_path(m_Directory, error);
        if (error)
        {
            m_Reusable = false;
        }
    }
}

} // namespace Agni
