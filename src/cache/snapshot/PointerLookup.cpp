#include "cache/snapshot/PointerLookup.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "cache/snapshot/References.hpp"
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
    const std::string& mname = u.m_Module.m_Name;
    if (is_owned) {
      p.std_modules.insert(mname);
    } else {
      p.external_modules.insert(mname);
    }
    p.unit_to_mod.emplace(&u, mname);
    p.mod_to_name.emplace(&u.m_Module, mname);
    for (size_t k = 0; k < u.m_Module.m_Interfaces.size(); ++k) {
      p.iface_to_ref.emplace(&u.m_Module.m_Interfaces[k],
                             SnapIfaceRef{mname, static_cast<uint32_t>(k)});
    }
    for (size_t k = 0; k < u.m_Module.m_Functions.size(); ++k) {
      p.fn_to_ref.emplace(&u.m_Module.m_Functions[k],
                          SnapFnRef{mname, 1, static_cast<uint32_t>(k)});
      if (const Function* poll = u.m_Module.m_Functions[k].m_AsyncPoll) {
        p.fn_to_ref.emplace(poll,
                            SnapFnRef{mname, 3, static_cast<uint32_t>(k)});
      }
    }
    for (size_t k = 0; k < u.m_Module.m_SynthesizedMethods.size(); ++k) {
      if (u.m_Module.m_SynthesizedMethods[k]) {
        p.fn_to_ref.emplace(u.m_Module.m_SynthesizedMethods[k].get(),
                            SnapFnRef{mname, 2, static_cast<uint32_t>(k)});
      }
    }
    auto index_nominal_name = [&](const std::string& nm) {
      p.nominal_to_mod.emplace(nm, mname);
      if (!u.m_ShippedStd) {
        const std::string disp = NormalizeDisplayDots(DisplayName(nm));
        if (disp != nm) {
          p.nominal_to_mod.try_emplace(disp, mname);
        }
      }
    };
    for (size_t k = 0; k < u.m_Module.m_Structures.size(); ++k) {
      p.struct_to_ref.emplace(
          &u.m_Module.m_Structures[k],
          SnapStructRef{mname, static_cast<uint32_t>(k), {}});
      index_nominal_name(u.m_Module.m_Structures[k].m_Type.m_Name.Str());
    }
    for (size_t k = 0; k < u.m_Module.m_Enumerations.size(); ++k) {
      p.enum_to_ref.emplace(&u.m_Module.m_Enumerations[k],
                            SnapEnumRef{mname, static_cast<uint32_t>(k)});
      index_nominal_name(u.m_Module.m_Enumerations[k].m_Type.m_Name.Str());
    }
    for (size_t k = 0; k < u.m_Module.m_Constants.size(); ++k) {
      p.const_to_ref.emplace(&u.m_Module.m_Constants[k],
                             SnapConstRef{mname, static_cast<uint32_t>(k)});
    }
  };

  for (size_t i = 0; i < program.m_Units.size(); ++i) {
    if (owned_indices.contains(i)) {
      index_unit(*program.m_Units[i], true);
    }
  }
  if (allow_external) {
    // Index imported upstream units reachable from `owned_indices` so
    // cross-package types, interfaces, and symbols resolve cleanly without
    // duplicating upstream units.
    std::vector<size_t> q(owned_indices.begin(), owned_indices.end());
    std::unordered_set<size_t> visited = owned_indices;
    for (size_t qi = 0; qi < q.size(); ++qi) {
      const auto& u = *program.m_Units[q[qi]];
      for (const auto& [_, dep_idx] : u.m_Imports) {
        if (dep_idx < program.m_Units.size() && visited.insert(dep_idx).second) {
          q.push_back(dep_idx);
        }
      }
      for (const auto& [_, sym] : u.m_ImportedSymbols) {
        if (sym.m_Unit < program.m_Units.size() &&
            visited.insert(sym.m_Unit).second) {
          q.push_back(sym.m_Unit);
        }
      }
    }
    for (const size_t idx : visited) {
      if (!owned_indices.contains(idx)) {
        index_unit(*program.m_Units[idx], false);
      }
    }
  }
  for (const auto& env : program.m_ClosureEnvironments) {
    const Function* owner =
        env ? (env->m_Closure ? env->m_Closure : env->m_AsyncFn) : nullptr;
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
  for (size_t i = 1; i < program.m_Units.size(); ++i) {
    if (program.m_Units[i]->m_ShippedStd) {
      std_indices.insert(i);
    }
  }
  return BuildFiltered(program, std_indices, false);
}

}  // namespace Agni::snapshot_internal
