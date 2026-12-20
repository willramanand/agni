#ifndef AGNI_SRC_SEMA_CONTEXT_H_
#define AGNI_SRC_SEMA_CONTEXT_H_

#include <mutex>
#include <string>
#include <unordered_map>

#include "sema/declaration_index.h"

namespace crux {
struct Program;
struct Source;

// One stack owner per check, including nested and incremental checks. Only
// that owner can prepare the body tables. Readers see a const CheckIndex.
struct CheckIndex final {
  enum class Start { kDeclarations, kBodies };
  explicit CheckIndex(Program& program, Start start = Start::kDeclarations);
  ~CheckIndex();
  CheckIndex(const CheckIndex&) = delete;
  CheckIndex& operator=(const CheckIndex&) = delete;

  void PrepareBodies();
  const DeclarationIndex& Declarations() const { return declarations_; }
  const DeclarationIndex* BodyDeclarations() const {
    return declarations_.BodiesReady() ? &declarations_ : nullptr;
  }
  std::string EditHash(const Source& source) const;

 private:
  Program& program_;
  const CheckIndex* outer_;
  DeclarationIndex declarations_;

  // Only diagnostics use this memo. Source addresses can be reused on the
  // next editor check, so the hashes share the scope of the active check.
  mutable std::mutex edit_lock_;
  mutable std::unordered_map<const Source*, std::string> edit_hashes_;
};
}  // namespace crux
#endif  // AGNI_SRC_SEMA_CONTEXT_H_
