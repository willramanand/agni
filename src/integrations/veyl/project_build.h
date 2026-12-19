#pragma once
#include "project.hpp"

namespace crux::project {
struct VeylBuild {
  fs::path runtime, bundle, cache;
  bool cached = false;
};
VeylBuild prepare_veyl(Graph& graph, bool release, const std::string& target);
// Read a published interface without building or running external tools.
fs::path attach_cached_veyl(Graph& graph);
// Check both destinations before the compiler can replace a working executable.
void preflight_veyl(const VeylBuild& build, const fs::path& binary,
                    const fs::path& copy_to);
void deploy_veyl(const VeylBuild& build, const fs::path& binary,
                 const fs::path& copy_to, std::vector<std::string>& copied);
}  // namespace crux::project
