#ifndef AGNI_SRC_MODEL_TYPE_ENCODING_H_
#define AGNI_SRC_MODEL_TYPE_ENCODING_H_

#include <string>

namespace crux {

struct Program;
struct Type;

// Stable type identity shared by effect recording and partition keys.
// An empty result means the type cannot be represented in the bounded format.
std::string encode_memo_type(const Program& program, const Type& type);

}  // namespace crux

#endif  // AGNI_SRC_MODEL_TYPE_ENCODING_H_
