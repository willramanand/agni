#ifndef AGNI_SRC_SOURCE_FILESYSTEM_PROBE_H_
#define AGNI_SRC_SOURCE_FILESYSTEM_PROBE_H_

#include <filesystem>
#include <string>

#include "source/input_probe.h"

namespace crux {

// Preserve the host's UTF-8 spelling, including path separators.
std::string ProbePathBytes(const std::filesystem::path& path);
// Deterministic digest of immediate directory entries + type tags ("!empty"
// when empty, "!" on error).
std::string DirectoryListingProbe(const std::filesystem::path& dir);
// The probe's result now (same encoding as InputProbe::result); never throws on
// the filesystem.
std::string EvaluateProbe(const InputProbe& probe);

}  // namespace crux

#endif  // AGNI_SRC_SOURCE_FILESYSTEM_PROBE_H_
