#ifndef AGNI_SRC_CACHE_SNAPSHOT_POINTER_LOOKUP_H_
#define AGNI_SRC_CACHE_SNAPSHOT_POINTER_LOOKUP_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "cache/snapshot/references.h"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni::snapshot_internal {

std::string NormalizeDisplayDots(std::string_view tv);

// NOLINTNEXTLINE(bugprone-exception-escape): unordered_set move allocates on
// MSVC
struct PtrLookup {
  std::unordered_set<std::string> std_modules;
  std::unordered_set<std::string> external_modules;
  std::unordered_map<const Unit*, std::string> unit_to_mod;
  std::unordered_map<const Module*, std::string> mod_to_name;
  std::unordered_map<const Interface*, SnapIfaceRef> iface_to_ref;
  std::unordered_map<const Function*, SnapFnRef> fn_to_ref;
  std::unordered_map<const Structure*, SnapStructRef> struct_to_ref;
  std::unordered_map<const Enumeration*, SnapEnumRef> enum_to_ref;
  std::unordered_map<const Constant*, SnapConstRef> const_to_ref;
  std::unordered_map<std::string, std::string> nominal_to_mod;
  // Closure env templates of owned closures -> the closure's module. They live
  // in `program.closure_environments` (no `module.structures` index), so a
  // generic closure's env instance names its `instance_of` by type name
  // (`SnapStructRef::env_name`).
  std::unordered_map<const Structure*, std::string> closure_env_to_mod;

  [[nodiscard]] bool KnowsModule(std::string_view mod) const {
    return std_modules.contains(std::string(mod)) ||
           external_modules.contains(std::string(mod));
  }

  static PtrLookup BuildFiltered(
      const Program& program, const std::unordered_set<size_t>& owned_indices,
      bool allow_external);

  static PtrLookup Build(const Program& program);
};

}  // namespace Agni::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_POINTER_LOOKUP_H_
