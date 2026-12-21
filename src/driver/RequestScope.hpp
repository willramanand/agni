#pragma once

#include <expected>
#include <filesystem>
#include <iosfwd>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "platform/Environment.hpp"

namespace Agni
{

// The canonical key is case-insensitive on Windows. Retain the actual
// spelling so restoration also preserves the original environment block.
using ForwardedEnvironment = std::unordered_map<std::string, std::pair<std::string, std::string>>;

// Used only under the daemon request lock. Construct before making any
// process-wide change. Each operation leaves its rollback state in the scope
// even when a later operation throws. Captured buffers must outlive the scope.
class RequestScope
{
public:
    // The server checks this flag under the same lock before admitting
    // another invocation. Failed restoration leaves the worker unusable.
    explicit RequestScope(bool& reusable) : m_Reusable(reusable)
    {
    }
    RequestScope(const RequestScope&) = delete;
    auto operator=(const RequestScope&) -> RequestScope& = delete;
    ~RequestScope();

    void Capture(std::ostringstream& output, std::ostringstream& errors);
    auto EnterDirectory(const std::filesystem::path& directory) -> std::error_code;
    [[nodiscard]]
    auto ApplyEnvironment(const ForwardedEnvironment& baseline, const ForwardedEnvironment& request)
        -> std::expected<void, std::string>;
    void DiscardOutput();

private:
    bool& m_Reusable;
    std::streambuf* m_SavedOutput = nullptr;
    std::streambuf* m_SavedErrors = nullptr;
    std::ostringstream* m_Output = nullptr;
    std::ostringstream* m_Errors = nullptr;
    std::filesystem::path m_Directory;
    std::vector<ProcessVariable> m_Restore;
};

} // namespace Agni
