#pragma once

#include <string>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Function;
struct GenericParam;
struct Interface;
struct Program;
struct Source;
struct Type;
struct Unit;
[[nodiscard]]
auto MissingRequirementDiagnostic(const Source& source, const Interface& interface, const std::string& owner,
                                  MissingRequirement::Kind kind, const std::string& name, std::string message,
                                  Span span) -> Diagnostic;
[[nodiscard]]
auto CheckAssociatedOwnership(Source& source, const Interface& interface, const std::string& name, const Type& resolved,
                              Span span) -> SemaBailKind;
[[nodiscard]]
auto RegisterConditions(Program& program, Unit& unit, std::vector<GenericParam>& statementGenerics,
                        const Interface* interface, const std::string& key,
                        const std::string& arguments) -> SemaBailKind;
[[nodiscard]]
auto CheckRequirementBounds(Source& source, const std::string& path, const Function& f,
                            const std::vector<GenericParam>& statementGenerics) -> SemaBailKind;
[[nodiscard]]
auto CheckOperatorResult(const Program& program, Source& source, const Interface& interface,
                         const Function& f) -> SemaBailKind;

} // namespace Agni
