#ifndef AGNI_SRC_SEMA_PASSES_DEPRECATION_SCOPE_H_
#define AGNI_SRC_SEMA_PASSES_DEPRECATION_SCOPE_H_

namespace crux {

// Suppress duplicate warnings while substituting a declaration. The current
// owner is restored when nested signature resolution exits.
class DeprecatedSuppressGuard {
 public:
  static bool Suppressed() { return depth > 0; }
  explicit DeprecatedSuppressGuard(bool enable = true) noexcept
      : active_(enable) {
    if (active_) {
      ++depth;
    }
  }
  DeprecatedSuppressGuard(const DeprecatedSuppressGuard&) = delete;
  DeprecatedSuppressGuard& operator=(const DeprecatedSuppressGuard&) = delete;
  ~DeprecatedSuppressGuard() {
    if (active_) {
      --depth;
    }
  }

 private:
  inline static thread_local int depth = 0;
  bool active_;
};

class DeprecatedOwnerGuard {
 public:
  static const void* Owner() { return current; }
  explicit DeprecatedOwnerGuard(const void* owner) noexcept : prev_(current) {
    if (owner) {
      current = owner;
    }
  }
  DeprecatedOwnerGuard(const DeprecatedOwnerGuard&) = delete;
  DeprecatedOwnerGuard& operator=(const DeprecatedOwnerGuard&) = delete;
  ~DeprecatedOwnerGuard() { current = prev_; }

 private:
  inline static thread_local const void* current = nullptr;
  const void* prev_;
};

}  // namespace crux

#endif  // AGNI_SRC_SEMA_PASSES_DEPRECATION_SCOPE_H_
