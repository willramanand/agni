#ifndef AGNI_SRC_MODEL_TYPE_IDENTITY_H_
#define AGNI_SRC_MODEL_TYPE_IDENTITY_H_

#include <cstdint>
#include <utility>

namespace crux {

struct Program;
struct Type;

// Stable 128-bit identities returned by std::reflect, high word first.
std::pair<uint64_t, uint64_t> ReflectTypeId(const Type& type);
std::pair<uint64_t, uint64_t> ReflectLayoutId(const Program& program,
                                              const Type& type);

}  // namespace crux

#endif  // AGNI_SRC_MODEL_TYPE_IDENTITY_H_
