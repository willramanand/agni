#pragma once

#include <array>
#include <string_view>

namespace Agni
{

// H4.2 (history.md#memory-model B, D-H4.3): the compiler-provided `Atomic<T>` methods (each also as
// `<name>_explicit` taking `orders` constant `MemoryOrder`s after the values).
// `parameters` / `result` = the signature after the name (`(<parameters>)`
// then `result`); `values` = value arguments after the receiver; `integer_only` = no bool /
// pointer `T`; `bitwise` = bool allowed (and / or / xor).
struct AtomicOperation
{
    std::string_view m_Name;
    std::string_view m_Parameters, m_Result;
    unsigned m_Values, m_Orders;
    bool m_IntegerOnly, m_Bitwise;
};

inline constexpr std::array<AtomicOperation, 13> k_AtomicMethods = {{
    {"load", "self: &Self", ": T", 0, 1, false, false},
    {"store", "self: &Self, value: T", "", 1, 1, false, false},
    {"swap", "self: &Self, value: T", ": T", 1, 1, false, false},
    {"compare_exchange", "self: &Self, expected: T, desired: T", ": T fails T", 2, 2, false, false},
    {"compare_exchange_weak", "self: &Self, expected: T, desired: T", ": T fails T", 2, 2, false, false},
    {"fetch_add_wrapping", "self: &Self, value: T", ": T", 1, 1, true, false},
    {"fetch_sub_wrapping", "self: &Self, value: T", ": T", 1, 1, true, false},
    {"fetch_and", "self: &Self, value: T", ": T", 1, 1, true, true},
    {"fetch_or", "self: &Self, value: T", ": T", 1, 1, true, true},
    {"fetch_xor", "self: &Self, value: T", ": T", 1, 1, true, true},
    {"fetch_nand", "self: &Self, value: T", ": T", 1, 1, true, false},
    {"fetch_min", "self: &Self, value: T", ": T", 1, 1, true, false},
    {"fetch_max", "self: &Self, value: T", ": T", 1, 1, true, false},
}};

// D-H4.5: which ops an `Atomic<T>` has for its `T`: integers all; bool load / store / swap /
// compare_exchange + and / or / xor; pointers load / store / swap / compare_exchange. One rule
// for the checker (E0102) and the LSP member list.
inline constexpr auto AtomicMethodAllowed(const AtomicOperation& op, bool pointer, bool flag) -> bool
{
    return !op.m_IntegerOnly || !(pointer || flag) || (flag && op.m_Bitwise);
}

// The table row for `name` (`load`, `load_explicit`, ..), or null; `is_explicit` tells which.
inline constexpr auto FindAtomicMethod(std::string_view name, bool& isExplicit) -> const AtomicOperation*
{
    constexpr std::string_view k_Suffix = "_explicit";
    isExplicit = name.ends_with(k_Suffix);
    if (isExplicit)
    {
        name.remove_suffix(k_Suffix.size());
    }
    for (const auto& op : k_AtomicMethods)
    {
        if (op.m_Name == name)
        {
            return &op;
        }
    }
    return nullptr;
}

} // namespace Agni
