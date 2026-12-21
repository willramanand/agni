#ifndef AGNI_SRC_LSP_NAVIGATION_CONFORMANCE_H_
#define AGNI_SRC_LSP_NAVIGATION_CONFORMANCE_H_

#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "lsp/Documents.hpp"
#include "model/Declarations.hpp"
#include "source/Span.hpp"

namespace Agni::lsp {

struct ConformanceSite {
  Span at;
  std::string note;
  std::vector<Location> targets;
  bool requirement =
      false;  // targets = the requirement, then every method meeting it
};

std::pair<const Interface*, const Unit*> InterfaceNamed(
    const Program& program, const Unit& unit, const std::string& path);

const Interface* AssociatedInterface(const Program& program, const Unit& unit,
                                     const AssociatedDefinition& definition);

std::vector<std::string> SatisfiedRequirements(const Program& program,
                                               const Unit& unit,
                                               const Function& function);

std::optional<ConformanceSite> FindConformanceSite(const Analysis& analysis,
                                                   size_t offset);

std::vector<Location> InterfaceImplMethods(
    const std::optional<Program>& program, const SymbolReference& found);

}  // namespace Agni::lsp

#endif  // AGNI_SRC_LSP_NAVIGATION_CONFORMANCE_H_
