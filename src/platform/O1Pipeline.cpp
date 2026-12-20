#include "platform/O1Pipeline.hpp"

#include <algorithm>
#include <string>
#include <string_view>

#include "platform/Environment.hpp"

namespace Agni
{

auto O1PipelineOverride() -> std::string
{
    const auto k_Raw = TryEnvironmentValue("AGNI_INTERNAL_O1_PIPELINE");
    return k_Raw && *k_Raw ? **k_Raw : std::string();
}

auto O1PipelineValid(std::string_view recipe) -> bool
{
    return recipe.size() <= 1024 && std::all_of(recipe.begin(), recipe.end(),
                                                [](char c)
                                                {
                                                    return c > ' ' && c < 0x7f;
                                                });
}

} // namespace Agni
