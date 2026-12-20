#include "sema/body/references.h"

#include <cstddef>
#include <optional>
#include <string>
#include <utility>

#include "analysis/ResolutionIndex.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

const Unit* FindUnitByModule(const Program& program,
                             const std::string& module_name) {
  for (const auto& candidate : program.units) {
    if (candidate->module.name == module_name) {
      return candidate.get();
    }
  }
  return nullptr;
}

std::optional<size_t> IndexLink(Program& program, const Source& s, Span use,
                                SymbolReference target) {
  if (!program.resolutions || use.m_End <= use.m_Start) {
    return std::nullopt;
  }
  target.file = s.m_Path;
  target.span = use;
  program.resolutions->references.push_back(std::move(target));
  return program.resolutions->references.size() - 1;
}

}  // namespace Agni
