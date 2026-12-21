#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Agni
{

// Generated intrinsics have no individual source declarations. Each table
// belongs to exactly one shipped module, including the empty NEON namespace.
struct ArchModule
{
    std::string_view m_Path;
    std::string_view m_Arch;
};
inline constexpr auto k_ArchModules = std::to_array<ArchModule>({
    {"std.arch.x86_64", "x86_64"},
    {"std.arch.aarch64", "aarch64"},
});

// The x86 rows use nominal vector types. Match their ABI even in a partial
// editor buffer before accepting one of these declarations as a row operand.
struct ArchVector
{
    std::string_view m_Name;
    std::string_view m_Repr;
};
inline constexpr auto k_ArchVectors = std::to_array<ArchVector>({
    {"M128", "f32x4"},
    {"M128d", "f64x2"},
    {"M128i", "i64x2"},
    {"M256", "f32x8"},
    {"M256d", "f64x4"},
    {"M256i", "i64x4"},
    {"M512", "f32x16"},
    {"M512d", "f64x8"},
    {"M512i", "i64x8"},
});

// H7.5 (D-H7.7): one vendor intrinsic of `std::arch::x86_64`, a row of the table
// scripts/gen_arch_intrinsics.py generates from the pinned clang (target/arch_intrinsics.inc).
// Lists are comma-joined; `body` is clang's -O1 IR, one instruction per line, `%0..` = the
// parameters in order (the subset lowering/arch.cpp replays).
struct ArchIntrinsic
{
    std::string_view m_Arch; // the vendor module: "x86_64", "aarch64"
    std::string_view m_Name;
    std::string_view m_Features; // `__target__` names: "sse2", "avx512f,avx512vl"
    std::string_view m_Result;   // Crux spelling: "M128", "i32", "void"
    std::string_view m_Params;   // Crux spellings: "M128,const f32*"
    std::string_view m_IrResult; // "<4 x float>"
    std::string_view m_IrParams; // "<4 x float>,ptr"
    std::string_view m_Body;
    // H7.5 slice 4 (D-C395): a macro intrinsic with an immediate operand. `imm` = its index in
    // `params` (absent from `ir_params`); `body` = templates separated by a blank line;
    // `values` = one `;`-joined entry per value from `imm_lo`: "" refused, "t" / "t:h0,h1"
    // (template t, `$v` = the value, `$k` = hole k). -1 = no immediate.
    int m_Imm = -1;
    long long m_ImmLo = 0;
    std::string_view m_Values;
};

// The row named `name` of the vendor module `arch` ("x86_64", "aarch64"), else null.
auto FindArchIntrinsic(std::string_view arch, std::string_view name) -> const ArchIntrinsic*;
// The IR body of `row` for immediate `value` (the row's body when it takes none), else
// nullopt (clang refuses the value: E0852).
auto ArchImmediateBody(const ArchIntrinsic& row, long long value) -> std::optional<std::string>;
// "" when `row` is well formed, else what is wrong (an immediate row's template index / hole
// out of range, no accepted value): the generated tables are checked whole (ctest arch-table).
auto ArchRowProblem(const ArchIntrinsic& row) -> std::string;
// The values an immediate row accepts, as text: "0..255", "4, 8..11".
auto ArchImmediateValues(const ArchIntrinsic& row) -> std::string;
// Every row of `arch` (doc / LSP listing, tests).
auto ArchIntrinsics(std::string_view arch) -> const std::vector<const ArchIntrinsic*>&;
// `a,b,c` -> {a, b, c}; splits only at top-level commas (none inside `<..>`), empty -> {}.
auto SplitArchList(std::string_view list) -> std::vector<std::string_view>;

} // namespace Agni
