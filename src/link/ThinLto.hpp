#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Agni
{

// Linker arguments enabling ThinLTO caching and parallel backend codegen in
// `cache_dir` at optimization level `opt_level` using `jobs` worker threads (0
// = hardware concurrency).
auto ThinLtoLinkArguments(std::string_view os, const std::filesystem::path& cacheDir, int optLevel, std::size_t jobs)
    -> std::vector<std::string>;

} // namespace Agni
