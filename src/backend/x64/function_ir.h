#ifndef AGNI_SRC_BACKEND_X64_FUNCTION_IR_H_
#define AGNI_SRC_BACKEND_X64_FUNCTION_IR_H_

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "backend/x64/object.h"
#include "lowering/builder.hpp"

namespace crux::x64 {

// Per-function records owned by one sink. References encode indices, never
// pointers into vectors that can reallocate while recording instructions.

using lowering::AtomicOrder;
using lowering::AtomicRmw;
using lowering::BinOp;
using lowering::Callee;
using lowering::CastOp;
using lowering::FPred;
using lowering::IrType;
using lowering::Pred;
using lowering::Ref;

// Tagged Ref encoding (non-null):
//   tag 1: module value index (globals, null ptr, function addresses)
//   tag 2: function value index (params, allocas, constants, SSA results)
inline Ref EncodeRef(uint32_t idx, uintptr_t tag) {
    // NOLINTNEXTLINE(performance-no-int-to-ptr): tagged Ref
    return Ref{reinterpret_cast<const void*>((static_cast<uintptr_t>(idx) << 2U) | tag)};
}
inline bool IsModRef(Ref r) {
    return (reinterpret_cast<uintptr_t>(r.p) & 3U) == 1U;
}
inline bool IsFnRef(Ref r) {
    return (reinterpret_cast<uintptr_t>(r.p) & 3U) == 2U;
}
inline uint32_t DecodeIdx(Ref r) {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(r.p) >> 2U);
}

struct DbgLineEntry {
    uint32_t offset = 0;
    uint32_t line = 0;
    uint32_t col = 0;
};

struct ModVal {
    enum Kind : uint8_t { kNullPtr, kSymbolAddr } kind = kNullPtr;
    std::string symbol;
};

enum class ValKind : uint8_t {
    kSlot,       // value stored in stack frame at [rbp - rbp_off]
    kAllocaPtr,  // address of stack alloca at [rbp - rbp_off] (materialized via lea)
    kImmInt,     // compile-time integer constant
    kImmFloat,   // compile-time float/double bit pattern
    kPoison,     // undef/poison (0 bytes)
    kGlobalAddr, // symbol + constant byte addend
};

struct FnVal {
    ValKind kind = ValKind::kSlot;
    IrType type;
    int32_t rbp_off = 0; // positive offset below RBP -> [rbp - rbp_off]
    uint64_t imm = 0;
    uint64_t imm_hi = 0; // upper 64 bits for i128 ImmInt
    std::string sym;
    int64_t addend = 0;
    std::optional<bool> known_bool;
    bool folded_gep = false;
    bool is_const_int = false;
};

enum class InstKind : uint8_t {
    kLoad,
    kStore,
    kAtomicLoad,
    kAtomicStore,
    kAtomicRmw,
    kCmpXchg,
    kFence,
    kGep,
    kICmp,
    kFCmp,
    kSelect,
    kBinary,
    kFNeg,
    kCast,
    kExtract,
    kInsert,
    kCall,
    kCallIndirect,
    kBr,
    kCondBr,
    kSwitch,
    kRet,
    kRetVoid,
    kUnreachable,
};

struct FastInst {
    InstKind kind = InstKind::kUnreachable;
    uint32_t result = 0; // fn val index (0 = void)
    IrType type;
    IrType type2; // from-type for Cast, source-type for Gep, aggregate for Extract/Insert, elem for
                  // CmpXchg
    Ref a{};
    Ref b{};
    Ref c{};         // sret or select-false or insert-elem or cmpxchg-desired
    uint32_t op = 0; // Pred / FPred / BinOp / CastOp / AtomicOrder / AtomicRmw / field index
    Callee callee;
    std::vector<Ref> args;
    std::vector<std::pair<IrType, Ref>> gep_indices;
    uint32_t target1 = 0;
    uint32_t target2 = 0;
    std::vector<std::pair<Ref, uint32_t>> switch_cases;
    uint32_t dbg_line = 0;
    uint32_t dbg_col = 0;
};

struct PhiEdgeCopy {
    uint32_t dest_val = 0;
    Ref src{};
    IrType type;
};

struct FastBlock {
    std::string name;
    bool begun = false;
    std::vector<FastInst> insts;
};

// Moving maps can allocate on MSVC.
// NOLINTNEXTLINE(bugprone-exception-escape)
struct FastFunc {
    std::string name;
    ObjLinkage linkage = ObjLinkage::kLocal;
    Callee callee;
    std::vector<std::string> param_names;          // includes "%ret" first if callee.sret
    std::vector<uint32_t> param_vals;              // fn val index per param
    std::vector<std::pair<Ref, Ref>> frame_stores; // (val, dest)
    std::vector<IrType> frame_store_types;
    std::vector<FnVal> vals;
    std::vector<FastBlock> blocks;
    std::unordered_map<std::string, uint32_t> block_map;
    // Key: (pred_block << 32) | succ_block -> list of PHI copies on that edge
    std::map<uint64_t, std::vector<PhiEdgeCopy>> phi_copies;
    std::unordered_map<std::string, uint32_t> param_map;
    // Per-function debug info (--debug=lines)
    bool has_debug = false;
    bool is_artificial = false;
    uint32_t dbg_file_idx = 0;
    std::string dbg_name;
    uint32_t dbg_line = 0;
};

}  // namespace crux::x64

#endif  // AGNI_SRC_BACKEND_X64_FUNCTION_IR_H_
