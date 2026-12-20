#ifndef AGNI_SRC_SEMA_MEMBER_LOOKUP_H_
#define AGNI_SRC_SEMA_MEMBER_LOOKUP_H_

#include <expected>
#include <optional>
#include <string>
#include <utility>

#include "source/Span.hpp"

namespace Agni {
struct Constant;

struct Interface;
struct Type;
struct Module;
struct Program;
struct Unit;
Unit* FindDeclaringUnit(Program& program, const Module& module);
const Unit* FindDeclaringUnit(const Program& program, const Module& module);
Module* ExactModule(Program& program, Unit& unit, const std::string& prefix);
// A qualified name follows a public re-export to the defining declaration.
std::pair<Module*, std::string> ExactMember(Program& program, Unit& unit,
                                            const std::string& prefix,
                                            const std::string& name);
// Try an explicit symbol binding before module paths and built-in type imports.
std::optional<std::pair<Module*, std::string>> FindModuleMember(
    Program& program, Unit& unit, const std::string& name);

// Resolve a statement's interface in its declaring unit. Both method
// registration and operator lookup need the same declaration through aliases.
const Interface* FindWrittenInterface(Program& program, Unit& unit,
                                      const Type& written);

std::expected<const Constant*, std::string> FindConstant(
    const Module& module, const std::string& name);
const Constant* LookupConstantOrAbort(const Module& module,
                                      const std::string& name);
const Interface* ReferenceInterface(Program& program, Unit& unit,
                                    const Type& written, Span span);
const Interface* InterfaceOf(const Program& program, const Type& referent);
}  // namespace Agni

#endif  // AGNI_SRC_SEMA_MEMBER_LOOKUP_H_
