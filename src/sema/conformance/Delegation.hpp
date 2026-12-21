#pragma once

#include <cstddef>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "model/Type.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct ConformanceDecl;
struct Field;
struct Function;
struct GenericParam;
struct Interface;
struct Program;
class RequirementMatcher;
struct Structure;
struct Unit;

struct ValidatedDelegation
{
    const Structure* m_Owner = nullptr;
    const Field* m_Field = nullptr;
    size_t m_FieldIndex = 0;
    Type m_FieldType;
};

// Validate that `decl.m_DelegateField` exists on the owning struct (E0100 listing
// available fields), that its resolved type nominally satisfies `interface` (and
// `interfaceArgs`, checking generic parameter bounds and transitive parents, never
// structural method matching — E0413), and that no delegation cycle exists (E0102).
[[nodiscard]]
auto ValidateDelegationTarget(Program& program, Unit& unit, const ConformanceDecl& decl, const Interface& interface,
                              const std::vector<Type>& interfaceArgs, const std::string& interfacePath)
    -> std::expected<ValidatedDelegation, SemaBailKind>;

// Check whether a requirement can be safely forwarded through a field borrow per §4.5.
// Returns std::nullopt if eligible, or a human-readable reason why it requires an
// explicit outer method.
[[nodiscard]]
auto IsDelegationEligibleRequirement(const Function& r) -> std::optional<std::string>;

// Synthesize a checked forwarding method in `unit.m_Module.m_SynthesizedMethods`
// forwarding `self.<field>.<method>(...)` with exact interface provenance,
// Move-wrapped noncopyable args, Try-wrapped fallible calls, and recorded
// Module::DelegatedForwarder metadata.
[[nodiscard]]
auto SynthesizeDelegatedMethod(Program& program, Unit& unit, const RequirementMatcher& requirements,
                               const Structure& owner, const ValidatedDelegation& targetField,
                               const Interface& interface, Unit* interfaceUnit, const Function& r,
                               const Type& target, const std::string& targetSpelling, const std::string& linkName,
                               Span conformanceSpan, bool exposed, const std::vector<GenericParam>* ownerGenerics,
                               const std::vector<Type>& interfaceArgs,
                               const std::map<std::string, Type>& associatedTypes,
                               const std::map<std::string, Type>& namedInterfaceArgs) -> Function*;

} // namespace Agni
