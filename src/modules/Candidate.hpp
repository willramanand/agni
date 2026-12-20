#pragma once

#include <filesystem>
#include <string>

namespace Agni {

struct ModuleCandidate {
  std::filesystem::path path;
  std::string
      package;  // package whose module root resolves the file's own imports
  bool is_std =
      false;  // true only for `std` / `std.*` guesses under `std_root()`
};

}  // namespace Agni
