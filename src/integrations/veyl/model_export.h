#pragma once
#include "crux.hpp"

namespace crux::veyl {
struct Selection {
  std::string module, generated;
  std::vector<std::string> enums;
  std::vector<std::pair<std::string, std::vector<std::string>>> records;
};

Selection read_selection(Source& entry, const std::filesystem::path& file);

// Keep imports available for a complete cycle diagnostic even on a clean build
// where the generated module has no file yet. Never check a partial world.
Program load_models(Source& entry, Module module,
                    const std::filesystem::path& root, const BuildConfig& build,
                    const Selection& selection);

// All validation and rendering complete before the driver publishes any files.
std::map<std::string, std::string> render(const Program& program,
                                          const Selection& selection);
}  // namespace crux::veyl
