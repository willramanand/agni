#include "sema/Context.hpp"

#include <mutex>
#include <string>

#include "diagnostic_render.hpp"
#include "model/Program.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
CheckIndex::CheckIndex(Program& program, Start start)
    : program_(program), outer_(program.m_CheckIndex), declarations_(program) {
  if (start == Start::kBodies) {
    PrepareBodies();
  }
  program_.m_CheckIndex = this;
}

CheckIndex::~CheckIndex() { program_.m_CheckIndex = outer_; }

void CheckIndex::PrepareBodies() { declarations_.BuildBodyIndexes(program_); }

std::string CheckIndex::EditHash(const Source& source) const {
  std::lock_guard guard(edit_lock_);
  const auto [entry, inserted] = edit_hashes_.try_emplace(&source);
  if (inserted) {
    entry->second = sha256_hex(source.m_Text);
  }
  return entry->second;
}
}  // namespace Agni
