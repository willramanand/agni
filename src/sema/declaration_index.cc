#include "sema/declaration_index.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "arch_intrinsics.hpp"
#include "base/StringHash.hpp"
#include "language/BuiltinRoles.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni {

DeclarationIndex::DeclarationIndex(const Program& program) {
  units_by_name_.reserve(program.units.size());
  module_to_unit_.reserve(program.units.size());
  fn_ranges_.reserve(program.units.size());
  for (auto& u : program.units) {
    units_by_name_[u->module.name].push_back(u.get());
    if (u->shipped_std) {
      if (u->module.name == k_FastMathModule) {
        fast_math_owner_ = &u->module;
      }
      for (size_t i = 0; i < arch_modules.size(); ++i) {
        if (u->module.name == arch_modules[i].path) {
          arch_owners_[i] = &u->module;
        }
      }
    }
    module_to_unit_.emplace(&u->module, u.get());
    if (!u->module.functions.empty()) {
      fn_ranges_.push_back(
          {u->module.functions.data(),
           u->module.functions.data() + u->module.functions.size(), u.get()});
    }
  }
  std::sort(fn_ranges_.begin(), fn_ranges_.end(),
            [](const FnRange& a, const FnRange& b) {
              return std::less<const Function*>{}(a.begin, b.begin);
            });
}
void DeclarationIndex::BuildBodyIndexes(const Program& program) {
  mod_fns_.clear();
  mod_fns_.reserve(program.units.size());
  for (auto& u : program.units) {
    ModuleFnIndex idx;
    const size_t n =
        u->module.functions.size() + u->module.synthesized_methods.size();
    idx.by_name.reserve(n);
    auto add_fn = [&](Function& f) {
      idx.by_name[f.name].push_back(&f);
      if (f.conformance_statement) {
        const auto dot = f.name.rfind('.');
        const std::string_view bare =
            dot == std::string::npos ? std::string_view(f.name)
                                     : std::string_view(f.name).substr(dot + 1);
        auto it = idx.impl_by_method.find(bare);
        if (it == idx.impl_by_method.end()) {
          it = idx.impl_by_method
                   .emplace(std::string(bare), std::vector<Function*>{})
                   .first;
        }
        it->second.push_back(&f);
      }
    };
    for (auto& f : u->module.functions) {
      add_fn(f);
    }
    for (auto& fp : u->module.synthesized_methods) {
      if (fp) {
        add_fn(*fp);
      }
    }
    mod_fns_.emplace(&u->module, std::move(idx));
  }
  conformance_target_method_.clear();
  conformance_target_method_.reserve(program.conformance_methods.size());
  for (const auto& [key, _] : program.conformance_methods) {
    const auto& [interface, target, arguments, requirement] = key;
    conformance_target_method_.emplace(target, requirement);
  }
  body_indexes_ready_ = true;
}
bool DeclarationIndex::IsDeclaredFunction(const Module& m,
                                          const Function* f) noexcept {
  if (m.functions.empty()) {
    return false;
  }
  constexpr std::less<const Function*> kPtrLess{};
  return !kPtrLess(f, m.functions.data()) &&
         kPtrLess(f, m.functions.data() + m.functions.size());
}
const Unit* DeclarationIndex::UnitFor(const Function* f) const {
  constexpr std::less<const Function*> kPtrLess{};
  auto it =
      std::upper_bound(fn_ranges_.begin(), fn_ranges_.end(), f,
                       [](const Function* ptr, const FnRange& r) {
                         return std::less<const Function*>{}(ptr, r.begin);
                       });
  if (it != fn_ranges_.begin()) {
    --it;
    if (!kPtrLess(f, it->begin) && kPtrLess(f, it->end)) {
      return it->unit;
    }
  }
  return nullptr;
}

namespace {
template <class T>
std::span<T* const> Named(const StringUnorderedMap<std::vector<T*>>& table,
                          std::string_view name) {
  if (auto it = table.find(name); it != table.end()) {
    return it->second;
  }
  return {};
}
}  // namespace

std::span<Unit* const> DeclarationIndex::UnitsNamed(
    std::string_view name) const {
  return Named(units_by_name_, name);
}

Unit* DeclarationIndex::UnitFor(const Module& module) const {
  const auto it = module_to_unit_.find(&module);
  return it != module_to_unit_.end() ? it->second : nullptr;
}

std::span<Function* const> DeclarationIndex::FunctionsNamed(
    const Module* module, std::string_view name) const {
  if (auto it = mod_fns_.find(module); it != mod_fns_.end()) {
    return Named(it->second.by_name, name);
  }
  return {};
}

std::span<Function* const> DeclarationIndex::ImplementationsNamed(
    const Module* module, std::string_view name) const {
  if (auto it = mod_fns_.find(module); it != mod_fns_.end()) {
    return Named(it->second.impl_by_method, name);
  }
  return {};
}

bool DeclarationIndex::HasConformanceMethod(std::string_view target,
                                            std::string_view method) const {
  return conformance_target_method_.contains({target, method});
}

}  // namespace Agni
