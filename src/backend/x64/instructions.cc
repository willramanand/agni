#include "backend/x64/sink.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include "backend/x64/object.h"
#include "backend/x64/unsupported.h"
#include "lowering/builder.hpp"
#include "backend/x64/abi.h"
#include "backend/x64/bytes.h"
#include "backend/x64/function_ir.h"
#include "backend/x64/value_types.h"
#include <algorithm>
#include <limits>
#include <optional>
#include <string_view>
#include <iterator>
#include "lowering/sink.hpp"

namespace crux::x64 {

using lowering::AtomicOrder;
using lowering::AtomicRmw;
using lowering::BinOp;
using lowering::Callee;
using lowering::CastOp;
using lowering::FPred;
using lowering::IrType;
using lowering::IrTypeNode;
using lowering::Pred;
using lowering::Ref;

void FastX64Sink::open(const std::string&, IrType) {
        cur_.blocks.clear();
        cur_.block_map.clear();
        cur_block_ = GetOrCreateBlock("entry");
        cur_.blocks[cur_block_].begun = true;
        cur_dbg_line_ = 0;
        cur_dbg_col_ = 0;
    }

void FastX64Sink::close() {
        for (const auto& b : cur_.blocks) {
            if (!b.begun) {
                Unsupported("unbound basic block: " + b.name);
            }
        }
        funcs_.push_back(std::move(cur_));
        cur_ = FastFunc{};
        cur_block_ = 0;
    }

void FastX64Sink::begin(const std::string& label) {
        cur_block_ = GetOrCreateBlock(label);
        cur_.blocks[cur_block_].begun = true;
    }

Ref FastX64Sink::parameter(const std::string& name) {
        const auto it = cur_.param_map.find(name);
        if (it == cur_.param_map.end()) {
            Unsupported("unknown parameter: " + name);
        }
        return EncodeRef(it->second, 2);
    }

Ref FastX64Sink::frame_alloca(const std::string&, IrType type) {
        CheckSupportedType(types_, type);
        const uint32_t v = AddFnVal(ValKind::kAllocaPtr, type);
        return EncodeRef(v, 2);
    }

void FastX64Sink::frame_store(Ref value, IrType type, Ref dest) {
        CheckSupportedType(types_, type);
        cur_.frame_stores.emplace_back(value, dest);
        cur_.frame_store_types.push_back(type);
    }

Ref FastX64Sink::integer(IrType type, const std::string& digits) {
        CheckSupportedType(types_, type);
        const uint32_t v = AddFnVal(ValKind::kImmInt, type);
        auto& fv = cur_.vals[v];
        const auto [lo, hi] = ParseDecimalU128(digits, type->bits);
        fv.imm = lo;
        fv.imm_hi = hi;
        fv.is_const_int = true;
        if (digits == "0" || digits == "1") {
            fv.known_bool = (digits == "1");
        }
        return EncodeRef(v, 2);
    }

Ref FastX64Sink::floating(IrType type, const std::string& bits) {
        CheckSupportedType(types_, type);
        const uint32_t v = AddFnVal(ValKind::kImmFloat, type);
        cur_.vals[v].imm = ParseFloatBits(type, bits);
        return EncodeRef(v, 2);
    }

Ref FastX64Sink::poison(IrType type) {
        CheckSupportedType(types_, type);
        const uint32_t v = AddFnVal(ValKind::kPoison, type);
        return EncodeRef(v, 2);
    }

Ref FastX64Sink::boolean(bool value) {
        const uint32_t v = AddFnVal(ValKind::kImmInt, types_.i1());
        cur_.vals[v].imm = value ? 1ULL : 0ULL;
        cur_.vals[v].known_bool = value;
        cur_.vals[v].is_const_int = true;
        return EncodeRef(v, 2);
    }

std::optional<bool> FastX64Sink::known_bool(Ref value) const {
        if (IsFnRef(value)) {
            return cur_.vals[DecodeIdx(value)].known_bool;
        }
        return std::nullopt;
    }

Ref FastX64Sink::load(IrType type, Ref from) {
        return load_access(type, from, 0, false);
    }

void FastX64Sink::store(IrType type, Ref value, Ref dest) {
        store_access(type, value, dest, 0, false);
    }

Ref FastX64Sink::null_pointer() {
        return null_ptr_ref_;
    }

Ref FastX64Sink::load_access(IrType type, Ref from, unsigned, bool) {
        CheckSupportedType(types_, type);
        const uint32_t res = AddFnVal(ValKind::kSlot, type);
        FastInst inst;
        inst.kind = InstKind::kLoad;
        inst.result = res;
        inst.type = type;
        inst.a = from;
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

void FastX64Sink::store_access(IrType type, Ref value, Ref dest, unsigned, bool) {
        CheckSupportedType(types_, type);
        FastInst inst;
        inst.kind = InstKind::kStore;
        inst.type = type;
        inst.a = value;
        inst.b = dest;
        PushInst(std::move(inst));
    }

void FastX64Sink::CheckAtomicScalar(IrType type) {
        if (type->kind == IrTypeNode::Ptr) {
            return;
        }
        if (type->kind == IrTypeNode::Int &&
            (type->bits == 8 || type->bits == 16 || type->bits == 32 || type->bits == 64)) {
            return;
        }
        Unsupported("atomic on unsupported type -> LLVM fallback");
    }

Ref FastX64Sink::atomic_load(IrType type, Ref from, unsigned /*align*/, AtomicOrder order) {
        CheckAtomicScalar(type);
        const uint32_t res = AddFnVal(ValKind::kSlot, type);
        FastInst inst;
        inst.kind = InstKind::kAtomicLoad;
        inst.result = res;
        inst.type = type;
        inst.a = from;
        inst.op = static_cast<uint32_t>(order);
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

void FastX64Sink::atomic_store(IrType type, Ref value, Ref dest, unsigned /*align*/,
                      AtomicOrder order) {
        CheckAtomicScalar(type);
        FastInst inst;
        inst.kind = InstKind::kAtomicStore;
        inst.type = type;
        inst.a = value;
        inst.b = dest;
        inst.op = static_cast<uint32_t>(order);
        PushInst(std::move(inst));
    }

Ref FastX64Sink::atomic_rmw(AtomicRmw op, IrType type, Ref dest, Ref value, unsigned /*align*/,
                   AtomicOrder /*order*/) {
        CheckAtomicScalar(type);
        const uint32_t res = AddFnVal(ValKind::kSlot, type);
        FastInst inst;
        inst.kind = InstKind::kAtomicRmw;
        inst.result = res;
        inst.type = type;
        inst.a = dest;
        inst.b = value;
        inst.op = static_cast<uint32_t>(op);
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

Ref FastX64Sink::cmpxchg(IrType type, Ref dest, Ref expected, Ref desired, unsigned /*align*/,
                AtomicOrder /*success*/, AtomicOrder /*failure*/, bool /*weak*/) {
        CheckAtomicScalar(type);
        const IrType pair_ty = types_.literal({type, types_.i1()}, true);
        const uint32_t res = AddFnVal(ValKind::kSlot, pair_ty);
        FastInst inst;
        inst.kind = InstKind::kCmpXchg;
        inst.result = res;
        inst.type = pair_ty;
        inst.type2 = type;
        inst.a = dest;
        inst.b = expected;
        inst.c = desired;
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

void FastX64Sink::fence(AtomicOrder order, bool single_thread) {
        FastInst inst;
        inst.kind = InstKind::kFence;
        inst.op = static_cast<uint32_t>(order);
        inst.target1 = single_thread ? 1U : 0U;
        PushInst(std::move(inst));
    }

void FastX64Sink::black_box_barrier(Ref) {
        // At O0 with no optimization passes, values stay in memory slots; barrier is a no-op.
    }

Ref FastX64Sink::gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices,
            bool) {
        CheckSupportedType(types_, source);
        bool all_const = true;
        // GEP sign-extends indices, then scales and adds modulo the pointer width.
        // Even checked code can contain a constant GEP on the untaken side of a guard.
        uint64_t const_off = 0;
        IrType cur_ty = source;
        for (size_t i = 0; i < indices.size(); ++i) {
            const Ref idx_ref = indices[i].second;
            const bool is_ci = IsFnRef(idx_ref) && cur_.vals[DecodeIdx(idx_ref)].is_const_int;
            int64_t ci_val = 0;
            if (is_ci) {
                const auto& fv = cur_.vals[DecodeIdx(idx_ref)];
                const unsigned bits = fv.type->bits;
                if (bits == 64) {
                    ci_val = static_cast<int64_t>(fv.imm);
                } else if (bits == 32) {
                    ci_val = static_cast<int64_t>(static_cast<int32_t>(fv.imm));
                } else if (bits == 16) {
                    ci_val = static_cast<int64_t>(static_cast<int16_t>(fv.imm));
                } else if (bits == 8) {
                    const uint8_t u8 = static_cast<uint8_t>(fv.imm);
                    ci_val =
                        (u8 & 0x80U) ? (static_cast<int64_t>(u8) - 256) : static_cast<int64_t>(u8);
                } else if (bits == 1) {
                    ci_val = (fv.imm & 1ULL) ? -1LL : 0LL;
                } else {
                    Unsupported("unsupported GEP index width");
                }
            }
            if (i == 0) {
                if (is_ci) {
                    const_off += static_cast<uint64_t>(ci_val) * types_.alloc_size(cur_ty);
                } else {
                    all_const = false;
                }
            } else if (cur_ty->kind == IrTypeNode::Array) {
                cur_ty = cur_ty->element;
                if (is_ci) {
                    const_off += static_cast<uint64_t>(ci_val) * types_.alloc_size(cur_ty);
                } else {
                    all_const = false;
                }
            } else if (cur_ty->kind == IrTypeNode::Struct) {
                if (!is_ci || ci_val < 0) {
                    Unsupported("non-constant struct GEP index");
                }
                const auto fi = static_cast<size_t>(ci_val);
                const_off += PhysicalFieldOffset(types_, cur_ty, fi);
                cur_ty = (*types_.fields(cur_ty))[fi];
            } else {
                Unsupported("GEP into non-aggregate");
            }
        }

        // Fold constant GEPs on globals / null / folded GEPs (matching LlvmSink::folded).
        const bool const_base =
            IsModRef(base) || (IsFnRef(base) && cur_.vals[DecodeIdx(base)].folded_gep);
        if (all_const && const_base) {
            if (IsModRef(base)) {
                const auto& mv = mod_vals_[DecodeIdx(base)];
                if (mv.kind == ModVal::kNullPtr) {
                    const uint32_t v = AddFnVal(ValKind::kImmInt, types_.ptr());
                    cur_.vals[v].imm = const_off;
                    cur_.vals[v].folded_gep = true;
                    return EncodeRef(v, 2);
                }
                const uint32_t v = AddFnVal(ValKind::kGlobalAddr, types_.ptr());
                cur_.vals[v].sym = mv.symbol;
                cur_.vals[v].addend = static_cast<int64_t>(const_off);
                cur_.vals[v].folded_gep = true;
                return EncodeRef(v, 2);
            }
            const FnVal base_copy = cur_.vals[DecodeIdx(base)];
            if (base_copy.kind == ValKind::kGlobalAddr) {
                const uint32_t v = AddFnVal(ValKind::kGlobalAddr, types_.ptr());
                cur_.vals[v].sym = base_copy.sym;
                cur_.vals[v].addend =
                    static_cast<int64_t>(static_cast<uint64_t>(base_copy.addend) + const_off);
                cur_.vals[v].folded_gep = true;
                return EncodeRef(v, 2);
            }
            if (base_copy.kind == ValKind::kImmInt) {
                const uint32_t v = AddFnVal(ValKind::kImmInt, types_.ptr());
                cur_.vals[v].imm = base_copy.imm + const_off;
                cur_.vals[v].folded_gep = true;
                return EncodeRef(v, 2);
            }
        }

        const uint32_t res = AddFnVal(ValKind::kSlot, types_.ptr());
        FastInst inst;
        inst.kind = InstKind::kGep;
        inst.result = res;
        inst.type = types_.ptr();
        inst.type2 = source;
        inst.a = base;
        inst.gep_indices = indices;
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

bool FastX64Sink::folded(Ref value) const {
        if (IsFnRef(value)) {
            return cur_.vals[DecodeIdx(value)].folded_gep;
        }
        return false;
    }

Ref FastX64Sink::icmp(Pred pred, IrType type, Ref a, Ref b) {
        CheckSupportedType(types_, type);
        const uint32_t res = AddFnVal(ValKind::kSlot, types_.i1());
        FastInst inst;
        inst.kind = InstKind::kICmp;
        inst.result = res;
        inst.type = type;
        inst.a = a;
        inst.b = b;
        inst.op = static_cast<uint32_t>(pred);
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

Ref FastX64Sink::fcmp(FPred pred, IrType type, Ref a, Ref b) {
        CheckSupportedType(types_, type);
        const uint32_t res = AddFnVal(ValKind::kSlot, types_.i1());
        FastInst inst;
        inst.kind = InstKind::kFCmp;
        inst.result = res;
        inst.type = type;
        inst.a = a;
        inst.b = b;
        inst.op = static_cast<uint32_t>(pred);
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

Ref FastX64Sink::select(IrType type, Ref condition, Ref a, Ref b) {
        CheckSupportedType(types_, type);
        const uint32_t res = AddFnVal(ValKind::kSlot, type);
        FastInst inst;
        inst.kind = InstKind::kSelect;
        inst.result = res;
        inst.type = type;
        inst.a = condition;
        inst.b = a;
        inst.c = b;
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

Ref FastX64Sink::binary(BinOp op, IrType type, Ref a, Ref b) {
        CheckSupportedType(types_, type);
        const uint32_t res = AddFnVal(ValKind::kSlot, type);
        FastInst inst;
        inst.kind = InstKind::kBinary;
        inst.result = res;
        inst.type = type;
        inst.a = a;
        inst.b = b;
        inst.op = static_cast<uint32_t>(op);
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

Ref FastX64Sink::fneg(IrType type, Ref a) {
        CheckSupportedType(types_, type);
        const uint32_t res = AddFnVal(ValKind::kSlot, type);
        FastInst inst;
        inst.kind = InstKind::kFNeg;
        inst.result = res;
        inst.type = type;
        inst.a = a;
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

Ref FastX64Sink::cast(CastOp op, IrType from, Ref value, IrType to) {
        CheckSupportedType(types_, from);
        CheckSupportedType(types_, to);
        const uint32_t res = AddFnVal(ValKind::kSlot, to);
        FastInst inst;
        inst.kind = InstKind::kCast;
        inst.result = res;
        inst.type = to;
        inst.type2 = from;
        inst.a = value;
        inst.op = static_cast<uint32_t>(op);
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

Ref FastX64Sink::extract(IrType aggregate, Ref value, size_t index) {
        CheckSupportedType(types_, aggregate);
        const auto* fields = types_.fields(aggregate);
        if (!fields || index >= fields->size()) {
            Unsupported("invalid extract index");
        }
        const IrType elem_ty = (*fields)[index];
        const uint32_t res = AddFnVal(ValKind::kSlot, elem_ty);
        FastInst inst;
        inst.kind = InstKind::kExtract;
        inst.result = res;
        inst.type = elem_ty;
        inst.type2 = aggregate;
        inst.a = value;
        inst.op = static_cast<uint32_t>(index);
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

Ref FastX64Sink::insert(IrType aggregate, Ref value, IrType element_type, Ref element,
               size_t index) {
        CheckSupportedType(types_, aggregate);
        CheckSupportedType(types_, element_type);
        const uint32_t res = AddFnVal(ValKind::kSlot, aggregate);
        FastInst inst;
        inst.kind = InstKind::kInsert;
        inst.result = res;
        inst.type = aggregate;
        inst.type2 = element_type;
        inst.a = value;
        inst.c = element;
        inst.op = static_cast<uint32_t>(index);
        PushInst(std::move(inst));
        return EncodeRef(res, 2);
    }

Ref FastX64Sink::extract_element(IrType, Ref, Ref) {
        Unsupported("extract_element (SIMD) -> LLVM fallback");
    }

Ref FastX64Sink::insert_element(IrType, Ref, Ref, Ref) {
        Unsupported("insert_element (SIMD) -> LLVM fallback");
    }

Ref FastX64Sink::shuffle(IrType, Ref, Ref, IrType, const std::vector<uint32_t>&) {
        Unsupported("shuffle (SIMD) -> LLVM fallback");
    }

Ref FastX64Sink::phi(IrType type, const std::vector<std::pair<Ref, std::string>>& incoming) {
        CheckSupportedType(types_, type);
        const uint32_t res = AddFnVal(ValKind::kSlot, type);
        for (const auto& [src, label] : incoming) {
            const uint32_t pred = GetOrCreateBlock(label);
            const uint64_t edge_key = (static_cast<uint64_t>(pred) << 32U) | cur_block_;
            cur_.phi_copies[edge_key].push_back(PhiEdgeCopy{res, src, type});
        }
        return EncodeRef(res, 2);
    }

Ref FastX64Sink::call(const Callee& callee, const std::vector<Ref>& arguments, Ref sret) {
        const std::string sym = lowering::symbol_of(callee);
        if (sym.starts_with("llvm.")) {
            CheckSupportedIntrinsic(sym, callee);
        } else {
            (void)PlanReturnAbi(types_, callee);
            (void)PlanCallAbi(types_, callee, is_windows_);
        }
        const bool is_void = callee.result->kind == IrTypeNode::Void;
        const uint32_t res = is_void ? 0 : AddFnVal(ValKind::kSlot, callee.result);
        FastInst inst;
        inst.kind = InstKind::kCall;
        inst.result = res;
        inst.type = callee.result;
        inst.callee = callee;
        inst.args = arguments;
        inst.c = sret;
        PushInst(std::move(inst));
        return is_void ? Ref{} : EncodeRef(res, 2);
    }

Ref FastX64Sink::call_indirect(const Callee& signature, Ref target, const std::vector<Ref>& arguments,
                      Ref sret) {
        (void)PlanReturnAbi(types_, signature);
        (void)PlanCallAbi(types_, signature, is_windows_);
        const bool is_void = signature.result->kind == IrTypeNode::Void;
        const uint32_t res = is_void ? 0 : AddFnVal(ValKind::kSlot, signature.result);
        FastInst inst;
        inst.kind = InstKind::kCallIndirect;
        inst.result = res;
        inst.type = signature.result;
        inst.callee = signature;
        inst.a = target;
        inst.args = arguments;
        inst.c = sret;
        PushInst(std::move(inst));
        return is_void ? Ref{} : EncodeRef(res, 2);
    }

void FastX64Sink::br(const std::string& target) {
        FastInst inst;
        inst.kind = InstKind::kBr;
        inst.target1 = GetOrCreateBlock(target);
        PushInst(std::move(inst));
    }

void FastX64Sink::cond_br(Ref condition, const std::string& yes, const std::string& no) {
        FastInst inst;
        inst.kind = InstKind::kCondBr;
        inst.a = condition;
        inst.target1 = GetOrCreateBlock(yes);
        inst.target2 = GetOrCreateBlock(no);
        PushInst(std::move(inst));
    }

void FastX64Sink::cond_br_weighted(Ref condition, const std::string& yes, const std::string& no, uint32_t,
                          uint32_t) {
        cond_br(condition, yes, no);
    }

void FastX64Sink::switch_(IrType type, Ref value, const std::string& otherwise,
                 const std::vector<std::pair<Ref, std::string>>& cases) {
        CheckSupportedType(types_, type);
        FastInst inst;
        inst.kind = InstKind::kSwitch;
        inst.type = type;
        inst.a = value;
        inst.target1 = GetOrCreateBlock(otherwise);
        inst.switch_cases.reserve(cases.size());
        for (const auto& [val, label] : cases) {
            inst.switch_cases.emplace_back(val, GetOrCreateBlock(label));
        }
        PushInst(std::move(inst));
    }

void FastX64Sink::ret(IrType type, Ref value) {
        CheckSupportedType(types_, type);
        FastInst inst;
        inst.kind = InstKind::kRet;
        inst.type = type;
        inst.a = value;
        PushInst(std::move(inst));
    }

void FastX64Sink::ret_void() {
        FastInst inst;
        inst.kind = InstKind::kRetVoid;
        PushInst(std::move(inst));
    }

void FastX64Sink::unreachable() {
        FastInst inst;
        inst.kind = InstKind::kUnreachable;
        PushInst(std::move(inst));
    }

}  // namespace crux::x64
