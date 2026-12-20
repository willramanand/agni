#pragma once

#include <algorithm>
#include <string>
#include <vector>

namespace Agni
{

namespace LinkInternal
{
inline void SortUniqueStrings(std::vector<std::string>& v)
{
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
}
} // namespace LinkInternal

} // namespace Agni
