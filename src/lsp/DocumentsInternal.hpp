#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace Agni::lsp {

class Overlays;
struct ProjectContext;

std::vector<std::string> OverlayKeys(const Overlays& overlays);
std::string ProjectIdentity(const ProjectContext& context);
std::function<void()> RecheckHold(const std::filesystem::path& path,
                                  bool probing);

}  // namespace Agni::lsp
