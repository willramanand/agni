#ifndef AGNI_SRC_SEMA_BODY_BINDING_SCOPES_H_
#define AGNI_SRC_SEMA_BODY_BINDING_SCOPES_H_

#include <cstddef>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/StringHash.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"

namespace Agni {

struct Constant;
struct Binding {
  Type type;
  int id;
  bool mut;
  WideConstant constant;
  std::optional<double> floating_constant = {};
  std::string link_name;
  bool poisoned = false;
  bool foreign = false;  // R6a.7 slice 4: an `extern C let / var` (link_name =
                         // the C symbol)
  const Constant* view =
      nullptr;  // RF1.c (D1029): a static view constant (uses = its literal)
  // PF1.c (P-007): a composite constant (array / struct literal); each use = a
  // copy of it.
  const Constant* composite = nullptr;
};

// Keep inactive maps empty for reuse. The first scope always belongs to the
// module, even when a lifted expression is being checked.
class BindingScopes {
  std::vector<StringUnorderedMap<Binding>> pool_{1};
  size_t active_ = 1;

 public:
  size_t Size() const noexcept { return active_; }
  StringUnorderedMap<Binding>& ModuleScope() noexcept { return pool_[0]; }
  const StringUnorderedMap<Binding>& ModuleScope() const noexcept {
    return pool_[0];
  }
  StringUnorderedMap<Binding>& Current() noexcept { return pool_[active_ - 1]; }
  const StringUnorderedMap<Binding>& Current() const noexcept {
    return pool_[active_ - 1];
  }
  StringUnorderedMap<Binding>& operator[](size_t i) noexcept {
    return pool_[i];
  }
  const StringUnorderedMap<Binding>& operator[](size_t i) const noexcept {
    return pool_[i];
  }
  void Push() {
    if (active_ == pool_.size()) {
      pool_.emplace_back();
    }
    ++active_;
  }
  void Pop() {
    --active_;
    if (!pool_[active_].empty()) {
      pool_[active_].clear();
    }
  }
  auto ReverseBegin() noexcept {
    return std::make_reverse_iterator(pool_.begin() +
                                      static_cast<std::ptrdiff_t>(active_));
  }
  auto ReverseEnd() noexcept { return pool_.rend(); }
  auto ReverseBegin() const noexcept {
    return std::make_reverse_iterator(pool_.cbegin() +
                                      static_cast<std::ptrdiff_t>(active_));
  }
  auto ReverseEnd() const noexcept { return pool_.crend(); }
  bool HasLocalRoot(std::string_view name) const {
    const auto root = name.substr(0, name.find('.'));
    for (auto scope = ReverseBegin(); scope != ReverseEnd(); ++scope) {
      if (!scope->empty() && scope->contains(root)) {
        return true;
      }
    }
    return false;
  }
};

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_BINDING_SCOPES_H_
