#include "platform/o1_pipeline.h"

#include <algorithm>
#include <string>
#include <string_view>

#include "platform/environment.h"

namespace crux {

std::string O1PipelineOverride() {
  const auto raw = TryEnvironmentValue("AGNI_INTERNAL_O1_PIPELINE");
  return raw && *raw ? **raw : std::string();
}

bool O1PipelineValid(std::string_view recipe) {
  return recipe.size() <= 1024 &&
         std::all_of(recipe.begin(), recipe.end(),
                     [](char c) { return c > ' ' && c < 0x7f; });
}

}  // namespace crux
