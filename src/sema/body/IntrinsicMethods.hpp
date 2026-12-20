#pragma once

#include <cstdint>
#include <string_view>

#include "model/Type.hpp"

namespace Agni
{

// Method descriptors have static lifetime and borrow no program or AST data.
// Checkers retain one descriptor from receiver inference through validation.
struct IntegerMethod
{
    enum class Result : uint8_t
    {
        Self,
        U32,
        Bool,
        Bytes
    };
    std::string_view m_Name;
    Result m_Result;
    bool m_Count;
    bool m_UnsignedOnly;

    void RegisterHint(const Type& receiver) const;
    [[nodiscard]]
    auto ResultType(Type receiver) const -> Type;
};

auto IsIntegerReceiver(const Type& receiver) -> bool;
auto FindIntegerMethod(std::string_view name) -> const IntegerMethod*;
auto IntegerBytesType(const Type& receiver) -> Type;

struct FloatMethod
{
    enum class Args : uint8_t
    {
        None,
        Same,
        SameTwo,
        I32
    };
    std::string_view m_Name;
    Args m_Args;
    // The checker registers a nominal tuple only outside navigation.
    bool m_ReturnsPair = false;
};

auto FindFloatMethod(const Type& receiver, std::string_view name) -> const FloatMethod*;

struct SimdMethod
{
    enum class Result : uint8_t
    {
        Self,
        Lane,
        Mask,
        Bool,
        Array,
        Void
    };
    std::string_view m_Name;
    Result m_Result;
    // Per-lane floating math accepts zero or one additional vector.
    int m_LaneMathArgs = -1;
    void RegisterHint(const Type& receiver) const;

    // Shuffle width and select operand types are refined after validation.
    [[nodiscard]]
    auto ResultType(Type receiver) const -> Type;
};

auto FindSimdMethod(const Type& receiver, std::string_view name) -> const SimdMethod*;
auto SimdView(const Type& receiver, bool exclusive) -> Type;

} // namespace Agni
