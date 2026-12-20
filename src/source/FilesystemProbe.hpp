#pragma once

#include <filesystem>
#include <string>

#include "source/InputProbe.hpp"

namespace Agni
{

// Preserve the host's UTF-8 spelling, including path separators.
auto ProbePathBytes(const std::filesystem::path& path) -> std::string;
// Deterministic digest of immediate directory entries + type tags ("!empty"
// when empty, "!" on error).
auto DirectoryListingProbe(const std::filesystem::path& dir) -> std::string;
// The probe's result now (same encoding as InputProbe::result); never throws on
// the filesystem.
auto EvaluateProbe(const InputProbe& probe) -> std::string;

} // namespace Agni
