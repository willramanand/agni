#ifndef AGNI_SRC_SEMA_PASSES_SIGNATURES_H_
#define AGNI_SRC_SEMA_PASSES_SIGNATURES_H_

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace crux {

struct Function;
struct GenericParam;
struct Interface;
struct Parameter;
struct Program;
struct Source;
struct Type;

// A non-Self part is resolved once in the declaration's scope. Interned parts
// can share addresses across units, so include the interface in the key.
using RequirementParts =
    std::map<std::pair<const Interface*, const Type*>, Type>;

void ValidateCallerParameters(const Program& program, Source& source,
                              const std::vector<Parameter>& parameters,
                              bool is_c_abi);
void ValidateFnBoundLending(Source& source, const GenericParam& parameter,
                            const std::string& path, const Type& result);
void CheckClosureParameters(const Program& program, Source& source,
                            const Function& function);
void CheckRequirementSources(Source& source, const Interface& interface,
                             const Function& requirement,
                             const RequirementParts& parts);
bool MentionsRefAssociated(const Interface& interface, const Type& type);
void CheckLendingImplementation(Source& source, const Interface& interface,
                                const Function& requirement,
                                const Function& implementation);
void CheckLendingRequirement(Source& source, const Interface& interface,
                             const Function& requirement);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_PASSES_SIGNATURES_H_
