#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace Agni::Lsp
{

class Overlays;
struct ProjectContext;

auto OverlayKeys(const Overlays& overlays) -> std::vector<std::string>;
auto ProjectIdentity(const ProjectContext& context) -> std::string;
auto RecheckHold(const std::filesystem::path& path, bool probing) -> std::function<void()>;

} // namespace Agni::Lsp
