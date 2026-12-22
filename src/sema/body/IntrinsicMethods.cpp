#include "sema/body/IntrinsicMethods.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "model/Type.hpp"
#include "model/TypeName.hpp"

namespace Agni
{

namespace
{
template <typename Method, size_t N>
constexpr auto SortedUnique(const std::array<Method, N>& methods) -> bool
{
    for (size_t i = 1; i < N; ++i)
    {
        if (methods[i - 1].m_Name >= methods[i].m_Name)
        {
            return false;
        }
    }
    return true;
}

template <typename Method, size_t N>
auto FindMethod(const std::array<Method, N>& methods, std::string_view name) -> const Method*
{
    const auto k_It = std::ranges::lower_bound(methods, name, {}, &Method::m_Name);
    return k_It != methods.end() && k_It->m_Name == name ? &*k_It : nullptr;
}

constexpr std::array<IntegerMethod, 15> k_IntegerMethods{{
    {"count_ones", IntegerMethod::Result::U32, false, false},
    {"count_zeros", IntegerMethod::Result::U32, false, false},
    {"is_power_of_two", IntegerMethod::Result::Bool, false, true},
    {"leading_zeros", IntegerMethod::Result::U32, false, false},
    {"next_power_of_two", IntegerMethod::Result::Self, false, true},
    {"reverse_bits", IntegerMethod::Result::Self, false, false},
    {"rotate_left", IntegerMethod::Result::Self, true, false},
    {"rotate_right", IntegerMethod::Result::Self, true, false},
    {"swap_bytes", IntegerMethod::Result::Self, false, false},
    {"to_be", IntegerMethod::Result::Self, false, false},
    {"to_be_bytes", IntegerMethod::Result::Bytes, false, false},
    {"to_le", IntegerMethod::Result::Self, false, false},
    {"to_le_bytes", IntegerMethod::Result::Bytes, false, false},
    {"to_ne_bytes", IntegerMethod::Result::Bytes, false, false},
    {"trailing_zeros", IntegerMethod::Result::U32, false, false},
}};
static_assert(SortedUnique(k_IntegerMethods));

constexpr std::array<FloatMethod, 39> k_FloatMethods{{
    {"abs", FloatMethod::Args::None},
    {"acos", FloatMethod::Args::None},
    {"acosh", FloatMethod::Args::None},
    {"asin", FloatMethod::Args::None},
    {"asinh", FloatMethod::Args::None},
    {"atan", FloatMethod::Args::None},
    {"atan2", FloatMethod::Args::Same},
    {"atanh", FloatMethod::Args::None},
    {"cbrt", FloatMethod::Args::None},
    {"ceil", FloatMethod::Args::None},
    {"clamp", FloatMethod::Args::SameTwo},
    {"copysign", FloatMethod::Args::Same},
    {"cos", FloatMethod::Args::None},
    {"cosh", FloatMethod::Args::None},
    {"exp", FloatMethod::Args::None},
    {"exp2", FloatMethod::Args::None},
    {"exp_m1", FloatMethod::Args::None},
    {"floor", FloatMethod::Args::None},
    {"fract", FloatMethod::Args::None},
    {"hypot", FloatMethod::Args::Same},
    {"ln", FloatMethod::Args::None},
    {"ln_1p", FloatMethod::Args::None},
    {"log10", FloatMethod::Args::None},
    {"log2", FloatMethod::Args::None},
    {"mul_add", FloatMethod::Args::SameTwo},
    {"powf", FloatMethod::Args::Same},
    {"powi", FloatMethod::Args::I32},
    {"round", FloatMethod::Args::None},
    {"round_ties_even", FloatMethod::Args::None},
    {"signum", FloatMethod::Args::None},
    {"sin", FloatMethod::Args::None},
    {"sin_cos", FloatMethod::Args::None, true},
    {"sinh", FloatMethod::Args::None},
    {"sqrt", FloatMethod::Args::None},
    {"tan", FloatMethod::Args::None},
    {"tanh", FloatMethod::Args::None},
    {"to_degrees", FloatMethod::Args::None},
    {"to_radians", FloatMethod::Args::None},
    {"trunc", FloatMethod::Args::None},
}};
static_assert(SortedUnique(k_FloatMethods));

constexpr std::array<SimdMethod, 53> k_SimdMethods{{
    {"abs", SimdMethod::Result::Self},        {"acos", SimdMethod::Result::Self, 0},
    {"acosh", SimdMethod::Result::Self, 0},   {"all", SimdMethod::Result::Bool},
    {"any", SimdMethod::Result::Bool},        {"asin", SimdMethod::Result::Self, 0},
    {"asinh", SimdMethod::Result::Self, 0},   {"atan", SimdMethod::Result::Self, 0},
    {"atan2", SimdMethod::Result::Self, 1},   {"atanh", SimdMethod::Result::Self, 0},
    {"cbrt", SimdMethod::Result::Self, 0},    {"ceil", SimdMethod::Result::Self},
    {"cos", SimdMethod::Result::Self, 0},     {"cosh", SimdMethod::Result::Self, 0},
    {"exp", SimdMethod::Result::Self, 0},     {"exp2", SimdMethod::Result::Self, 0},
    {"exp_m1", SimdMethod::Result::Self, 0},  {"floor", SimdMethod::Result::Self},
    {"hypot", SimdMethod::Result::Self, 1},   {"lanes_eq", SimdMethod::Result::Mask},
    {"lanes_ge", SimdMethod::Result::Mask},   {"lanes_gt", SimdMethod::Result::Mask},
    {"lanes_le", SimdMethod::Result::Mask},   {"lanes_lt", SimdMethod::Result::Mask},
    {"lanes_ne", SimdMethod::Result::Mask},   {"ln", SimdMethod::Result::Self, 0},
    {"ln_1p", SimdMethod::Result::Self, 0},   {"log10", SimdMethod::Result::Self, 0},
    {"log2", SimdMethod::Result::Self, 0},    {"max", SimdMethod::Result::Self},
    {"max_fast", SimdMethod::Result::Self},   {"min", SimdMethod::Result::Self},
    {"min_fast", SimdMethod::Result::Self},   {"mul_add", SimdMethod::Result::Self},
    {"powf", SimdMethod::Result::Self, 1},    {"reduce_add", SimdMethod::Result::Lane},
    {"reduce_and", SimdMethod::Result::Lane}, {"reduce_max", SimdMethod::Result::Lane},
    {"reduce_min", SimdMethod::Result::Lane}, {"reduce_or", SimdMethod::Result::Lane},
    {"reduce_xor", SimdMethod::Result::Lane}, {"round", SimdMethod::Result::Self},
    {"select", SimdMethod::Result::Self},     {"shuffle", SimdMethod::Result::Self},
    {"sin", SimdMethod::Result::Self, 0},     {"sinh", SimdMethod::Result::Self, 0},
    {"sqrt", SimdMethod::Result::Self},       {"store", SimdMethod::Result::Void},
    {"tan", SimdMethod::Result::Self, 0},     {"tanh", SimdMethod::Result::Self, 0},
    {"to_array", SimdMethod::Result::Array},  {"to_bitmask", SimdMethod::Result::U64},
    {"trunc", SimdMethod::Result::Self},
}};
static_assert(SortedUnique(k_SimdMethods));

auto Receiver(const Type& type) -> const Type&
{
    const auto* current = &type;
    while (current->Reference())
    {
        current = current->m_Element.get();
    }
    return *current;
}
} // namespace

auto IsIntegerReceiver(const Type& receiver) -> bool
{
    const auto& type = Receiver(receiver);
    return type.m_Form == Type::Form::Named && type.Integer();
}

auto FindIntegerMethod(std::string_view name) -> const IntegerMethod*
{
    return FindMethod(k_IntegerMethods, name);
}

auto IntegerBytesType(const Type& t) -> Type
{
    return Type::Array(Type{"u8"}, static_cast<uint64_t>(t.Bits() / 8));
}

// Even a rejected call counts the array type inferred before arity and
// argument checks. The actual receiver may resolve differently during checking.
void IntegerMethod::RegisterHint(const Type& receiver) const
{
    if (m_Result == Result::Bytes)
    {
        IntegerBytesType(Receiver(receiver));
    }
}
auto IntegerMethod::ResultType(Type receiver) const -> Type
{
    while (receiver.Reference())
    {
        receiver = *receiver.m_Element;
    }
    switch (m_Result)
    {
    case Result::U32:
        return Type{"u32"};
    case Result::Bool:
        return Type{"bool"};
    case Result::Bytes:
        return IntegerBytesType(receiver);
    case Result::Self:
        break;
    }
    return receiver;
}
auto FindFloatMethod(const Type& receiver, std::string_view name) -> const FloatMethod*
{
    const auto& type = Receiver(receiver);
    if (type.m_Form != Type::Form::Named || !type.Floating() || type.Half())
    {
        return nullptr;
    }
    return FindMethod(k_FloatMethods, name);
}
auto FindSimdMethod(const Type& receiver, std::string_view name) -> const SimdMethod*
{
    return Receiver(receiver).Simd() ? FindMethod(k_SimdMethods, name) : nullptr;
}
// Preserve type interning order even when validation rejects this method.
void SimdMethod::RegisterHint(const Type& receiver) const
{
    if (m_Result == Result::Mask || m_Result == Result::Array)
    {
        static_cast<void>(ResultType(receiver));
    }
}
auto SimdMethod::ResultType(Type receiver) const -> Type
{
    while (receiver.Reference())
    {
        receiver = *receiver.m_Element;
    }
    switch (m_Result)
    {
    case Result::Lane:
        return *receiver.m_Element;
    case Result::Mask:
        // Masks have signed lanes with the same bit width as the operand.
        return Type::SimdOf(Type{TypeName("i" + std::to_string(receiver.m_Element->Bits()))}, receiver.m_Length);
    case Result::Bool:
        return Type{"bool"};
    case Result::U64:
        return Type{"u64"};
    case Result::Array:
        return Type::Array(*receiver.m_Element, receiver.m_Length);
    case Result::Void:
        return Type{"void"};
    case Result::Self:
        break;
    }
    return receiver;
}
// `Slice<T>` / `SliceMut<T>` of the lanes of `t` (spec SIMD rule 2 load /
// store).
auto SimdView(const Type& t, bool exclusive) -> Type
{
    return Type::Compose(exclusive ? Type::Form::MutableReference : Type::Form::SharedReference,
                         Type::Array(*t.m_Element, Type::k_Unsized));
}

} // namespace Agni
