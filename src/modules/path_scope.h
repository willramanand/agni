#ifndef AGNI_SRC_MODULES_PATH_SCOPE_H_
#define AGNI_SRC_MODULES_PATH_SCOPE_H_

#include <filesystem>

namespace Agni {

// Component comparison only. The caller chooses lexical or canonical paths.
inline bool WithinRoot(const std::filesystem::path& path,
                       const std::filesystem::path& allowed_root) {
  auto r = allowed_root.begin(), p = path.begin();
  for (; r != allowed_root.end(); ++r, ++p) {
    if (p == path.end() || *r != *p) {
      return false;
    }
  }
  return true;
}

}  // namespace Agni

#endif  // AGNI_SRC_MODULES_PATH_SCOPE_H_
