#pragma once

#include <string_view>

namespace Agni::Project
{
struct MenuResult
{
    const char* m_Command; // static argument for the normal driver, null to exit
                           // with status
    int m_Status;
};

// Call on the main thread before starting workers. Returns --help without
// painting if interactive input or output is unavailable. Always restores
// terminal state first.
auto TerminalMenu(std::string_view colorFlag = {}) -> MenuResult;
} // namespace Agni::Project
