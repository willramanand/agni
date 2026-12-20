#pragma once

#include <expected>
#include <optional>
#include <string>
#include <utility>

#include "source/Span.hpp"

namespace Agni
{
struct Constant;

struct Interface;
struct Type;
struct Module;
struct Program;
struct Unit;
auto FindDeclaringUnit(Program& program, const Module& module) -> Unit*;
auto FindDeclaringUnit(const Program& program, const Module& module) -> const Unit*;
auto ExactModule(const Program& program, const Unit& unit, const std::string& prefix) -> Module*;
// A qualified name follows a public re-export to the defining declaration.
auto ExactMember(Program& program, const Unit& unit, const std::string& prefix, const std::string& name)
    -> std::pair<Module*, std::string>;
// Try an explicit symbol binding before module paths and built-in type imports.
auto FindModuleMember(Program& program, Unit& unit, const std::string& name)
    -> std::optional<std::pair<Module*, std::string>>;

// Resolve a statement's interface in its declaring unit. Both method
// registration and operator lookup need the same declaration through aliases.
auto FindWrittenInterface(Program& program, Unit& unit, const Type& written) -> const Interface*;

auto FindConstant(const Module& module, const std::string& name) -> std::expected<const Constant*, std::string>;
auto LookupConstantOrAbort(const Module& module, const std::string& name) -> const Constant*;
auto ReferenceInterface(Program& program, Unit& unit, const Type& written, Span span) -> const Interface*;
auto InterfaceOf(const Program& program, const Type& referent) -> const Interface*;
} // namespace Agni
