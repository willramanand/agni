#pragma once

#include <bit>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "backend/x64/Object.hpp"
#include "ir/Builder.hpp"

namespace Agni::X64
{

// Per-function records owned by one sink. References encode indices, never
// pointers into vectors that can reallocate while recording instructions.

using Lowering::Callee;
using Lowering::IrType;
using Lowering::Ref;

// Tagged Ref encoding (non-null):
//   tag 1: module value index (globals, null ptr, function addresses)
//   tag 2: function value index (params, allocas, constants, SSA results)
static_assert(sizeof(uintptr_t) == sizeof(const void*));

inline auto EncodeRef(uint32_t idx, uintptr_t tag) -> Ref
{
    const auto k_Bits = (static_cast<uintptr_t>(idx) << 2U) | tag;
    return Ref{std::bit_cast<const void*>(k_Bits)};
}
inline auto IsModRef(Ref r) -> bool
{
    return (std::bit_cast<uintptr_t>(r.m_P) & 3U) == 1U;
}
inline auto IsFnRef(Ref r) -> bool
{
    return (std::bit_cast<uintptr_t>(r.m_P) & 3U) == 2U;
}
inline auto DecodeIdx(Ref r) -> uint32_t
{
    return static_cast<uint32_t>(std::bit_cast<uintptr_t>(r.m_P) >> 2U);
}

struct DbgLineEntry
{
    uint32_t m_Offset = 0;
    uint32_t m_Line = 0;
    uint32_t m_Col = 0;
};

struct ModVal
{
    enum class Kind : uint8_t
    {
        NullPtr,
        SymbolAddr
    } m_Kind = Kind::NullPtr;
    std::string m_Symbol;
};

enum class ValKind : uint8_t
{
    Slot,       // value stored in stack frame at [rbp - rbp_off]
    AllocaPtr,  // address of stack alloca at [rbp - rbp_off] (materialized via
                // lea)
    ImmInt,     // compile-time integer constant
    ImmFloat,   // compile-time float/double bit pattern
    Poison,     // undef/poison (0 bytes)
    GlobalAddr, // symbol + constant byte addend
};

struct FnVal
{
    ValKind m_Kind = ValKind::Slot;
    IrType m_Type;
    int32_t m_RbpOff = 0; // positive offset below RBP -> [rbp - rbp_off]
    uint64_t m_Imm = 0;
    uint64_t m_ImmHi = 0; // upper 64 bits for i128 ImmInt
    std::string m_Sym;
    int64_t m_Addend = 0;
    std::optional<bool> m_KnownBool;
    bool m_FoldedGep = false;
    bool m_IsConstInt = false;
};

enum class InstKind : uint8_t
{
    Load,
    Store,
    AtomicLoad,
    AtomicStore,
    AtomicRmw,
    CmpXchg,
    Fence,
    SpinLoop,
    Gep,
    ICmp,
    FCmp,
    Select,
    Binary,
    FNeg,
    Cast,
    Extract,
    Insert,
    Call,
    CallIndirect,
    Br,
    CondBr,
    Switch,
    Ret,
    RetVoid,
    Unreachable,
};

struct FastInst
{
    InstKind m_Kind = InstKind::Unreachable;
    uint32_t m_Result = 0; // fn val index (0 = void)
    IrType m_Type;
    IrType m_Type2; // from-type for Cast, source-type for Gep, aggregate for
                    // Extract/Insert, elem for CmpXchg
    Ref m_A{};
    Ref m_B{};
    Ref m_C{};         // sret or select-false or insert-elem or cmpxchg-desired
    uint32_t m_Op = 0; // Pred / FPred / BinOp / CastOp / AtomicOrder / AtomicRmw /
                       // field index
    Callee m_Callee;
    std::vector<Ref> m_Args;
    std::vector<std::pair<IrType, Ref>> m_GepIndices;
    uint32_t m_Target1 = 0;
    uint32_t m_Target2 = 0;
    std::vector<std::pair<Ref, uint32_t>> m_SwitchCases;
    uint32_t m_DbgLine = 0;
    uint32_t m_DbgCol = 0;
};

struct PhiEdgeCopy
{
    uint32_t m_DestVal = 0;
    Ref m_Src{};
    IrType m_Type;
};

struct FastBlock
{
    std::string m_Name;
    bool m_Begun = false;
    std::vector<FastInst> m_Insts;
};

// Moving maps can allocate on MSVC.
// NOLINTNEXTLINE(bugprone-exception-escape)
struct FastFunc
{
    std::string m_Name;
    ObjLinkage m_Linkage = ObjLinkage::Local;
    Callee m_Callee;
    std::vector<std::string> m_ParamNames;          // includes "%ret" first if callee.sret
    std::vector<uint32_t> m_ParamVals;              // fn val index per param
    std::vector<std::pair<Ref, Ref>> m_FrameStores; // (val, dest)
    std::vector<IrType> m_FrameStoreTypes;
    std::vector<FnVal> m_Vals;
    std::vector<FastBlock> m_Blocks;
    std::unordered_map<std::string, uint32_t> m_BlockMap;
    // Key: (pred_block << 32) | succ_block -> list of PHI copies on that edge
    std::map<uint64_t, std::vector<PhiEdgeCopy>> m_PhiCopies;
    std::unordered_map<std::string, uint32_t> m_ParamMap;
    // Per-function debug info (--debug=lines)
    bool m_HasDebug = false;
    bool m_IsArtificial = false;
    uint32_t m_DbgFileIdx = 0;
    std::string m_DbgName;
    uint32_t m_DbgLine = 0;
};

} // namespace Agni::X64
