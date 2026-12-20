#ifndef AGNI_SRC_SEMA_GENERICS_BOUND_DIAGNOSTICS_H_
#define AGNI_SRC_SEMA_GENERICS_BOUND_DIAGNOSTICS_H_

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "source/span.h"

namespace crux {

struct Program;
struct Source;
struct GenericParam;
struct Type;
struct Function;
struct Unit;
struct Interface;
const Unit* BoundOwner(const Program& program,
                       const std::vector<GenericParam>& parameters);
[[noreturn]] void RejectBorrowedArgument(
    const Program& program, Source& source, Span span,
    const GenericParam& parameter, const Type& argument, std::string_view name,
    const Unit* owner, bool call, std::optional<Span> input = {});
std::string CopyReason(const Program& program, const Type& type, int depth = 0);
std::string BoundFailureTail(const Program& program, const std::string& name,
                             const Type& argument);
std::string DeclaredBoundHelp(const Program& program, const Function& function);
std::string MissingBoundHint(const Program& program, const Type& argument,
                             const Interface* interface);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_GENERICS_BOUND_DIAGNOSTICS_H_
