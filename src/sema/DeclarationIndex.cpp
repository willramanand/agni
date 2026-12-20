#include "sema/DeclarationIndex.hpp"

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
  units_by_name_.reserve(program.m_Units.size());
  module_to_unit_.reserve(program.m_Units.size());
  fn_ranges_.reserve(program.m_Units.size());
  for (auto& u : program.m_Units) {
    units_by_name_[u->m_Module.m_Name].push_back(u.get());
    if (u->m_ShippedStd) {
      if (u->m_Module.m_Name == k_FastMathModule) {
        fast_math_owner_ = &u->m_Module;
      }
      for (size_t i = 0; i < arch_modules.size(); ++i) {
        if (u->m_Module.m_Name == arch_modules[i].path) {
          arch_owners_[i] = &u->m_Module;
        }
      }
    }
    module_to_unit_.emplace(&u->m_Module, u.get());
    if (!u->m_Module.m_Functions.empty()) {
      fn_ranges_.push_back(
          {u->m_Module.m_Functions.data(),
           u->m_Module.m_Functions.data() + u->m_Module.m_Functions.size(), u.get()});
    }
  }
  std::sort(fn_ranges_.begin(), fn_ranges_.end(),
            [](const FnRange& a, const FnRange& b) {
              return std::less<const Function*>{}(a.begin, b.begin);
            });
}
void DeclarationIndex::BuildBodyIndexes(const Program& program) {
  mod_fns_.clear();
  mod_fns_.reserve(program.m_Units.size());
  for (auto& u : program.m_Units) {
    ModuleFnIndex idx;
    const size_t n =
        u->m_Module.m_Functions.size() + u->m_Module.m_SynthesizedMethods.size();
    idx.by_name.reserve(n);
    auto add_fn = [&](Function& f) {
      idx.by_name[f.m_Name].push_back(&f);
      if (f.m_ConformanceStatement) {
        const auto dot = f.m_Name.rfind('.');
        const std::string_view bare =
            dot == std::string::npos ? std::string_view(f.m_Name)
                                     : std::string_view(f.m_Name).substr(dot + 1);
        auto it = idx.impl_by_method.find(bare);
        if (it == idx.impl_by_method.end()) {
          it = idx.impl_by_method
                   .emplace(std::string(bare), std::vector<Function*>{})
                   .first;
        }
        it->second.push_back(&f);
      }
    };
    for (auto& f : u->m_Module.m_Functions) {
      add_fn(f);
    }
    for (auto& fp : u->m_Module.m_SynthesizedMethods) {
      if (fp) {
        add_fn(*fp);
      }
    }
    mod_fns_.emplace(&u->m_Module, std::move(idx));
  }
  conformance_target_method_.clear();
  conformance_target_method_.reserve(program.m_ConformanceMethods.size());
  for (const auto& [key, _] : program.m_ConformanceMethods) {
    const auto& [interface, target, arguments, requirement] = key;
    conformance_target_method_.emplace(target, requirement);
  }
  body_indexes_ready_ = true;
}
bool DeclarationIndex::IsDeclaredFunction(const Module& m,
                                          const Function* f) noexcept {
  if (m.m_Functions.empty()) {
    return false;
  }
  constexpr std::less<const Function*> kPtrLess{};
  return !kPtrLess(f, m.m_Functions.data()) &&
         kPtrLess(f, m.m_Functions.data() + m.m_Functions.size());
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
