#include "driver/RequestScope.hpp"

#include <expected>
#include <filesystem>
#include <ios>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "platform/Environment.hpp"

namespace Agni
{
namespace
{
auto IsValidEnvName(std::string_view name) -> bool
{
    return !name.empty() && name.find('=') == std::string_view::npos && name.find('\0') == std::string_view::npos;
}

auto IsValidEnvValue(std::string_view value) -> bool
{
    return value.find('\0') == std::string_view::npos;
}

struct EnvChange
{
    ProcessVariable m_Apply;
    ProcessVariable m_Restore;
    const char* m_Error;
};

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
    // Validate the whole change set and complete every allocation and Windows
    // conversion before mutating the process or recording undo entries.
    std::vector<EnvChange> changes;
    changes.reserve(baseline.size() + request.size());
    for (const auto& [k_Key, k_Variable] : baseline)
    {
        if (!IsValidEnvName(k_Variable.first) || !IsValidEnvValue(k_Variable.second))
        {
            return std::unexpected("invalid baseline process variable");
        }
        if (request.contains(k_Key))
        {
            continue;
        }
        auto clear = ProcessVariable::TryCreate(k_Variable.first);
        if (!clear)
        {
            return std::unexpected(clear.error());
        }
        auto restore = ProcessVariable::TryCreate(k_Variable.first, k_Variable.second);
        if (!restore)
        {
            return std::unexpected(restore.error());
        }
        changes.push_back({std::move(*clear), std::move(*restore), "cannot clear forwarded process variable"});
    }
    for (const auto& [k_Key, k_Variable] : request)
    {
        if (!IsValidEnvName(k_Variable.first) || !IsValidEnvValue(k_Variable.second))
        {
            return std::unexpected("invalid forwarded process variable");
        }
        auto apply = ProcessVariable::TryCreate(k_Variable.first, k_Variable.second);
        if (!apply)
        {
            return std::unexpected(apply.error());
        }
        const auto k_BaseIt = baseline.find(k_Key);
        auto restore = k_BaseIt != baseline.end()
                           ? ProcessVariable::TryCreate(k_BaseIt->second.first, k_BaseIt->second.second)
                           : ProcessVariable::TryCreate(k_Variable.first);
        if (!restore)
        {
            return std::unexpected(restore.error());
        }
        changes.push_back({std::move(*apply), std::move(*restore), "cannot set forwarded process variable"});
    }
    m_Restore.reserve(m_Restore.size() + changes.size());
    for (auto& change : changes)
    {
        if (!change.m_Apply.Apply())
        {
            return std::unexpected(change.m_Error);
        }
        m_Restore.push_back(std::move(change.m_Restore));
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
