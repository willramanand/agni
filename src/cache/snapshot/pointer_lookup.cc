#include "cache/snapshot/pointer_lookup.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "cache/snapshot/references.h"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/PackageSpelling.hpp"

namespace Agni::snapshot_internal {

std::string NormalizeDisplayDots(std::string_view tv) {
  std::string out;
  out.reserve(tv.size());
  for (size_t i = 0; i < tv.size(); ++i) {
    if (tv[i] == ':' && i + 1 < tv.size() && tv[i + 1] == ':') {
      out.push_back('.');
      ++i;
    } else {
      out.push_back(tv[i]);
    }
  }
  return out;
}

PtrLookup PtrLookup::BuildFiltered(
    const Program& program, const std::unordered_set<size_t>& owned_indices,
    bool allow_external) {
  PtrLookup p;
  auto index_unit = [&](const Unit& u, bool is_owned) {
    const std::string& mname = u.module.name;
    if (is_owned) {
      p.std_modules.insert(mname);
    } else {
      p.external_modules.insert(mname);
    }
    p.unit_to_mod.emplace(&u, mname);
    p.mod_to_name.emplace(&u.module, mname);
    for (size_t k = 0; k < u.module.interfaces.size(); ++k) {
      p.iface_to_ref.emplace(&u.module.interfaces[k],
                             SnapIfaceRef{mname, static_cast<uint32_t>(k)});
    }
    for (size_t k = 0; k < u.module.functions.size(); ++k) {
      p.fn_to_ref.emplace(&u.module.functions[k],
                          SnapFnRef{mname, 1, static_cast<uint32_t>(k)});
      if (const Function* poll = u.module.functions[k].async_poll) {
        p.fn_to_ref.emplace(poll,
                            SnapFnRef{mname, 3, static_cast<uint32_t>(k)});
      }
    }
    for (size_t k = 0; k < u.module.synthesized_methods.size(); ++k) {
      if (u.module.synthesized_methods[k]) {
        p.fn_to_ref.emplace(u.module.synthesized_methods[k].get(),
                            SnapFnRef{mname, 2, static_cast<uint32_t>(k)});
      }
    }
    auto index_nominal_name = [&](const std::string& nm) {
      p.nominal_to_mod.emplace(nm, mname);
      if (!u.shipped_std) {
        const std::string disp = NormalizeDisplayDots(DisplayName(nm));
        if (disp != nm) {
          p.nominal_to_mod.try_emplace(disp, mname);
        }
      }
    };
    for (size_t k = 0; k < u.module.structures.size(); ++k) {
      p.struct_to_ref.emplace(
          &u.module.structures[k],
          SnapStructRef{mname, static_cast<uint32_t>(k), {}});
      index_nominal_name(u.module.structures[k].type.name.str());
    }
    for (size_t k = 0; k < u.module.enumerations.size(); ++k) {
      p.enum_to_ref.emplace(&u.module.enumerations[k],
                            SnapEnumRef{mname, static_cast<uint32_t>(k)});
      index_nominal_name(u.module.enumerations[k].type.name.str());
    }
    for (size_t k = 0; k < u.module.constants.size(); ++k) {
      p.const_to_ref.emplace(&u.module.constants[k],
                             SnapConstRef{mname, static_cast<uint32_t>(k)});
    }
  };

  for (size_t i = 0; i < program.units.size(); ++i) {
    if (owned_indices.contains(i)) {
      index_unit(*program.units[i], true);
    }
  }
  if (allow_external) {
    // Index imported upstream units reachable from `owned_indices` so
    // cross-package types, interfaces, and symbols resolve cleanly without
    // duplicating upstream units.
    std::vector<size_t> q(owned_indices.begin(), owned_indices.end());
    std::unordered_set<size_t> visited = owned_indices;
    for (size_t qi = 0; qi < q.size(); ++qi) {
      const auto& u = *program.units[q[qi]];
      for (const auto& [_, dep_idx] : u.imports) {
        if (dep_idx < program.units.size() && visited.insert(dep_idx).second) {
          q.push_back(dep_idx);
        }
      }
      for (const auto& [_, sym] : u.imported_symbols) {
        if (sym.unit < program.units.size() &&
            visited.insert(sym.unit).second) {
          q.push_back(sym.unit);
        }
      }
    }
    for (const size_t idx : visited) {
      if (!owned_indices.contains(idx)) {
        index_unit(*program.units[idx], false);
      }
    }
  }
  for (const auto& env : program.closure_environments) {
    const Function* owner =
        env ? (env->closure ? env->closure : env->async_fn) : nullptr;
    if (!owner) {
      continue;
    }
    if (const auto it = p.fn_to_ref.find(owner); it != p.fn_to_ref.end()) {
      p.closure_env_to_mod.emplace(env.get(), it->second.module_name);
    }
  }
  return p;
}

PtrLookup PtrLookup::Build(const Program& program) {
  std::unordered_set<size_t> std_indices;
  for (size_t i = 1; i < program.units.size(); ++i) {
    if (program.units[i]->shipped_std) {
      std_indices.insert(i);
    }
  }
  return BuildFiltered(program, std_indices, false);
}

}  // namespace Agni::snapshot_internal
