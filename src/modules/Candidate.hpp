#pragma once

#include <filesystem>
#include <string>

namespace Agni
{

struct ModuleCandidate
{
    std::filesystem::path m_Path;
    std::string m_Package; // package whose module root resolves the file's own imports
    bool m_IsStd = false;  // true only for `std` / `std.*` guesses under `std_root()`
};

} // namespace Agni
