// R6a.1 (spec 14, history.md#r6a-os-interop): the C calling convention for `extern C fn` /
// `export C fn`. Scalars and raw pointers are one register value each; this file adds the
// target's C extension attributes the way clang spells them (`clang -S -emit-llvm`): x86_64 SysV
// and Apple arm64 callers sign / zero extend 8- and 16-bit integers (`signext` / `zeroext`);
// Win64, AAPCS64 and Windows ARM64 do not. `_Bool` is `zeroext` on every x86_64 target and Apple
// arm64, plain on linux / windows arm64.
// A `c_bool` argument keeps the native `i8 zeroext` form: the same registers as clang's
// `i1 zeroext`, and its low byte is 0 / 1 by C's `_Bool` rule (read as bit 0, D-C2 twin).
// Agni's native ABI (abi.cpp signature) is untouched.
//
// R6a.6 records by value (`c struct` / `c union`) and `i128` / `u128` (CPass per element):
// - Win64 (MSVC x64, clang `WinX86_64ABIInfo`): a record of 1 / 2 / 4 / 8 bytes travels as one
//   `iN` (Coerce: its bytes loaded / stored as the integer, layout-agnostic so packed / bits /
//   aligned records follow H3's storage layout), any other size as a pointer to a caller copy
//   (Indirect, no byval); a result of another size goes through a leading sret pointer.
//   `__int128` parameters are Indirect (16-aligned copy); results come back in XMM0 as
//   `<2 x i64>` (Coerce).
// - SysV x64 (R6a.6b, psABI 3.2.3 as clang `X86_64ABIInfo` lowers it): each eightbyte of a
//   record of at most 16 bytes is classed INTEGER / SSE from the leaves it holds (merge: INTEGER
//   wins, unaligned field or > 16 bytes -> MEMORY), then typed like clang's
//   GetINTEGERTypeAtOffset / GetSSETypeAtOffset (`i64` / `ptr` / a small int with only padding
//   after it / `iN` up to the record's end; `double` / `float` / `<2 x float>`). MEMORY or not
//   enough free registers (6 INTEGER less a sret, 8 SSE) -> a `byval` stack copy, except an
//   eightbyte record once no INTEGER register is left (clang's `iN` on the stack). Results:
//   RAX / RDX / XMM0 / XMM1 as `{ lo, hi }`, MEMORY -> sret. `i128` stays the plain scalar, and
//   a record whose IR shape starts with one travels as that `i128`. A union's shape is its
//   best member plus `[N x i8]` padding, which types the second eightbyte (`i8`).
// - AArch64 (R6a.6c, AAPCS64 as clang `AArch64ABIInfo` lowers it; Apple arm64 and Windows ARM64
//   spell it alike for non-variadic calls): a homogeneous aggregate (HFA / HVA: 1-4 members of
//   one f16 / bf16 / f32 / f64 or 64 / 128-bit Simd base, no padding) travels as `[N x base]`
//   (linux adds `alignstack(8 | 16)`) and comes back as the literal `{ base.. }` (v0-v3). Other
//   records of <= 16 bytes: parameters `i64` / `[2 x i64]` (16-aligned: `i128`, an even x-register
//   pair), results `iN` of the record's bits / `[2 x i64]` / `i128`; only the record's own bytes
//   are read or written (CPass::bytes). Larger records: a pointer to a caller copy (x0-x7 or the
//   stack, no byval) and a result through sret (x8). Register exhaustion is the backend's.
// - Every other target: the checker refuses records by value (E0609).
#include "ir/RecordLayout.hpp"
#include "ir/DataLayout.hpp"
#include "lowering/Backend.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "Target.hpp"

#include <algorithm>
#include <cassert>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Lowering
{
namespace
{
enum class Eight : uint8_t
{
    None,
    Integer,
    Sse,
    Memory
};
auto Merge(Eight a, Eight b) -> Eight
{
    if (a == b || b == Eight::None)
    {
        return a;
    }
    if (a == Eight::None)
    {
        return b;
    }
    if (a == Eight::Memory || b == Eight::Memory)
    {
        return Eight::Memory;
    }
    return a == Eight::Integer || b == Eight::Integer ? Eight::Integer : Eight::Sse;
}
auto RoundUp(uint64_t value, uint64_t align) -> uint64_t
{
    return (value + align - 1) / align * align;
}
// One scalar of a record at bit `bit` (`bits` wide). `view` = inside the IR shape clang builds
// (a union keeps only its best-aligned, then largest member); a bitfield never types a part.
// `pad` = a byte of the `[N x i8]` tail clang appends to a union's IR shape when its best
// member is shorter than the union: it types a part but holds no user data and no class.
struct Leaf
{
    uint64_t m_Bit = 0, m_Bits = 0;
    class IrType m_Type;
    bool m_Fp = false, m_View = true, m_Bitfield = false, m_Pad = false;
};
// LLVM x86_64 datalayout: alloc size / ABI alignment of a coercion part.
auto PartSize(class IrType type) -> uint64_t
{
    if (type->m_Kind == IrTypeNode::Kind::Int)
    {
        return type->m_Bits <= 8 ? 1 : type->m_Bits <= 16 ? 2 : type->m_Bits <= 32 ? 4 : 8;
    }
    return type->m_Kind == IrTypeNode::Kind::Float ? 4 : 8;
}
} // namespace

auto Backend::ClassifyCPass(const Type& type, bool result, CRegisters* registers, CAggregateRule rule) -> struct CPass
{
    if (type.NullNiche())
    {
        // R6a.7 slice 2: the null niche, one pointer register like any C pointer.
        if (registers && !result && registers->m_Integer > 0)
        {
            --registers->m_Integer;
        }
        CPass out{CPass::Kind::Coerce, m_Types.Ptr(), 8};
        out.m_Nullable = true;
        return out;
    }
    if (!Memory(type))
    {
        if (rule == CAggregateRule::Win64 && type.Integer() && type.Bits() == 128)
        {
            if (result)
            {
                return {CPass::Kind::Coerce, m_Types.Vector(2, m_Types.I64()), 16};
            }
            return {CPass::Kind::Indirect, {}, 16};
        }
        return {};
    }
    const auto k_Layout = ComputeStorageLayout(m_Program, type);
    const uint64_t k_Size = k_Layout.m_Size;
    if (rule == CAggregateRule::SysV)
    {
        return SysvPass(type, result, registers);
    }
    if (rule == CAggregateRule::Aapcs64)
    {
        return Aapcs64Pass(type, result);
    }
    if (rule != CAggregateRule::Win64)
    {
        FailInternal("internal error: C record by value on a target without the rule");
        return {};
    }
    if (k_Size == 1 || k_Size == 2 || k_Size == 4 || k_Size == 8)
    {
        return {CPass::Kind::Coerce, m_Types.Integer(static_cast<unsigned>(k_Size * 8)), k_Layout.m_Align};
    }
    return {CPass::Kind::Indirect, {}, k_Layout.m_Align};
} auto Backend::SysvPass(const Type& type, bool result, CRegisters* registers) -> CPass
{
    const auto k_Layout = ComputeStorageLayout(m_Program, type);
    const uint64_t k_Size = k_Layout.m_Size;
    std::vector<Leaf> leaves;
    bool unaligned = false;
    std::function<void(const Type&, uint64_t, bool)> walk = [&](const Type& t, uint64_t at, bool view)
    {
        if (t.m_Form == Type::Form::Array)
        {
            const auto k_Element = ComputeStorageLayout(m_Program, *t.m_Element);
            unaligned = unaligned || at % k_Element.m_Align != 0;
            for (uint64_t i = 0; i < t.m_Length; ++i)
            {
                walk(*t.m_Element, at + i * k_Element.m_Size, view);
            }
            return;
        }
        if (t.Pointer() || t.FnPointer() || t.NullNiche())
        {
            leaves.push_back({at * 8, 64, m_Types.Ptr(), false, view});
            return;
        }
        const Structure* record = nullptr;
        if (t.m_Form == Type::Form::Named && !t.m_Args && m_Program.m_Structures)
        {
            const auto k_Found = m_Program.m_Structures->find(t.m_Name.Str());
            record = k_Found != m_Program.m_Structures->end() ? k_Found->second : nullptr;
        }
        if (record && record->m_Distinct)
        {
            walk(record->m_Fields.at(0).m_Type, at, view);
            return;
        }
        if (record && record->m_CLayout)
        {
            std::vector<StorageLayout> own;
            own.reserve(record->m_Fields.size());
            for (const auto& field : record->m_Fields)
            {
                own.push_back(Layout::FieldLayout(ComputeStorageLayout(m_Program, field.m_Type), *record, field,
                                                  *m_Program.m_Target));
            }
            if (record->m_CUnion)
            {
                // clang's union IR: the member of the largest alignment, then size (first wins).
                size_t best = 0;
                for (size_t i = 1; i < own.size(); ++i)
                {
                    const auto k_A = ComputeStorageLayout(m_Program, record->m_Fields[i].m_Type);
                    const auto k_B = ComputeStorageLayout(m_Program, record->m_Fields[best].m_Type);
                    if (k_A.m_Align > k_B.m_Align || (k_A.m_Align == k_B.m_Align && k_A.m_Size > k_B.m_Size))
                    {
                        best = i;
                    }
                }
                for (size_t i = 0; i < own.size(); ++i)
                {
                    walk(record->m_Fields[i].m_Type, at, view && i == best);
                }
                const uint64_t k_Whole = ComputeStorageLayout(m_Program, t).m_Size;
                for (uint64_t byte = own.empty() ? 0 : own[best].m_Size; byte < k_Whole; ++byte)
                {
                    leaves.push_back({(at + byte) * 8, 8, m_Types.I8(), false, view, false, true});
                }
                return;
            }
            if (Layout::HasBitfields(*record))
            {
                const auto k_Places = Layout::CStructPlaces(*record, own, *m_Program.m_Target);
                for (size_t i = 0; i < own.size(); ++i)
                {
                    const auto& place = k_Places.m_Fields[i];
                    const uint64_t k_Offset = at + place.m_ByteOffset;
                    if (place.m_BitWidth != 0)
                    {
                        leaves.push_back({k_Offset * 8 + place.m_BitOffset, place.m_BitWidth,
                                          m_Types.Integer(static_cast<unsigned>(place.m_BitWidth)), false, view, true});
                        continue;
                    }
                    unaligned = unaligned ||
                                k_Offset % ComputeStorageLayout(m_Program, record->m_Fields[i].m_Type).m_Align != 0;
                    walk(record->m_Fields[i].m_Type, k_Offset, view);
                }
                return;
            }
            uint64_t offset = 0;
            for (size_t i = 0; i < own.size(); ++i)
            {
                offset = RoundUp(offset, own[i].m_Align);
                const auto k_Natural = ComputeStorageLayout(m_Program, record->m_Fields[i].m_Type);
                unaligned = unaligned || (at + offset) % k_Natural.m_Align != 0;
                walk(record->m_Fields[i].m_Type, at + offset, view);
                offset += own[i].m_Size;
            }
            return;
        }
        if (t.m_Form == Type::Form::Named && t.Floating())
        {
            const bool k_Wide = t.Bits() == 64;
            leaves.push_back({at * 8, k_Wide ? 64U : 32U, k_Wide ? m_Types.F64() : m_Types.F32(), true, view});
            return;
        }
        if (t.m_Form == Type::Form::Named && t.Bits() != 0)
        {
            const auto k_Bits = static_cast<uint64_t>(ComputeStorageLayout(m_Program, t).m_Size * 8);
            leaves.push_back({at * 8, k_Bits, m_Types.Integer(static_cast<unsigned>(k_Bits)), false, view});
            return;
        }
        // Unreachable: the checker admits only scalars, pointers, arrays, c enums / distinct
        // and c records in a by-value C record (test_sysv_record_leaves_all_classed).
        assert(false && "C record field without a SysV class");
    };
    walk(type, 0, true);
    Eight lo = Eight::None;
    Eight hi = Eight::None;
    if (k_Size > 16 || unaligned)
    {
        lo = Eight::Memory;
    }
    else
    {
        for (const auto& leaf : leaves)
        {
            if (leaf.m_Pad)
            {
                continue;
            }
            const Eight k_Kind = leaf.m_Fp ? Eight::Sse : Eight::Integer;
            for (uint64_t e = leaf.m_Bit / 64; e <= (leaf.m_Bit + leaf.m_Bits - 1) / 64; ++e)
            {
                (e == 0 ? lo : hi) = Merge(e == 0 ? lo : hi, k_Kind);
            }
        }
    }
    const auto k_NoUserData = [&](uint64_t from, uint64_t to)
    {
        return std::none_of(leaves.begin(), leaves.end(),
                            [&](const Leaf& leaf)
                            {
                                return !leaf.m_Pad && leaf.m_Bit < to && leaf.m_Bit + leaf.m_Bits > from;
                            });
    };
    const auto k_LeafAt = [&](uint64_t bit, bool fp) -> const Leaf*
    {
        for (const auto& leaf : leaves)
        {
            if (leaf.m_View && !leaf.m_Bitfield && leaf.m_Fp == fp && leaf.m_Bit == bit)
            {
                return &leaf;
            }
        }
        return nullptr;
    };
    const auto k_IntegerPart = [&](uint64_t offset)
    {
        if (const auto* leaf = k_LeafAt(offset * 8, false))
        {
            if (leaf->m_Type == m_Types.Ptr() || leaf->m_Type == m_Types.I64())
            {
                return leaf->m_Type;
            }
            if ((leaf->m_Bits == 8 || leaf->m_Bits == 16 || leaf->m_Bits == 32) &&
                k_NoUserData(offset * 8 + leaf->m_Bits, offset * 8 + 64))
            {
                return leaf->m_Type;
            }
        }
        return m_Types.Integer(static_cast<unsigned>(std::min<uint64_t>(k_Size - offset, 8) * 8));
    };
    const auto k_SsePart = [&](uint64_t offset)
    {
        const auto* first = k_LeafAt(offset * 8, true);
        if (!first || first->m_Type == m_Types.F64())
        {
            return m_Types.F64();
        }
        const auto* second = k_Size - offset > 4 ? k_LeafAt(offset * 8 + 32, true) : nullptr;
        return second && second->m_Type == m_Types.F32() ? m_Types.Vector(2, m_Types.F32()) : m_Types.F32();
    };
    // Memory, or not enough registers: clang getIndirectResult (byval; an eightbyte record once
    // no INTEGER register is left travels as `iN` on the stack instead).
    const auto k_Indirect = [&]() -> CPass
    {
        if (result)
        {
            if (registers && registers->m_Integer > 0)
            {
                --registers->m_Integer; // the sret pointer
            }
            return {CPass::Kind::Indirect, {}, k_Layout.m_Align};
        }
        const uint64_t k_Align = std::max<uint64_t>(k_Layout.m_Align, 8);
        if (registers && registers->m_Integer == 0 && k_Align == 8 && k_Size <= 8)
        {
            return {CPass::Kind::Coerce, m_Types.Integer(static_cast<unsigned>(k_Size * 8)), k_Layout.m_Align};
        }
        CPass out{CPass::Kind::Indirect, {}, k_Align};
        out.m_Byval = true;
        return out;
    };
    if (lo == Eight::Memory || hi == Eight::Memory)
    {
        return k_Indirect();
    }
    // A zero-size record by value is E0609 on every target, and a sized record's first
    // eightbyte holds a leaf or padding bytes (test_sysv_record_leaves_all_classed).
    assert(lo != Eight::None && "SysV record with an empty first eightbyte");
    const unsigned k_NeedInt = (lo == Eight::Integer) + (hi == Eight::Integer);
    const unsigned k_NeedSse = (lo == Eight::Sse) + (hi == Eight::Sse);
    if (registers && !result && (registers->m_Integer < k_NeedInt || registers->m_Sse < k_NeedSse))
    {
        return k_Indirect();
    }
    if (registers && !result)
    {
        registers->m_Integer -= k_NeedInt;
        registers->m_Sse -= k_NeedSse;
    }
    CPass out{CPass::Kind::Coerce, lo == Eight::Integer ? k_IntegerPart(0) : k_SsePart(0), k_Layout.m_Align};
    // An `i128` at offset 0 of the IR shape (both eightbytes INTEGER): clang passes the record
    // as that one `i128` (RAX:RDX / two GPRs) instead of the `{ i64, i64 }` pair.
    if (const auto* wide = k_LeafAt(0, false);
        wide && wide->m_Bits == 128 && lo == Eight::Integer && hi == Eight::Integer)
    {
        out.m_Coerce = wide->m_Type;
        return out;
    }
    if (hi != Eight::None)
    {
        out.m_CoerceHi = hi == Eight::Integer ? k_IntegerPart(8) : k_SsePart(8);
        // GetX86_64ByValArgumentPair: the second part must start at byte 8.
        const uint64_t k_HiAlign = PartSize(out.m_CoerceHi); // = its ABI alignment
        if (RoundUp(PartSize(out.m_Coerce), k_HiAlign) != 8)
        {
            out.m_Coerce = out.m_Coerce->m_Kind == IrTypeNode::Kind::Float ? m_Types.F64() : m_Types.I64();
        }
    }
    return out;
}
auto Backend::FindHomogeneous(const Type& type, bool x86) -> std::optional<Backend::Homogeneous>
{
    // clang isHomogeneousAggregate: the first base fixes vector-ness and size; every leaf must
    // match both (so f16 + bf16 mix, the base type is the first). Members add up in a struct,
    // take the max in a union, multiply in an array; a record with padding is no aggregate.
    IrType base;
    uint64_t baseSize = 0;
    bool baseVector = false;
    std::vector<std::pair<uint64_t, IrType>> slots; // first leaf at each base-sized offset
    std::function<bool(const Type&, uint64_t, uint64_t&)> walk = [&](const Type& t, uint64_t at, uint64_t& members)
    {
        members = 0;
        if (t.m_Form == Type::Form::Array)
        {
            const auto k_Element = ComputeStorageLayout(m_Program, *t.m_Element);
            for (uint64_t i = 0; i < t.m_Length; ++i)
            {
                uint64_t one = 0;
                if (!walk(*t.m_Element, at + i * k_Element.m_Size, one))
                {
                    return false;
                }
                members += one;
            }
            return members > 0;
        }
        if (t.m_Form != Type::Form::Named)
        {
            return false;
        }
        const Structure* record = nullptr;
        if (!t.m_Args && m_Program.m_Structures)
        {
            const auto k_Found = m_Program.m_Structures->find(t.m_Name.Str());
            record = k_Found != m_Program.m_Structures->end() ? k_Found->second : nullptr;
        }
        if (record && record->m_Distinct)
        {
            return walk(record->m_Fields.at(0).m_Type, at, members);
        }
        if (record && record->m_CLayout)
        {
            if (Layout::HasBitfields(*record) || record->m_Fields.empty())
            {
                return false;
            }
            uint64_t offset = 0;
            for (const auto& field : record->m_Fields)
            {
                const auto k_Own = Layout::FieldLayout(ComputeStorageLayout(m_Program, field.m_Type), *record, field,
                                                       *m_Program.m_Target);
                uint64_t one = 0;
                offset = record->m_CUnion ? 0 : RoundUp(offset, k_Own.m_Align);
                if (!walk(field.m_Type, at + offset, one))
                {
                    return false;
                }
                members = record->m_CUnion ? std::max(members, one) : members + one;
                offset += k_Own.m_Size;
            }
            return baseSize * members == ComputeStorageLayout(m_Program, t).m_Size;
        }
        IrType leaf;
        const bool k_Vector = t.Simd();
        const uint64_t k_Bytes = ComputeStorageLayout(m_Program, t).m_Size;
        if (k_Vector && (x86 ? k_Bytes == 16 || k_Bytes == 32 || k_Bytes == 64 : k_Bytes == 8 || k_Bytes == 16))
        {
            leaf = Ir(t);
        }
        else if (!k_Vector && t.Floating())
        {
            leaf = t.m_Name == "f16"    ? m_Types.F16()
                   : t.m_Name == "bf16" ? m_Types.Bf16()
                   : t.m_Name == "f32"  ? m_Types.F32()
                                        : m_Types.F64();
        }
        else
        {
            return false;
        }
        if (!base)
        {
            base = leaf;
            baseSize = k_Bytes;
            baseVector = k_Vector;
        }
        else if (k_Vector != baseVector || k_Bytes != baseSize)
        {
            return false;
        }
        if (std::none_of(slots.begin(), slots.end(),
                         [&](const auto& s)
                         {
                             return s.first == at;
                         }))
        {
            slots.emplace_back(at, leaf);
        }
        members = 1;
        return true;
    };
    uint64_t members = 0;
    if (!walk(type, 0, members) || members < 1 || members > 4 || slots.size() != members)
    {
        return std::nullopt;
    }
    std::sort(slots.begin(), slots.end(),
              [](const auto& a, const auto& b)
              {
                  return a.first < b.first;
              });
    Homogeneous out{base, members, {}};
    out.m_Fields.reserve(slots.size());
    for (const auto& slot : slots)
    {
        out.m_Fields.push_back(slot.second);
    }
    return out;
}
auto Backend::Aapcs64Pass(const Type& type, bool result) -> CPass
{
    const auto k_Layout = ComputeStorageLayout(m_Program, type);
    const uint64_t k_Size = k_Layout.m_Size;
    if (const auto k_Found = FindHomogeneous(type, false))
    {
        if (result)
        {
            return {CPass::Kind::Coerce, m_Types.Literal(k_Found->m_Fields, true), k_Layout.m_Align};
        }
        CPass out{CPass::Kind::Coerce, m_Types.Array(k_Found->m_Members, k_Found->m_Base), k_Layout.m_Align};
        const std::string_view k_Os = m_Program.m_Target->m_Os;
        if (k_Os != "macos" && k_Os != "windows")
        {
            out.m_StackAlign = k_Layout.m_Align >= 16 ? 16 : 8; // AAPCS64 C.? NSAA rounding
        }
        return out;
    }
    if (k_Size > 16)
    {
        return {CPass::Kind::Indirect, {}, k_Layout.m_Align}; // caller copy / sret in x8
    }
    if (result && k_Size <= 8)
    {
        return {CPass::Kind::Coerce, m_Types.Integer(static_cast<unsigned>(k_Size * 8)), k_Layout.m_Align};
    }
    if (k_Layout.m_Align >= 16)
    {
        return {CPass::Kind::Coerce, m_Types.Integer(128), k_Layout.m_Align};
    }
    CPass out{CPass::Kind::Coerce, k_Size <= 8 ? m_Types.I64() : m_Types.Array(2, m_Types.I64()), k_Layout.m_Align};
    out.m_Bytes = k_Size == 8 || k_Size == 16 ? 0 : k_Size;
    return out;
}
// The Coerce value from the record bytes at `base` (CPass::bytes: only the record's own bytes,
// zero-extended into the wider AArch64 type).
auto Backend::CLoadCoerced(const CPass& how, const Value& base, unsigned align) -> Value
{
    if (how.m_Bytes == 0)
    {
        return m_Fn.RawLoad(how.m_Coerce, base, align, false);
    }
    const auto k_Tail = [&](const Value& at, uint64_t bytes)
    {
        const auto k_Part = m_Fn.RawLoad(m_Types.Integer(static_cast<unsigned>(bytes * 8)), at, align, false);
        return bytes == 8 ? k_Part : m_Fn.Cast(CastOp::Zext, k_Part, m_Types.I64());
    };
    if (how.m_Coerce->m_Kind == IrTypeNode::Kind::Int)
    {
        return k_Tail(base, how.m_Bytes);
    }
    auto pair = m_Fn.Poison(how.m_Coerce);
    pair = m_Fn.Insert(pair, m_Fn.RawLoad(m_Types.I64(), base, align, false), 0);
    return m_Fn.Insert(pair, k_Tail(CHighHalf(base), how.m_Bytes - 8), 1);
}
// Stores the Coerce value `value` as the record bytes at `base` (CPass::bytes: truncated).
void Backend::CStoreCoerced(const CPass& how, const Value& value, const Value& base, unsigned align)
{
    if (how.m_Bytes == 0)
    {
        m_Fn.RawStore(value, base, align, false);
        return;
    }
    const auto k_Tail = [&](const Value& part, const Value& at, uint64_t bytes)
    {
        m_Fn.RawStore(bytes == 8 ? part
                                 : m_Fn.Cast(CastOp::Trunc, part, m_Types.Integer(static_cast<unsigned>(bytes * 8))),
                      at, align, false);
    };
    if (how.m_Coerce->m_Kind == IrTypeNode::Kind::Int)
    {
        k_Tail(value, base, how.m_Bytes);
        return;
    }
    m_Fn.RawStore(m_Fn.Extract(value, 0), base, align, false);
    k_Tail(m_Fn.Extract(value, 1), CHighHalf(base), how.m_Bytes - 8);
}
// H6.1b vectorcall parameters (clang WinX86_64ABIInfo::computeInfo): the first pass gives each
// scalar float / double among the first six parameters one of six XMM registers and every HFA /
// HVA record a pointer to a caller copy; the second pass, in parameter order, moves each HFA /
// HVA into the XMM registers still free (`inreg` literal `{ base.. }`, one per member) while
// enough are left. Other records and `i128` keep the win64 rule.
auto Backend::VectorcallParams(const Function& f) -> std::vector<CPass>
{
    std::vector<CPass> out;
    unsigned freeSse = 6;
    for (size_t i = 0; i < f.m_Parameters.size(); ++i)
    {
        const auto& type = f.m_Parameters[i].m_Type;
        if (i < 6 && !Memory(type) && type.m_Form == Type::Form::Named && type.Floating())
        {
            --freeSse;
        }
        out.push_back(ClassifyCPass(type, false, nullptr, CAggregateRule::Win64));
    }
    for (size_t i = 0; i < f.m_Parameters.size(); ++i)
    {
        const auto& type = f.m_Parameters[i].m_Type;
        if (!Memory(type) || type.m_Form == Type::Form::Array)
        {
            continue;
        }
        const auto k_Found = FindHomogeneous(type, true);
        if (!k_Found)
        {
            continue;
        }
        const auto k_Align = ComputeStorageLayout(m_Program, type).m_Align;
        if (freeSse >= k_Found->m_Members)
        {
            freeSse -= static_cast<unsigned>(k_Found->m_Members);
            out[i] = {CPass::Kind::Coerce, m_Types.Literal(k_Found->m_Fields, true), k_Align};
            out[i].m_Inreg = true;
        }
        else
        {
            out[i] = {CPass::Kind::Indirect, {}, k_Align};
        }
    }
    return out;
}
auto Backend::CSignature(const Function& f) -> Callee
{
    const bool k_Extend = CExtendsSmallIntegers(*m_Program.m_Target, f.m_Abi);
    const auto k_Rule = ResolveCAggregateRule(*m_Program.m_Target, f.m_Abi);
    const bool k_ExtendBool = CBoolZeroext(*m_Program.m_Target);
    const auto k_Extension = [&](const Type& written)
    {
        // R6a.7 slice 3: a `c enum` (a distinct) extends as its representation.
        const Type* base = &written;
        for (size_t links = 0; links < 64 && base->m_Form == Type::Form::Named; ++links)
        {
            const auto k_Found = m_Program.m_Structures->find(base->m_Name);
            if (k_Found == m_Program.m_Structures->end() || !k_Found->second->m_Distinct)
            {
                break;
            }
            base = &k_Found->second->m_Fields[0].m_Type;
        }
        const Type& type = *base;
        Attributes attributes;
        if (type.m_Form == Type::Form::Named && type.m_Name == "bool")
        {
            if (k_ExtendBool)
            {
                attributes.m_Kinds.push_back(Attribute::ZeroExt);
            }
        }
        else if (k_Extend && type.Integer() && type.Bits() < 32)
        {
            attributes.m_Kinds.push_back(type.SignedInt() ? Attribute::SignExt : Attribute::ZeroExt);
        }
        return attributes;
    };
    // SysV: free argument registers, consumed in order (the sret pointer first).
    CRegisters free{6, 8};
    CRegisters* registers = k_Rule == CAggregateRule::SysV ? &free : nullptr;
    // H6.1b (clang WinX86_64ABIInfo, IsVectorCall): an HFA / HVA result comes back in XMM0-3
    // as its literal shape; parameters get theirs from vectorcall_params.
    const bool k_Vectorcall =
        f.m_Abi == Agni::Abi::VectorCall && std::string_view(m_Program.m_Target->m_Arch) == "x86_64";
    const auto k_ResultHfa = k_Vectorcall && Memory(f.m_Result) ? FindHomogeneous(f.m_Result, true) : std::nullopt;
    const auto k_Result = k_ResultHfa ? CPass{CPass::Kind::Coerce, m_Types.Literal(k_ResultHfa->m_Fields, true),
                                              ComputeStorageLayout(m_Program, f.m_Result).m_Align}
                                      : ClassifyCPass(f.m_Result, true, registers, k_Rule);
    const auto k_VectorParams = k_Vectorcall ? VectorcallParams(f) : std::vector<CPass>{};
    const auto k_ResultType = [&]()
    {
        if (k_Result.m_Kind == CPass::Kind::Indirect)
        {
            return m_Types.VoidType();
        }
        if (k_Result.m_Kind == CPass::Kind::Coerce)
        {
            return k_Result.m_CoerceHi ? m_Types.Literal({k_Result.m_Coerce, k_Result.m_CoerceHi}, true)
                                       : k_Result.m_Coerce;
        }
        return Ir(f.m_Result);
    };
    Callee callee{
        f.m_LinkName, k_ResultType(), {}, {}, k_Result.m_Kind == CPass::Kind::Indirect ? Ir(f.m_Result) : IrType()};
    if (k_Result.m_Kind == CPass::Kind::Scalar)
    {
        callee.m_ResultAttributes = k_Extension(f.m_Result);
    }
    callee.m_Foreign = f.m_CAbi == Function::CAbi::Extern;
    callee.m_CAbi = true;
    callee.m_CallConv = AbiCallConv(*m_Program.m_Target, f.m_Abi);
    callee.m_CResult = k_Result;
    if (k_Vectorcall)
    {
        uint64_t bytes = 0;
        for (const auto& p : f.m_Parameters)
        {
            bytes += RoundUp(ComputeStorageLayout(m_Program, p.m_Type).m_Size, 8);
        }
        callee.m_Symbol = "\x01" + f.m_LinkName + "@@" + std::to_string(bytes);
    }
    for (size_t index = 0; index < f.m_Parameters.size(); ++index)
    {
        const auto& p = f.m_Parameters[index];
        if (registers && !Memory(p.m_Type))
        {
            // A scalar takes one register of its class while any is left (`i128`: two).
            if (p.m_Type.m_Form == Type::Form::Named && p.m_Type.Floating())
            {
                free.m_Sse -= free.m_Sse > 0 ? 1 : 0;
            }
            else if (p.m_Type.Integer() && p.m_Type.Bits() == 128)
            {
                free.m_Integer -= free.m_Integer >= 2 ? 2 : 0;
            }
            else
            {
                free.m_Integer -= free.m_Integer > 0 ? 1 : 0;
            }
        }
        const auto k_How = k_Vectorcall ? k_VectorParams[index] : ClassifyCPass(p.m_Type, false, registers, k_Rule);
        callee.m_CParams.push_back(k_How);
        if (k_How.m_Kind == CPass::Kind::Coerce)
        {
            callee.m_Params.push_back(k_How.m_Coerce);
            callee.m_Pointees.emplace_back();
            callee.m_ParamAttributes.emplace_back();
            callee.m_ParamAttributes.back().m_StackAlign = k_How.m_StackAlign;
            if (k_How.m_Inreg)
            {
                callee.m_ParamAttributes.back().m_Kinds.push_back(Attribute::InReg);
            }
            if (k_How.m_CoerceHi)
            {
                callee.m_Params.push_back(k_How.m_CoerceHi);
                callee.m_Pointees.emplace_back();
                callee.m_ParamAttributes.emplace_back();
            }
            continue;
        }
        if (k_How.m_Kind == CPass::Kind::Indirect)
        {
            callee.m_Params.push_back(m_Types.Ptr());
            callee.m_Pointees.push_back(Ir(p.m_Type));
            Attributes attributes;
            if (k_How.m_Byval)
            {
                attributes.m_Byval = Ir(p.m_Type);
                attributes.m_ByvalAlign = k_How.m_Align;
            }
            callee.m_ParamAttributes.push_back(std::move(attributes));
            continue;
        }
        if (ClassifyPassing(p.m_Type) != Passing::Scalar)
        {
            FailInternal("internal error: C signature element is not a scalar");
            return callee;
        }
        const auto k_Type = Ir(p.m_Type);
        callee.m_Params.push_back(k_Type == m_Types.I1() ? m_Types.I8() : k_Type);
        callee.m_Pointees.emplace_back();
        callee.m_ParamAttributes.push_back(k_Extension(p.m_Type));
    }
    callee.m_Variadic = f.m_CVariadic;
    callee.m_Fixed = callee.m_Params.size();
    return callee;
}
// H9.1a: a variadic call's own signature: the declaration's params plus one per extra argument
// (promoted scalars, pointers, `T*?`; the checker's E0870 admits nothing else), no attributes:
// promoted types need no extension (clang emits none either).
auto Backend::CVariadicCall(const Callee& declared, const Expr& call, size_t firstExtra) -> Callee
{
    Callee out = declared;
    for (size_t i = firstExtra; i < call.m_Args.size(); ++i)
    {
        const auto& type = call.m_Args[i]->m_Type;
        const auto k_How = ClassifyCPass(type, false, nullptr, ResolveCAggregateRule(*m_Program.m_Target));
        out.m_CParams.push_back(k_How);
        out.m_Params.push_back(k_How.m_Kind == CPass::Kind::Coerce ? k_How.m_Coerce : Ir(type));
        out.m_Pointees.emplace_back();
        out.m_ParamAttributes.emplace_back();
    }
    return out;
}
auto Backend::CCallee(const Expr& call) -> const Callee*
{
    if (call.m_Kind == Expr::Kind::Call && call.m_DynSlot == Expr::k_FnPointerSlot && !call.m_Args.empty() &&
        call.m_Args[0]->m_Type.CFnPointer())
    {
        // R6a.7: a call through an `extern C fn(..)` pointer: the C signature of its type, with
        // a leading Scalar row for args[0] (the pointer operand) so c_params index call.args.
        const auto& pointer = call.m_Args[0]->m_Type;
        auto key = DisplayType(pointer);
        auto found = m_CPointerCallees.find(key);
        if (found == m_CPointerCallees.end())
        {
            Function shape;
            shape.m_CAbi = Function::CAbi::Export;
            shape.m_Abi = pointer.FnAbi();
            shape.m_LinkName = "cfnptr";
            shape.m_Result = *pointer.m_Element;
            for (const auto& type : *pointer.m_Params)
            {
                Agni::Parameter p{};
                p.m_Type = type;
                shape.m_Parameters.push_back(std::move(p));
            }
            shape.m_CVariadic = pointer.CVariadic();
            auto signature = CSignature(shape);
            signature.m_CParams.insert(signature.m_CParams.begin(), CPass{});
            found = m_CPointerCallees.emplace(std::move(key), std::move(signature)).first;
        }
        if (found->second.m_Variadic)
        {
            // H9.1a: a variadic call's own signature (its extra arguments differ per call), so
            // it is cached per call; args[0] is the pointer: extras start after it and the
            // fixed arguments.
            auto own = m_CVariadicCallees.find(&call);
            if (own == m_CVariadicCallees.end())
            {
                own =
                    m_CVariadicCallees.emplace(&call, CVariadicCall(found->second, call, pointer.m_Params->size() + 1))
                        .first;
            }
            return &own->second;
        }
        return &found->second;
    }
    if (call.m_DynSlot >= 0 || call.m_LinkName.Empty())
    {
        return nullptr;
    }
    const auto& callee = m_Module.LookupCallee(call.m_LinkName);
    if (callee.m_Variadic && call.m_Args.size() > callee.m_CParams.size())
    {
        auto found = m_CVariadicCallees.find(&call);
        if (found == m_CVariadicCallees.end())
        {
            found = m_CVariadicCallees.emplace(&call, CVariadicCall(callee, call, callee.m_CParams.size())).first;
        }
        return &found->second;
    }
    return callee.m_CAbi ? &callee : nullptr;
}
// The pointer to byte 8 of the record at `base` (a SysV second eightbyte).
auto Backend::CHighHalf(const Value& base) -> Value
{
    return m_Fn.PointerOffset(base, m_Types.I8(), m_Fn.Integer(m_Types.I64(), "8"), true);
}
// The C argument(s) from the caller copy `copy` (Coerce / Indirect) or the value in it (Scalar).
void Backend::CArguments(const CPass& how, const Addr& copy, std::vector<Arg>& out)
{
    if (how.m_Nullable)
    {
        out.emplace_back(CLoadResult(how, copy));
        return;
    }
    switch (how.m_Kind)
    {
    case CPass::Kind::Coerce:
    {
        const auto k_Base = copy.Value(m_Types);
        out.emplace_back(CLoadCoerced(how, k_Base, static_cast<unsigned>(how.m_Align)));
        if (how.m_CoerceHi)
        {
            out.emplace_back(m_Fn.RawLoad(how.m_CoerceHi, CHighHalf(k_Base),
                                          static_cast<unsigned>(std::min<uint64_t>(how.m_Align, 8)), false));
        }
        return;
    }
    case CPass::Kind::Indirect:
        out.emplace_back(copy, m_Types);
        return;
    case CPass::Kind::Scalar:
        break;
    }
    const auto k_Value = m_Fn.Load(copy);
    out.emplace_back(k_Value.m_Type == m_Types.I1() ? WidenBool(k_Value) : k_Value);
}
// Stores the Coerce part(s) `lo` (and `hi`) into `dest` (the record's bytes).
void Backend::CStoreParts(const CPass& how, const Value& lo, const Value* hi, const Addr& dest)
{
    if (how.m_Nullable)
    {
        // C pointer -> `T*?`: the same word (H4.2c null niche, D889).
        m_Fn.Store(lo, dest);
        return;
    }
    const auto k_Align = dest.m_Align != 0 && dest.m_Align < how.m_Align ? dest.m_Align : how.m_Align;
    const auto k_Base = dest.Value(m_Types);
    CStoreCoerced(how, lo, k_Base, static_cast<unsigned>(k_Align));
    if (hi)
    {
        m_Fn.RawStore(*hi, CHighHalf(k_Base), static_cast<unsigned>(std::min<uint64_t>(k_Align, 8)), false);
    }
}
// Stores a Coerce result `value` (`{ lo, hi }` for two eightbytes) into `dest`.
void Backend::CStoreResult(const CPass& how, const Value& value, const Addr& dest)
{
    if (how.m_CoerceHi)
    {
        const auto k_Hi = m_Fn.Extract(value, 1);
        CStoreParts(how, m_Fn.Extract(value, 0), &k_Hi, dest);
        return;
    }
    CStoreParts(how, value, nullptr, dest);
}
// The Coerce result read back from `slot` (`{ lo, hi }` for two eightbytes).
auto Backend::CLoadResult(const CPass& how, const Addr& slot) -> Value
{
    if (how.m_Nullable)
    {
        // `T*?` -> C pointer: the same word (H4.2c null niche, D889).
        return m_Fn.Load(slot);
    }
    const auto k_Base = slot.Value(m_Types);
    auto lo = CLoadCoerced(how, k_Base, static_cast<unsigned>(how.m_Align));
    if (!how.m_CoerceHi)
    {
        return lo;
    }
    const auto k_Hi = m_Fn.RawLoad(how.m_CoerceHi, CHighHalf(k_Base),
                                   static_cast<unsigned>(std::min<uint64_t>(how.m_Align, 8)), false);
    auto pair = m_Fn.Poison(m_Types.Literal({how.m_Coerce, how.m_CoerceHi}, true));
    pair = m_Fn.Insert(pair, lo, 0);
    return m_Fn.Insert(pair, k_Hi, 1);
}
} // namespace Agni::Lowering
