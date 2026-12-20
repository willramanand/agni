#include "sema/name_lookup.h"

#include <cstddef>
#include <optional>
#include <string>

#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni {

// RF2.d.2 rest (F-031): a call through an imported type alias
// (`FeatureSet.empty()` with only `import sub::FeatureSet;`) reaches the alias
// target's members though the caller imports neither the target nor its module.
// The checker spells the target through this prefix: a control byte + the unit
// index, which no source text can write, so no name becomes visible.
constexpr char kHiddenUnitMarker = '\x01';
std::string HiddenUnitPrefix(size_t index) {
  return std::string(1, kHiddenUnitMarker) + std::to_string(index);
}
std::optional<size_t> HiddenUnitIndex(const std::string& prefix) {
  if (prefix.size() < 2 || prefix.size() > 20 ||
      prefix[0] != kHiddenUnitMarker) {
    return std::nullopt;
  }
  size_t index = 0;
  for (size_t i = 1; i < prefix.size(); ++i) {
    if (prefix[i] < '0' || prefix[i] > '9') {
      return std::nullopt;
    }
    index = index * 10 + static_cast<size_t>(prefix[i] - '0');
  }
  return index;
}

const Unit* exact_unit(const Program& program, const Unit& unit,
                       const std::string& prefix) {
  auto logical = unit.module.name;
  if (!unit.package_id.empty()) {
    logical.erase(0, unit.package_id.size() + 1);
  }
  if (prefix == logical) {
    return &unit;
  }
  if (const auto index = HiddenUnitIndex(prefix)) {
    return *index < program.units.size() ? program.units[*index].get()
                                         : nullptr;
  }
  if (auto found = unit.imports.find(prefix); found != unit.imports.end()) {
    return program.units[found->second].get();
  }
  if (auto found = unit.import_paths.find(prefix);
      found != unit.import_paths.end()) {
    return program.units[found->second].get();
  }
  return nullptr;
}

}  // namespace Agni
