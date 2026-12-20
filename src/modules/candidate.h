#ifndef AGNI_SRC_MODULES_CANDIDATE_H_
#define AGNI_SRC_MODULES_CANDIDATE_H_

#include <filesystem>
#include <string>

namespace crux {

struct ModuleCandidate {
  std::filesystem::path path;
  std::string
      package;  // package whose module root resolves the file's own imports
  bool is_std =
      false;  // true only for `std` / `std.*` guesses under `std_root()`
};

}  // namespace crux

#endif  // AGNI_SRC_MODULES_CANDIDATE_H_
