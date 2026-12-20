#ifndef AGNI_SRC_MODEL_WIDE_CONSTANT_H_
#define AGNI_SRC_MODEL_WIDE_CONSTANT_H_

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace Agni {

struct Type;
// Host integer for constants (D44): operands lie in [-2^127, 2^128 - 1] (i128
// min .. u128 max), so every fold intermediate (sums < 2^129, bounded products,
// `(a & mask) << 127` < 2^255) fits and the final range check is exact. Clang
// C++ extension (warns only under -pedantic).
using Wide = _BitInt(256);
// Compact host constant (16 bytes instead of 48 bytes, preserving 16-byte
// alignment): values fitting in int64_t (99.99% of constants) are stored inline
// with zero heap allocation; wider 128/256-bit constants spill to a
// 16-byte-aligned heap Wide.
class alignas(16) WideConstant {
  struct alignas(16) HeapWide {
    Wide value;
  };
  union {
    int64_t small_value = 0;
    HeapWide* big_value;
  };
  uint8_t state = 0;  // 0 = absent, 1 = inline int64_t, 2 = heap HeapWide*

  void assign_wide(Wide v) {
    if (v >= static_cast<Wide>(INT64_MIN) &&
        v <= static_cast<Wide>(INT64_MAX)) {
      if (state == 2) {
        delete big_value;
      }
      small_value = static_cast<int64_t>(v);
      state = 1;
    } else {
      if (state == 2) {
        big_value->value = v;
      } else {
        big_value = new HeapWide{v};
        state = 2;
      }
    }
  }

 public:
  WideConstant() noexcept = default;
  WideConstant(Wide value) { assign_wide(value); }
  WideConstant(const WideConstant& other) {
    if (other.state == 1) {
      small_value = other.small_value;
      state = 1;
    } else if (other.state == 2) {
      big_value = new HeapWide{other.big_value->value};
      state = 2;
    }
  }
  WideConstant(WideConstant&& other) noexcept : state(other.state) {
    if (state == 1) {
      small_value = other.small_value;
    } else if (state == 2) {
      big_value = other.big_value;
      other.big_value = nullptr;
      other.state = 0;
    }
  }
  ~WideConstant() {
    if (state == 2) {
      delete big_value;
    }
  }
  WideConstant& operator=(const WideConstant& other) {
    if (this != &other) {
      if (other.state == 0) {
        reset();
      } else if (other.state == 1) {
        if (state == 2) {
          delete big_value;
        }
        small_value = other.small_value;
        state = 1;
      } else {
        assign_wide(other.big_value->value);
      }
    }
    return *this;
  }
  WideConstant& operator=(WideConstant&& other) noexcept {
    if (this != &other) {
      if (state == 2) {
        delete big_value;
      }
      state = other.state;
      if (state == 1) {
        small_value = other.small_value;
      } else if (state == 2) {
        big_value = other.big_value;
        other.big_value = nullptr;
        other.state = 0;
      }
    }
    return *this;
  }
  WideConstant& operator=(Wide next) {
    assign_wide(next);
    return *this;
  }
  explicit operator bool() const noexcept { return state != 0; }
  Wide operator*() const noexcept {
    return state == 2 ? big_value->value : static_cast<Wide>(small_value);
  }
  void reset() noexcept {
    if (state == 2) {
      delete big_value;
    }
    small_value = 0;
    state = 0;
  }
};
Wide minimum(const Type& type);
Wide maximum(const Type& type);
const Wide& f32_overflow_integer();
double round_floating(double value, const Type& type);
// H7.2: the largest finite f16 / bf16 (nothing for other types); whether
// `value` lies exactly halfway between two neighbouring values of that format
// (a literal needs its decimal there).
std::optional<double> half_max(const Type& type);
bool half_midpoint(double value, const Type& type);
double integer_to_floating(Wide value, const Type& type);
bool floating_in_integer_range(double value, const Type& integer_type);
std::string floating_bits(double value);

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_WIDE_CONSTANT_H_
