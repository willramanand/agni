#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace Agni
{

struct Program;
struct Type;

// The wire descriptor of a reflect struct. On failure, why holds the E0102
// diagnostic shared by the checker, specializer and lowering.
auto ReflectDescriptor(const Program& program, const Type& type, std::string& why) -> std::optional<std::string>;
// FieldKind code from std::reflect, including target-width integers.
auto ReflectKind(const Program& program, const Type& type) -> uint32_t;
auto ReflectTypeName(const Type& type) -> std::string;

} // namespace Agni
