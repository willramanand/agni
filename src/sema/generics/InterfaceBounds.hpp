#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct Type;
struct GenericParam;
struct Interface;
struct Source;

auto ConformanceKey(const Program& program, const Type& type) -> std::string;
auto OutputIsSelf(const Program& program, const Interface* interface) -> bool;
auto BuiltinOperatorConformance(const Program& program, const Type& type, const Interface* interface) -> bool;
auto BoundDisplay(const Program& program, const Interface* interface, const std::vector<Type>& written) -> std::string;

// Specializing a conditional implementation can intern new shapes.
auto SatisfiesInterface(Program& program, const Type& type, const Interface* interface,
                        const std::string* specialization = nullptr) -> bool;
auto SatisfiesBound(Program& program, const Type& type, const Interface* interface, const std::vector<Type>& written)
    -> bool;
void CheckOutputIsSelf(Program& program, const GenericParam& p, size_t j, const Type& argument,
                       const std::string& where, Source& source, Span span);

} // namespace Agni
