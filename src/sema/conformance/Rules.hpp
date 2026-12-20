#pragma once

#include <string>
#include <vector>

#include "diagnostics/diagnostic.h"
#include "source/span.h"

namespace crux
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
void CheckAssociatedOwnership(Source& source, const Interface& interface, const std::string& name, const Type& resolved,
                              Span span);
void RegisterConditions(Program& program, Unit& unit, std::vector<GenericParam>& statementGenerics,
                        const Interface* interface, const std::string& key, const std::string& arguments);
void CheckRequirementBounds(Source& source, const std::string& path, const Function& f,
                            const std::vector<GenericParam>& statementGenerics);
void CheckOperatorResult(const Program& program, Source& source, const Interface& interface, const Function& f);

} // namespace crux
