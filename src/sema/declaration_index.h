#ifndef AGNI_SRC_SEMA_DECLARATION_INDEX_H_
#define AGNI_SRC_SEMA_DECLARATION_INDEX_H_

#include <array>
#include <cstddef>
#include <functional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "arch_intrinsics.hpp"
#include "base/StringHash.hpp"

namespace Agni {
struct Function;
struct Module;
struct Program;
struct Unit;

// A check borrows declarations from the program. Unit order, function vectors
// and conformance keys must stay stable for the lifetime of the corresponding
// tables. The checker can still resolve types and bodies through the pointers
// in a span, but cannot replace the entries or reorder the lookup results.
class DeclarationIndex {
 public:
  DeclarationIndex(const DeclarationIndex&) = delete;
  DeclarationIndex& operator=(const DeclarationIndex&) = delete;

  std::span<Unit* const> UnitsNamed(std::string_view name) const;
  Unit* UnitFor(const Module& module) const;
  // Synthesized methods have no slot in the source function vector.
  const Unit* UnitFor(const Function* function) const;
  static bool IsDeclaredFunction(const Module& module,
                                 const Function* function) noexcept;
  const Module* ArchOwner(size_t slot) const { return arch_owners_[slot]; }
  const Module* FastMathOwner() const { return fast_math_owner_; }

  // Filled after conformance registration. Lookup order is declarations
  // followed by synthesized methods, in source and synthesis order
  // respectively.
  bool BodiesReady() const { return body_indexes_ready_; }
  std::span<Function* const> FunctionsNamed(const Module* module,
                                            std::string_view name) const;
  std::span<Function* const> ImplementationsNamed(const Module* module,
                                                  std::string_view name) const;
  bool HasConformanceMethod(std::string_view target,
                            std::string_view method) const;

 private:
  friend struct CheckIndex;
  explicit DeclarationIndex(const Program& program);
  void BuildBodyIndexes(const Program& program);

  struct PairSvHash {
    size_t operator()(
        const std::pair<std::string_view, std::string_view>& p) const noexcept {
      return std::hash<std::string_view>{}(p.first) ^
             (std::hash<std::string_view>{}(p.second) * 0x9e3779b97f4a7c15ULL);
    }
  };
  // NOLINTNEXTLINE(bugprone-exception-escape): std::unordered_map move
  // allocates on MSVC
  struct ModuleFnIndex {
    StringUnorderedMap<std::vector<Function*>> by_name;
    StringUnorderedMap<std::vector<Function*>> impl_by_method;
  };
  struct FnRange {
    const Function* begin;
    const Function* end;
    const Unit* unit;
  };
  StringUnorderedMap<std::vector<Unit*>> units_by_name_;
  std::array<const Module*, arch_modules.size()> arch_owners_{};
  const Module* fast_math_owner_ = nullptr;
  std::unordered_map<const Module*, Unit*> module_to_unit_;
  std::vector<FnRange> fn_ranges_;
  std::unordered_map<const Module*, ModuleFnIndex> mod_fns_;
  std::unordered_set<std::pair<std::string_view, std::string_view>, PairSvHash>
      conformance_target_method_;
  bool body_indexes_ready_ = false;
};
}  // namespace Agni
#endif  // AGNI_SRC_SEMA_DECLARATION_INDEX_H_
