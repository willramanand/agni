#include "sema/body/IntrinsicMethods.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "model/Type.hpp"
#include "model/TypeName.hpp"

namespace Agni {

namespace {
template <typename Method, size_t N>
constexpr bool SortedUnique(const std::array<Method, N>& methods) {
  for (size_t i = 1; i < N; ++i) {
    if (methods[i - 1].name >= methods[i].name) {
      return false;
    }
  }
  return true;
}

template <typename Method, size_t N>
const Method* FindMethod(const std::array<Method, N>& methods,
                         std::string_view name) {
  const auto it = std::ranges::lower_bound(methods, name, {}, &Method::name);
  return it != methods.end() && it->name == name ? &*it : nullptr;
}

constexpr std::array<IntegerMethod, 15> kIntegerMethods{{
    {"count_ones", IntegerMethod::Result::kU32, false, false},
    {"count_zeros", IntegerMethod::Result::kU32, false, false},
    {"is_power_of_two", IntegerMethod::Result::kBool, false, true},
    {"leading_zeros", IntegerMethod::Result::kU32, false, false},
    {"next_power_of_two", IntegerMethod::Result::kSelf, false, true},
    {"reverse_bits", IntegerMethod::Result::kSelf, false, false},
    {"rotate_left", IntegerMethod::Result::kSelf, true, false},
    {"rotate_right", IntegerMethod::Result::kSelf, true, false},
    {"swap_bytes", IntegerMethod::Result::kSelf, false, false},
    {"to_be", IntegerMethod::Result::kSelf, false, false},
    {"to_be_bytes", IntegerMethod::Result::kBytes, false, false},
    {"to_le", IntegerMethod::Result::kSelf, false, false},
    {"to_le_bytes", IntegerMethod::Result::kBytes, false, false},
    {"to_ne_bytes", IntegerMethod::Result::kBytes, false, false},
    {"trailing_zeros", IntegerMethod::Result::kU32, false, false},
}};
static_assert(SortedUnique(kIntegerMethods));

constexpr std::array<FloatMethod, 39> kFloatMethods{{
    {"abs", FloatMethod::Args::kNone},
    {"acos", FloatMethod::Args::kNone},
    {"acosh", FloatMethod::Args::kNone},
    {"asin", FloatMethod::Args::kNone},
    {"asinh", FloatMethod::Args::kNone},
    {"atan", FloatMethod::Args::kNone},
    {"atan2", FloatMethod::Args::kSame},
    {"atanh", FloatMethod::Args::kNone},
    {"cbrt", FloatMethod::Args::kNone},
    {"ceil", FloatMethod::Args::kNone},
    {"clamp", FloatMethod::Args::kSameTwo},
    {"copysign", FloatMethod::Args::kSame},
    {"cos", FloatMethod::Args::kNone},
    {"cosh", FloatMethod::Args::kNone},
    {"exp", FloatMethod::Args::kNone},
    {"exp2", FloatMethod::Args::kNone},
    {"exp_m1", FloatMethod::Args::kNone},
    {"floor", FloatMethod::Args::kNone},
    {"fract", FloatMethod::Args::kNone},
    {"hypot", FloatMethod::Args::kSame},
    {"ln", FloatMethod::Args::kNone},
    {"ln_1p", FloatMethod::Args::kNone},
    {"log10", FloatMethod::Args::kNone},
    {"log2", FloatMethod::Args::kNone},
    {"mul_add", FloatMethod::Args::kSameTwo},
    {"powf", FloatMethod::Args::kSame},
    {"powi", FloatMethod::Args::kI32},
    {"round", FloatMethod::Args::kNone},
    {"round_ties_even", FloatMethod::Args::kNone},
    {"signum", FloatMethod::Args::kNone},
    {"sin", FloatMethod::Args::kNone},
    {"sin_cos", FloatMethod::Args::kNone, true},
    {"sinh", FloatMethod::Args::kNone},
    {"sqrt", FloatMethod::Args::kNone},
    {"tan", FloatMethod::Args::kNone},
    {"tanh", FloatMethod::Args::kNone},
    {"to_degrees", FloatMethod::Args::kNone},
    {"to_radians", FloatMethod::Args::kNone},
    {"trunc", FloatMethod::Args::kNone},
}};
static_assert(SortedUnique(kFloatMethods));

constexpr std::array<SimdMethod, 50> kSimdMethods{{
    {"abs", SimdMethod::Result::kSelf},
    {"acos", SimdMethod::Result::kSelf, 0},
    {"acosh", SimdMethod::Result::kSelf, 0},
    {"all", SimdMethod::Result::kBool},
    {"any", SimdMethod::Result::kBool},
    {"asin", SimdMethod::Result::kSelf, 0},
    {"asinh", SimdMethod::Result::kSelf, 0},
    {"atan", SimdMethod::Result::kSelf, 0},
    {"atan2", SimdMethod::Result::kSelf, 1},
    {"atanh", SimdMethod::Result::kSelf, 0},
    {"cbrt", SimdMethod::Result::kSelf, 0},
    {"ceil", SimdMethod::Result::kSelf},
    {"cos", SimdMethod::Result::kSelf, 0},
    {"cosh", SimdMethod::Result::kSelf, 0},
    {"exp", SimdMethod::Result::kSelf, 0},
    {"exp2", SimdMethod::Result::kSelf, 0},
    {"exp_m1", SimdMethod::Result::kSelf, 0},
    {"floor", SimdMethod::Result::kSelf},
    {"hypot", SimdMethod::Result::kSelf, 1},
    {"lanes_eq", SimdMethod::Result::kMask},
    {"lanes_ge", SimdMethod::Result::kMask},
    {"lanes_gt", SimdMethod::Result::kMask},
    {"lanes_le", SimdMethod::Result::kMask},
    {"lanes_lt", SimdMethod::Result::kMask},
    {"lanes_ne", SimdMethod::Result::kMask},
    {"ln", SimdMethod::Result::kSelf, 0},
    {"ln_1p", SimdMethod::Result::kSelf, 0},
    {"log10", SimdMethod::Result::kSelf, 0},
    {"log2", SimdMethod::Result::kSelf, 0},
    {"max", SimdMethod::Result::kSelf},
    {"min", SimdMethod::Result::kSelf},
    {"mul_add", SimdMethod::Result::kSelf},
    {"powf", SimdMethod::Result::kSelf, 1},
    {"reduce_add", SimdMethod::Result::kLane},
    {"reduce_and", SimdMethod::Result::kLane},
    {"reduce_max", SimdMethod::Result::kLane},
    {"reduce_min", SimdMethod::Result::kLane},
    {"reduce_or", SimdMethod::Result::kLane},
    {"reduce_xor", SimdMethod::Result::kLane},
    {"round", SimdMethod::Result::kSelf},
    {"select", SimdMethod::Result::kSelf},
    {"shuffle", SimdMethod::Result::kSelf},
    {"sin", SimdMethod::Result::kSelf, 0},
    {"sinh", SimdMethod::Result::kSelf, 0},
    {"sqrt", SimdMethod::Result::kSelf},
    {"store", SimdMethod::Result::kVoid},
    {"tan", SimdMethod::Result::kSelf, 0},
    {"tanh", SimdMethod::Result::kSelf, 0},
    {"to_array", SimdMethod::Result::kArray},
    {"trunc", SimdMethod::Result::kSelf},
}};
static_assert(SortedUnique(kSimdMethods));

const Type& Receiver(const Type& type) {
  const auto* current = &type;
  while (current->Reference()) {
    current = current->m_Element.get();
  }
  return *current;
}
}  // namespace

bool IsIntegerReceiver(const Type& receiver) {
  const auto& type = Receiver(receiver);
  return type.m_Form == Type::Form::Named && type.Integer();
}

const IntegerMethod* FindIntegerMethod(std::string_view name) {
  return FindMethod(kIntegerMethods, name);
}

Type IntegerBytesType(const Type& t) {
  return Type::Array(Type{"u8"}, static_cast<uint64_t>(t.Bits() / 8));
}

// Even a rejected call counts the array type inferred before arity and
// argument checks. The actual receiver may resolve differently during checking.
void IntegerMethod::RegisterHint(const Type& receiver) const {
  if (result == Result::kBytes) {
    IntegerBytesType(Receiver(receiver));
  }
}
Type IntegerMethod::ResultType(Type receiver) const {
  while (receiver.Reference()) {
    receiver = *receiver.m_Element;
  }
  switch (result) {
    case Result::kU32:
      return Type{"u32"};
    case Result::kBool:
      return Type{"bool"};
    case Result::kBytes:
      return IntegerBytesType(receiver);
    case Result::kSelf:
      break;
  }
  return receiver;
}
const FloatMethod* FindFloatMethod(const Type& receiver,
                                   std::string_view name) {
  const auto& type = Receiver(receiver);
  if (type.m_Form != Type::Form::Named || !type.Floating() || type.Half()) {
    return nullptr;
  }
  return FindMethod(kFloatMethods, name);
}
const SimdMethod* FindSimdMethod(const Type& receiver, std::string_view name) {
  return Receiver(receiver).Simd() ? FindMethod(kSimdMethods, name) : nullptr;
}
// Preserve type interning order even when validation rejects this method.
void SimdMethod::RegisterHint(const Type& receiver) const {
  if (result == Result::kMask || result == Result::kArray) {
    ResultType(receiver);
  }
}
Type SimdMethod::ResultType(Type receiver) const {
  while (receiver.Reference()) {
    receiver = *receiver.m_Element;
  }
  switch (result) {
    case Result::kLane:
      return *receiver.m_Element;
    case Result::kMask:
      // Masks have signed lanes with the same bit width as the operand.
      return Type::SimdOf(
          Type{TypeName("i" + std::to_string(receiver.m_Element->Bits()))},
          receiver.m_Length);
    case Result::kBool:
      return Type{"bool"};
    case Result::kArray:
      return Type::Array(*receiver.m_Element, receiver.m_Length);
    case Result::kVoid:
      return Type{"void"};
    case Result::kSelf:
      break;
  }
  return receiver;
}
// `Slice<T>` / `SliceMut<T>` of the lanes of `t` (spec SIMD rule 2 load /
// store).
Type SimdView(const Type& t, bool exclusive) {
  return Type::Compose(
      exclusive ? Type::Form::MutableReference : Type::Form::SharedReference,
      Type::Array(*t.m_Element, Type::k_Unsized));
}

}  // namespace Agni
