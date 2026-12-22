#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace Agni
{

// A bodiless @runtime::builtin declaration is sealed to one implementation
// family. The registry slot is process-local and rebound after hydration.
enum class BuiltinFamily : uint8_t
{
    None,
    Memory,
    Atomic,
    Arch,
    Hint,
    Meta,
    Reflect
};

struct BuiltinRole
{
    BuiltinFamily m_Family;
    std::string_view m_Name;

    [[nodiscard]]
    constexpr auto Module() const -> std::string_view
    {
        switch (m_Family)
        {
        case BuiltinFamily::Memory:
            return "std.memory.core";
        case BuiltinFamily::Atomic:
            return "std.atomic";
        case BuiltinFamily::Arch:
            return "std.arch";
        case BuiltinFamily::Hint:
            return "std.hint";
        case BuiltinFamily::Meta:
            return "std.meta";
        case BuiltinFamily::Reflect:
            return "std.reflect";
        case BuiltinFamily::None:
            return {};
        }
        return {};
    }
};

inline constexpr auto k_BuiltinRoles = std::to_array<BuiltinRole>({
    {BuiltinFamily::Memory, "size_of"},
    {BuiltinFamily::Memory, "align_of"},
    {BuiltinFamily::Memory, "offset_of"},
    {BuiltinFamily::Memory, "bitcast"},
    {BuiltinFamily::Memory, "transmute"},
    {BuiltinFamily::Memory, "bytes_of"},
    {BuiltinFamily::Memory, "bytes_of_mut"},
    {BuiltinFamily::Memory, "zeroed"},
    {BuiltinFamily::Memory, "c_zeroed"},
    {BuiltinFamily::Memory, "read_from"},
    {BuiltinFamily::Memory, "forget"},
    {BuiltinFamily::Memory, "copy"},
    {BuiltinFamily::Memory, "copy_nonoverlapping"},
    {BuiltinFamily::Memory, "set_bytes"},
    {BuiltinFamily::Memory, "with_exposed_provenance"},
    {BuiltinFamily::Memory, "without_provenance"},
    {BuiltinFamily::Memory, "alloc"},
    {BuiltinFamily::Memory, "free"},
    {BuiltinFamily::Memory, "realloc"},
    {BuiltinFamily::Memory, "uninit_value"},
    {BuiltinFamily::Atomic, "fence"},
    {BuiltinFamily::Atomic, "compiler_fence"},
    {BuiltinFamily::Arch, "has_feature"},
    {BuiltinFamily::Hint, "black_box"},
    {BuiltinFamily::Hint, "spin_loop"},
    {BuiltinFamily::Meta, "of"},
    {BuiltinFamily::Meta, "fields"},
    {BuiltinFamily::Meta, "variants"},
    {BuiltinFamily::Meta, "enum_tag"},
    {BuiltinFamily::Meta, "has_hidden"},
    {BuiltinFamily::Meta, "annotation"},
    {BuiltinFamily::Meta, "has_annotation"},
    {BuiltinFamily::Meta, "Type.annotation"},
    {BuiltinFamily::Meta, "Type.has"},
    {BuiltinFamily::Meta, "Type.name"},
    {BuiltinFamily::Meta, "Field.name"},
    {BuiltinFamily::Meta, "Field.index"},
    {BuiltinFamily::Meta, "Field.offset"},
    {BuiltinFamily::Meta, "Field.annotation"},
    {BuiltinFamily::Meta, "Field.has"},
    {BuiltinFamily::Meta, "Field.is"},
    {BuiltinFamily::Meta, "Field.has_default"},
    {BuiltinFamily::Meta, "Field.default"},
    {BuiltinFamily::Meta, "Field.get"},
    {BuiltinFamily::Meta, "Field.get_mut"},
    {BuiltinFamily::Meta, "Field.get_if"},
    {BuiltinFamily::Meta, "Field.get_mut_if"},
    {BuiltinFamily::Meta, "Field.get_in"},
    {BuiltinFamily::Meta, "Field.get_mut_in"},
    {BuiltinFamily::Meta, "Field.get_if_in"},
    {BuiltinFamily::Meta, "Field.get_mut_if_in"},
    {BuiltinFamily::Meta, "Variant.name"},
    {BuiltinFamily::Meta, "Variant.tag"},
    {BuiltinFamily::Meta, "Variant.annotation"},
    {BuiltinFamily::Meta, "Variant.has"},
    {BuiltinFamily::Meta, "Variant.is"},
    {BuiltinFamily::Meta, "Variant.fields"},
    {BuiltinFamily::Meta, "methods"},
    {BuiltinFamily::Meta, "Method.name"},
    {BuiltinFamily::Meta, "Method.index"},
    {BuiltinFamily::Meta, "Method.arity"},
    {BuiltinFamily::Meta, "Method.has_receiver"},
    {BuiltinFamily::Meta, "Method.annotation"},
    {BuiltinFamily::Meta, "Method.has"},
    {BuiltinFamily::Meta, "Method.as_fn"},
    {BuiltinFamily::Meta, "Method.match_fn0"},
    {BuiltinFamily::Meta, "Method.match_fn1"},
    {BuiltinFamily::Meta, "Method.match_fn2"},
    {BuiltinFamily::Reflect, "reflect_descriptor"},
    {BuiltinFamily::Reflect, "reflect_kind"},
    {BuiltinFamily::Reflect, "reflect_field_annotation"},
    {BuiltinFamily::Reflect, "reflect_type_annotation"},
    {BuiltinFamily::Reflect, "reflect_variant_annotation"},
    {BuiltinFamily::Reflect, "layout_id"},
    {BuiltinFamily::Reflect, "fn_annotation"},
    {BuiltinFamily::Reflect, "type_id"},
    {BuiltinFamily::Reflect, "type_name"},
});

// LC5 structural capability bounds wired in checker Part 2 (including `NoDrop`
// replacing the name-keyed Arena.create cleanup special case).
enum class CapabilityContract : uint8_t
{
    Copy,
    Plain,
    Zeroable,
    Transfer,
    Share,
    ReloadSafe,
    Owned,
    NoDrop
};

struct CapabilityContractSpec
{
    CapabilityContract m_Kind;
    std::string_view m_Bound;
    bool m_Structural;
};

inline constexpr auto k_CapabilityContracts = std::to_array<CapabilityContractSpec>({
    {CapabilityContract::Copy, "Copy", true},
    {CapabilityContract::Plain, "Plain", true},
    {CapabilityContract::Zeroable, "Zeroable", true},
    {CapabilityContract::Transfer, "Transfer", true},
    {CapabilityContract::Share, "Share", true},
    {CapabilityContract::ReloadSafe, "ReloadSafe", true},
    {CapabilityContract::Owned, "Owned", true},
    {CapabilityContract::NoDrop, "NoDrop", true},
});

// This module declares no functions. Like the generated architecture rows,
// each operation is identified by the bound module and its row in this table.
inline constexpr std::string_view k_FastMathModule = "std.math.fast";
struct FastMathRole
{
    std::string_view m_Name;
    uint8_t m_Arity;
};
inline constexpr auto k_FastMathRoles = std::to_array<FastMathRole>({
    {"sin", 1},
    {"cos", 1},
    {"sin_cos", 1},
    {"tan", 1},
    {"atan", 1},
    {"atan2", 2},
    {"exp", 1},
    {"exp2", 1},
    {"ln", 1},
    {"log2", 1},
    {"pow", 2},
    {"rsqrt", 1},
    {"recip", 1},
});

} // namespace Agni
