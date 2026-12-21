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

namespace Agni::Lsp
{

struct ConformanceSite
{
    Span m_At;
    std::string m_Note;
    std::vector<Location> m_Targets;
    bool m_Requirement = false; // targets = the requirement, then every method meeting it
};

auto InterfaceNamed(const Program& program, const Unit& unit, const std::string& path)
    -> std::pair<const Interface*, const Unit*>;

auto AssociatedInterface(const Program& program, const Unit& unit, const AssociatedDefinition& definition)
    -> const Interface*;

auto SatisfiedRequirements(const Program& program, const Unit& unit, const Function& function)
    -> std::vector<std::string>;

auto FindConformanceSite(const Analysis& analysis, size_t offset) -> std::optional<ConformanceSite>;

auto InterfaceImplMethods(const std::optional<Program>& program, const SymbolReference& found) -> std::vector<Location>;

} // namespace Agni::Lsp

#endif // AGNI_SRC_LSP_NAVIGATION_CONFORMANCE_H_
