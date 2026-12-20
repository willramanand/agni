#ifndef AGNI_SRC_INTEGRATIONS_VEYL_MANIFEST_H_
#define AGNI_SRC_INTEGRATIONS_VEYL_MANIFEST_H_

#include <filesystem>
#include <string>
#include <string_view>

namespace Agni::project {
// The project graph does not inspect these immutable, per-package values.
struct ProjectInputs {
  enum class Assets { kProfile, kEmbed, kExternal };
  std::filesystem::path project, models;
  std::string module = "ui";
  Assets assets = Assets::kProfile;
};
inline constexpr std::string_view kGeneratedTree = ".agni/veyl/";
}  // namespace Agni::project

#endif  // AGNI_SRC_INTEGRATIONS_VEYL_MANIFEST_H_
