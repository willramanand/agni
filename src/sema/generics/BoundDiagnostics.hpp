#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct Source;
struct GenericParam;
struct Type;
struct Function;
struct Unit;
struct Interface;
auto BoundOwner(const Program& program, const std::vector<GenericParam>& parameters) -> const Unit*;
void RejectBorrowedArgument(const Program& program, Source& source, Span span, const GenericParam& parameter,
                            const Type& argument, std::string_view name, const Unit* owner, bool call,
                            std::optional<Span> input = {});
auto CopyReason(const Program& program, const Type& type, int depth = 0) -> std::string;
auto BoundFailureTail(const Program& program, const std::string& name, const Type& argument) -> std::string;
auto DeclaredBoundHelp(const Program& program, const Function& function) -> std::string;
auto MissingBoundHint(const Program& program, const Type& argument, const Interface* interface) -> std::string;

} // namespace Agni
