#ifndef AGNI_SRC_LINK_SORT_UNIQUE_H_
#define AGNI_SRC_LINK_SORT_UNIQUE_H_

#include <algorithm>
#include <string>
#include <vector>

namespace crux {

namespace link_internal {
inline void SortUniqueStrings(std::vector<std::string>& v) {
  std::sort(v.begin(), v.end());
  v.erase(std::unique(v.begin(), v.end()), v.end());
}
}  // namespace link_internal

}  // namespace crux

#endif  // AGNI_SRC_LINK_SORT_UNIQUE_H_
