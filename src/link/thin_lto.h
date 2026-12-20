#ifndef AGNI_SRC_LINK_THIN_LTO_H_
#define AGNI_SRC_LINK_THIN_LTO_H_

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace crux {

// Linker arguments enabling ThinLTO caching and parallel backend codegen in
// `cache_dir` at optimization level `opt_level` using `jobs` worker threads (0
// = hardware concurrency).
std::vector<std::string> ThinLtoLinkArguments(
    std::string_view os, const std::filesystem::path& cache_dir, int opt_level,
    std::size_t jobs);

}  // namespace crux

#endif  // AGNI_SRC_LINK_THIN_LTO_H_
