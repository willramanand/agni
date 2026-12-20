#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "sema/passes/DeclarationRecovery.hpp"

namespace Agni
{

struct Function;
struct GenericParam;
struct Interface;
struct Parameter;
struct Program;
struct Source;
struct Type;

// A non-Self part is resolved once in the declaration's scope. Interned parts
// can share addresses across units, so include the interface in the key.
using RequirementParts = std::map<std::pair<const Interface*, const Type*>, Type>;

[[nodiscard]]
auto ValidateCallerParameters(const Program& program, Source& source, const std::vector<Parameter>& parameters,
                              bool isCAbi) -> SemaBailKind;
void ValidateFnBoundLending(Source& source, const GenericParam& parameter, const std::string& path, const Type& result);
[[nodiscard]]
auto CheckClosureParameters(const Program& program, Source& source, const Function& function) -> SemaBailKind;
[[nodiscard]]
auto CheckRequirementSources(Source& source, const Interface& interface, const Function& requirement,
                             const RequirementParts& parts) -> SemaBailKind;
auto MentionsRefAssociated(const Interface& interface, const Type& type) -> bool;
[[nodiscard]]
auto CheckLendingImplementation(Source& source, const Interface& interface, const Function& requirement,
                                const Function& implementation) -> SemaBailKind;
[[nodiscard]]
auto CheckLendingRequirement(Source& source, const Interface& interface, const Function& requirement) -> SemaBailKind;

} // namespace Agni
