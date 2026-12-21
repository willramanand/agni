#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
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

struct DelegatedForwarderHit
{
    const Unit* m_Unit = nullptr;
    const Function* m_Method = nullptr;
    std::string m_OwnerType;
    std::string m_FieldName;
    std::string m_InterfaceName;
    Span m_ConformanceSpan = {};
    std::optional<Location> m_TargetImpl;
};

auto HasSynthesizedSelfParam(const Function& function) -> bool;

auto FormatReceiverViewNote(const Function& function) -> std::string;

auto FormatRequirementSignature(const Function& requirement, std::string_view sourceText = {}) -> std::string;

auto IsInterfaceRequirement(const Program& program, const Unit& unit, const Function& function) -> bool;

auto FindDelegatedForwarder(const Program& program, const SymbolReference& found)
    -> std::optional<DelegatedForwarderHit>;

auto InterfaceNamed(const Program& program, const Unit& unit, const std::string& path)
    -> std::pair<const Interface*, const Unit*>;

auto AssociatedInterface(const Program& program, const Unit& unit, const AssociatedDefinition& definition)
    -> const Interface*;

auto SatisfiedRequirements(const Program& program, const Unit& unit, const Function& function)
    -> std::vector<std::string>;

auto FindConformanceSite(const Analysis& analysis, size_t offset) -> std::optional<ConformanceSite>;

auto InterfaceImplMethods(const std::optional<Program>& program, const SymbolReference& found) -> std::vector<Location>;

} // namespace Agni::Lsp
