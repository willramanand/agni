#include "sema/NameLookup.hpp"

#include <array>
#include <charconv>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni
{

// RF2.d.2 rest (F-031): a call through an imported type alias
// (`FeatureSet.empty()` with only `import sub::FeatureSet;`) reaches the alias
// target's members though the caller imports neither the target nor its module.
// The checker spells the target through this prefix: a control byte + the unit
// index, which no source text can write, so no name becomes visible.
constexpr char k_HiddenUnitMarker = '\x01';
auto HiddenUnitPrefix(size_t index) -> std::string
{
    std::array<char, 21> buffer{};
    buffer[0] = k_HiddenUnitMarker;
    const auto [k_End, k_Ec] = std::to_chars(buffer.data() + 1, buffer.data() + buffer.size(), index);
    if (k_Ec != std::errc{})
    {
        return std::string(1, k_HiddenUnitMarker);
    }
    return std::string(buffer.data(), static_cast<size_t>(k_End - buffer.data()));
}
auto HiddenUnitIndex(const std::string& prefix) -> std::optional<size_t>
{
    if (prefix.size() < 2 || prefix.size() > 20 || prefix[0] != k_HiddenUnitMarker)
    {
        return std::nullopt;
    }
    size_t index = 0;
    for (size_t i = 1; i < prefix.size(); ++i)
    {
        if (prefix[i] < '0' || prefix[i] > '9')
        {
            return std::nullopt;
        }
        index = index * 10 + static_cast<size_t>(prefix[i] - '0');
    }
    return index;
}

auto ExactUnit(const Program& program, const Unit& unit, const std::string& prefix) -> const Unit*
{
    std::string_view logical = unit.m_Module.m_Name;
    if (!unit.m_PackageId.empty())
    {
        const size_t k_PrefixLen = unit.m_PackageId.size() + 1;
        logical = k_PrefixLen < logical.size() ? logical.substr(k_PrefixLen) : std::string_view{};
    }
    if (prefix == logical)
    {
        return &unit;
    }
    if (const auto k_Index = HiddenUnitIndex(prefix))
    {
        return *k_Index < program.m_Units.size() ? program.m_Units[*k_Index].get() : nullptr;
    }
    if (const auto k_Found = unit.m_Imports.find(prefix); k_Found != unit.m_Imports.end())
    {
        return program.m_Units[k_Found->second].get();
    }
    if (const auto k_Found = unit.m_ImportPaths.find(prefix); k_Found != unit.m_ImportPaths.end())
    {
        return program.m_Units[k_Found->second].get();
    }
    return nullptr;
}

} // namespace Agni
