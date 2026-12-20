#pragma once

#include <algorithm>
#include <string>
#include <vector>

namespace Agni {

namespace link_internal {
inline void SortUniqueStrings(std::vector<std::string>& v) {
  std::sort(v.begin(), v.end());
  v.erase(std::unique(v.begin(), v.end()), v.end());
}
}  // namespace link_internal

}  // namespace Agni
