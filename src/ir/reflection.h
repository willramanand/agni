#ifndef AGNI_SRC_IR_REFLECTION_H_
#define AGNI_SRC_IR_REFLECTION_H_

#include <cstdint>
#include <optional>
#include <string>

namespace crux {

struct Program;
struct Type;

// The wire descriptor of a reflect struct. On failure, why holds the E0102
// diagnostic shared by the checker, specializer and lowering.
std::optional<std::string> ReflectDescriptor(const Program& program,
                                             const Type& type,
                                             std::string& why);
// FieldKind code from std::reflect, including target-width integers.
uint32_t ReflectKind(const Program& program, const Type& type);
std::string ReflectTypeName(const Type& type);

}  // namespace crux

#endif  // AGNI_SRC_IR_REFLECTION_H_
