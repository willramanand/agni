#pragma once

#include <filesystem>

namespace crux::daemon_internal {

std::filesystem::path daemon_neutral_working_dir(const std::filesystem::path& fallback_exe);

} // namespace crux::daemon_internal
