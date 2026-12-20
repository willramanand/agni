#ifndef AGNI_SRC_SEMA_BODY_INTRINSIC_METHODS_H_
#define AGNI_SRC_SEMA_BODY_INTRINSIC_METHODS_H_

#include <cstdint>
#include <string_view>

#include "model/Type.hpp"

namespace Agni {

// Method descriptors have static lifetime and borrow no program or AST data.
// Checkers retain one descriptor from receiver inference through validation.
struct IntegerMethod {
  enum class Result : uint8_t { kSelf, kU32, kBool, kBytes };
  std::string_view name;
  Result result;
  bool count;
  bool unsigned_only;

  void RegisterHint(const Type& receiver) const;
  Type ResultType(Type receiver) const;
};

bool IsIntegerReceiver(const Type& receiver);
const IntegerMethod* FindIntegerMethod(std::string_view name);
Type IntegerBytesType(const Type& receiver);

struct FloatMethod {
  enum class Args : uint8_t { kNone, kSame, kSameTwo, kI32 };
  std::string_view name;
  Args args;
  // The checker registers a nominal tuple only outside navigation.
  bool returns_pair = false;
};

const FloatMethod* FindFloatMethod(const Type& receiver, std::string_view name);

struct SimdMethod {
  enum class Result : uint8_t { kSelf, kLane, kMask, kBool, kArray, kVoid };
  std::string_view name;
  Result result;
  // Per-lane floating math accepts zero or one additional vector.
  int lane_math_args = -1;
  void RegisterHint(const Type& receiver) const;

  // Shuffle width and select operand types are refined after validation.
  Type ResultType(Type receiver) const;
};

const SimdMethod* FindSimdMethod(const Type& receiver, std::string_view name);
Type SimdView(const Type& receiver, bool exclusive);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_INTRINSIC_METHODS_H_
