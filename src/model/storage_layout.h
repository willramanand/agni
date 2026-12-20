#ifndef AGNI_SRC_MODEL_STORAGE_LAYOUT_H_
#define AGNI_SRC_MODEL_STORAGE_LAYOUT_H_

#include <cstdint>

namespace Agni {

struct Type;
struct StorageLayout {
  uint64_t size = 0, align = 1;
};
// Limit on the storage of every value: locals, parameters, results, fields,
// optionals and array elements. Derived from a real resource: values live in
// stack frames, and programs run on an 8 MiB main stack (the Linux/macOS
// default; Windows links /STACK:8388608). One eighth leaves room for the copies
// by-value passing makes and for the caller frames below. Heap storage (owners,
// slices) is not bounded by it.
constexpr uint64_t storage_limit = uint64_t{1} << 20;

// H7.3: storage of a `Simd<T, N>`: next_pow2(N * size(T)), aligned to that
// size.
StorageLayout simd_layout(const Type& simd);

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_STORAGE_LAYOUT_H_
