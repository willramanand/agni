#pragma once

#include <cstdint>

namespace crux {
struct Type;

// Rules for the bits describing the storage of a value. A nominal type
// reads the declaration's current traits, including tuples, closures and
// operations. The caller owns the lifetime of this derivation.
enum class StorageRule : uint8_t { Nominal, Parameter, Copy, Exclusive, Owner, Element, Both };

struct Caps {
    bool copyable : 1 = true;
    bool cleanup : 1 = false;

    static constexpr Caps aggregate(bool destructor, bool linear_root) {
        return {!destructor && !linear_root, destructor};
    }

    // Copy requires every stored part to copy. Cleanup needs only one.
    // Stop when further parts cannot change either answer.
    void include(const Type& field);
};
} // namespace crux
