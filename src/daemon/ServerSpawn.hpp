#pragma once

#include <filesystem>

namespace Agni::DaemonInternal
{

auto DaemonNeutralWorkingDir(const std::filesystem::path& fallbackExe) -> std::filesystem::path;

} // namespace Agni::DaemonInternal
