#pragma once
#include "project.hpp"

namespace crux::project {
struct VeylBuild {
    fs::path runtime, bundle, cache;
    bool cached = false;
};
VeylBuild prepare_veyl(Graph& graph, bool release, const std::string& target);
void deploy_veyl(const VeylBuild& build, const fs::path& binary);
} // namespace crux::project
