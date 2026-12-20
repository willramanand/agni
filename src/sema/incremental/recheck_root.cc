#include <algorithm>
#include <cctype>
#include <cstddef>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "analysis/Recheck.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni {

void forget_root_checking(Program& program) {
  if (program.units.empty() || !program.structures || !program.enumerations) {
    return;
  }
  const auto& name = program.units[0]->module.name;
  std::vector<std::string> dropped;
  std::set<const Enumeration*> kept;
  // R4c c5: an instance the root made may name root templates or root argument
  // types. When any instance is the root's (or names the root module), drop
  // them all and let the recheck fall back to a full check. Otherwise every
  // instance is one the other units made (their templates and arguments; a full
  // check makes them alike): they stay, so a root importing a module with
  // generic code (std::memory's Uninit<T>) keeps its rechecks. A root lookup of
  // a kept parametric one forces the full check (make_instance: its parameter
  // leaves are another unit's).
  const std::string prefix = name + ".";
  const auto names_root = [&](std::string_view text) {
    for (size_t at = text.find(prefix); at != std::string_view::npos;
         at = text.find(prefix, at + 1)) {
      const char before = at ? text[at - 1] : ' ';
      if (!(std::isalnum(static_cast<unsigned char>(before)) || before == '_' ||
            before == '.')) {
        return true;
      }
    }
    return false;
  };
  // R4d d3: the root's closure environments are remade when their literal
  // checks again; the other units keep theirs (their checked ASTs still name
  // them).
  std::erase_if(program.closure_environments, [&](const auto& env) {
    if (env->module_name != name) {
      return false;
    }
    program.structures->erase(env->type.name.str());
    return true;
  });
  // Phase 4A: selectively drop ONLY root-only instances (`!non_root_used`)
  // without discarding non-root instances or forcing a full recheck! Any
  // instance used by a non-root unit that does not name the root stays alive;
  // only the (DAG-impossible) case where a non-root unit used an instance
  // naming the root falls back to dropping all instances
  // (`instances_forgotten`).
  const auto poisoned_shared = [&](const auto& instance) {
    return instance->non_root_used && names_root(instance->type.name.str());
  };
  if (std::any_of(program.structure_instances.begin(),
                  program.structure_instances.end(), poisoned_shared) ||
      std::any_of(program.enumeration_instances.begin(),
                  program.enumeration_instances.end(), poisoned_shared) ||
      std::any_of(program.tuple_structures.begin(),
                  program.tuple_structures.end(), poisoned_shared)) {
    program.instances_forgotten = true;
    for (const auto& instance : program.structure_instances) {
      dropped.push_back(instance->type.name.str());
      program.structures->erase(instance->type.name.str());
    }
    for (const auto& instance : program.enumeration_instances) {
      dropped.push_back(instance->type.name.str());
      program.enumerations->erase(instance->type.name.str());
    }
    for (const auto& tuple : program.tuple_structures) {
      dropped.push_back(tuple->type.name.str());
      program.structures->erase(tuple->type.name.str());
    }
    program.structure_instances.clear();
    program.enumeration_instances.clear();
    program.tuple_structures.clear();
  } else {
    auto drop_root_only = [&](auto& vec, auto& map) {
      std::erase_if(vec, [&](const auto& instance) {
        if (!instance->non_root_used) {
          dropped.push_back(instance->type.name.str());
          map->erase(instance->type.name.str());
          return true;
        }
        // Kept because a non-root unit depends on it (and it does not name
        // root).
        instance->root_made = false;
        return false;
      });
    };
    drop_root_only(program.structure_instances, program.structures);
    drop_root_only(program.enumeration_instances, program.enumerations);
    drop_root_only(program.tuple_structures, program.structures);
  }
  // Remove root const_functions entries before units[0]->module is replaced.
  if (!program.const_functions.empty()) {
    const auto& root_fns = program.units[0]->module.functions;
    std::unordered_set<const Function*> root_fn_ptrs;
    root_fn_ptrs.reserve(root_fns.size());
    for (const auto& fn : root_fns) {
      root_fn_ptrs.insert(&fn);
    }
    std::erase_if(program.const_functions, [&](const auto& entry) {
      return root_fn_ptrs.contains(entry.second);
    });
  }
  // The kept instances' names stay spent; the recheck's new ones add to them.
  program.instance_name_bytes = 0;
  for (const auto& instance : program.structure_instances) {
    program.instance_name_bytes += instance->type.name.str().size();
  }
  for (const auto& instance : program.enumeration_instances) {
    program.instance_name_bytes += instance->type.name.str().size();
  }
  for (const auto& tuple : program.tuple_structures) {
    program.instance_name_bytes += tuple->type.name.str().size();
  }
  program.checking_unit = nullptr;
  // The root's impls registered methods on other units' structs and
  // conformances naming them (or its own interfaces): the new root registers
  // its impls again.
  const Module* root_module = &program.units[0]->module;
  for (const auto& [_, structure] : *program.structures) {
    if (structure->interface_methods) {
      std::erase_if(*structure->interface_methods, [&](const auto& entry) {
        return entry.second.second == root_module;
      });
    }
  }
  for (const auto& key : program.root_conformances) {
    program.conformances.erase(key);
    program.conformance_conditions.erase(key);
  }
  program.root_conformances.clear();
  for (const auto& key : program.root_associated_types) {
    program.associated_types.erase(key);
  }
  program.root_associated_types.clear();
  for (const auto& key : program.root_associated_consts) {
    program.associated_consts.erase(key);
  }
  program.root_associated_consts.clear();
  // Clear transient check queues so zero stale Unit*/TypeAlias*/instance
  // entries survive.
  program.instance_bound_checks.clear();
  program.alias_bound_checks.clear();
  program.deferred_storage.clear();
  program.deferred_copy.clear();
  program.deferred_bounds.clear();
  program.unsettled_instances.clear();
  program.instance_nesting = 0;
  program.template_fields = 0;
  program.type_parameters = nullptr;
  std::erase_if(
      program.result_shapes, [&](const std::unique_ptr<Enumeration>& shape) {
        shape->root_seen = false;
        const bool mentions_root = names_root(shape->name);
        const bool from_post_check = shape->post_check_only;
        if (shape->module_name != name && !mentions_root && !from_post_check) {
          return false;
        }
        if (shape->module_name == name && !mentions_root && !from_post_check &&
            shape->import_phase != Program::phase_never) {
          shape->reclaim =
              true;  // D242: the new root must create it again, alike
          kept.insert(shape.get());
          return false;
        }
        dropped.push_back(shape->name);
        program.enumerations->erase(shape->name);
        return true;
      });
  std::erase_if(*program.structures, [&](const auto& entry) {
    if (entry.second->module_name != name) {
      return false;
    }
    dropped.push_back(entry.first);
    return true;
  });
  std::erase_if(*program.enumerations, [&](const auto& entry) {
    if (entry.second->module_name != name || kept.contains(entry.second)) {
      return false;
    }
    dropped.push_back(entry.first);
    return true;
  });
  // IS1 A2 (debt :555): entries naming a root interface (its address dies with
  // the old root), a root target, any dropped root-only instance or post-check
  // result shape, or made by the root's conformances go too, whoever added
  // them.
  std::unordered_set<std::string> dropped_set(dropped.begin(), dropped.end());
  std::set<const Interface*> root_interfaces;
  for (const auto& interface : root_module->interfaces) {
    root_interfaces.insert(&interface);
  }
  const auto stale_target = [&](const Interface* interface,
                                const std::string& target) {
    const auto dot = target.rfind('.');
    return root_interfaces.contains(interface) ||
           (dot != std::string::npos &&
            std::string_view(target).substr(0, dot) == name) ||
           names_root(target) || dropped_set.contains(target);
  };
  std::erase_if(program.conformances, [&](const auto& key) {
    return stale_target(key.first, key.second);
  });
  std::erase_if(program.conformance_conditions, [&](const auto& entry) {
    return stale_target(entry.first.first, entry.first.second);
  });
  std::erase_if(program.associated_types, [&](const auto& entry) {
    return stale_target(entry.first.first, entry.first.second);
  });
  std::erase_if(program.associated_consts, [&](const auto& entry) {
    return stale_target(entry.first.first, entry.first.second);
  });
  std::erase_if(program.conformance_methods, [&](const auto& entry) {
    const auto& [interface, target, arguments, method] = entry.first;
    return stale_target(interface, target) ||
           entry.second.second == root_module;
  });
  // IS1 A3: statement / list homes the root declared (or naming root parts /
  // dropped instances).
  std::erase_if(program.conformance_homes, [&](const auto& entry) {
    const auto& [interface, target, arguments] = entry.first;
    return stale_target(interface, target) || entry.second == root_module;
  });
  for (const auto& key : dropped) {
    if (program.nominal_layouts) {
      program.nominal_layouts->erase(key);
    }
    if (program.nominal_depths) {
      program.nominal_depths->erase(key);
    }
  }
  program.nominal_contains_array.reset();
  program.result_position_memo.reset();
  program.type_facts.reset();
  program.deep_interface_hashes.reset();
  program.interface_surfaces.reset();
  program.alias_result_positions -=
      std::min(program.alias_result_positions, program.root_result_positions);
  program.root_result_positions = 0;
  program.traits_final = false;
  program.phases_complete = false;
  program.checking_phase = Program::phase_other;
  program.type_nesting = 0;
  program.alias_level = 0;
  program.alias_targets_resolving = 0;
  program.navigating = false;
}

}  // namespace Agni
