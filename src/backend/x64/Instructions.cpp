#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "backend/x64/Abi.hpp"
#include "backend/x64/FunctionIr.hpp"
#include "backend/x64/Sink.hpp"
#include "backend/x64/ValueTypes.hpp"
#include "ir/Builder.hpp"

namespace Agni::X64
{

using Lowering::AtomicOrder;
using Lowering::AtomicRmw;
using Lowering::BinOp;
using Lowering::Callee;
using Lowering::CastOp;
using Lowering::FPred;
using Lowering::IrType;
using Lowering::IrTypeNode;
using Lowering::Pred;
using Lowering::Ref;

void FastX64Sink::Open(const std::string&, IrType)
{
    m_Cur.m_Blocks.clear();
    m_Cur.m_BlockMap.clear();
    m_CurBlock = GetOrCreateBlock("entry");
    m_Cur.m_Blocks[m_CurBlock].m_Begun = true;
    m_CurDbgLine = 0;
    m_CurDbgCol = 0;
}

void FastX64Sink::Close()
{
    for (const auto& b : m_Cur.m_Blocks)
    {
        if (!b.m_Begun)
        {
            FailUnsupported("unbound basic block: " + b.m_Name);
            return;
        }
    }
    m_Funcs.push_back(std::move(m_Cur));
    m_Cur = FastFunc{};
    m_CurBlock = 0;
}

void FastX64Sink::begin(const std::string& label)
{
    m_CurBlock = GetOrCreateBlock(label);
    m_Cur.m_Blocks[m_CurBlock].m_Begun = true;
}

auto FastX64Sink::ParamRef(const std::string& name) -> Ref
{
    const auto k_It = m_Cur.m_ParamMap.find(name);
    if (k_It == m_Cur.m_ParamMap.end())
    {
        FailUnsupported("unknown parameter: " + name);
        return {};
    }
    return EncodeRef(k_It->second, 2);
}

auto FastX64Sink::FrameAlloca(const std::string&, IrType type) -> Ref
{
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    const uint32_t k_V = AddFnVal(ValKind::AllocaPtr, type);
    return EncodeRef(k_V, 2);
}

void FastX64Sink::FrameStore(Ref value, IrType type, Ref dest)
{
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return;
    }
    m_Cur.m_FrameStores.emplace_back(value, dest);
    m_Cur.m_FrameStoreTypes.push_back(type);
}

auto FastX64Sink::Integer(IrType type, const std::string& digits) -> Ref
{
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    const auto k_Parsed = ParseDecimalU128(digits, type->m_Bits);
    if (!k_Parsed)
    {
        FailUnsupported(k_Parsed.error());
        return {};
    }
    const uint32_t k_V = AddFnVal(ValKind::ImmInt, type);
    auto& fv = m_Cur.m_Vals[k_V];
    const auto [k_Lo, k_Hi] = *k_Parsed;
    fv.m_Imm = k_Lo;
    fv.m_ImmHi = k_Hi;
    fv.m_IsConstInt = true;
    if (digits == "0" || digits == "1")
    {
        fv.m_KnownBool = (digits == "1");
    }
    return EncodeRef(k_V, 2);
}

auto FastX64Sink::Floating(IrType type, const std::string& bits) -> Ref
{
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    const auto k_Parsed = ParseFloatBits(type, bits);
    if (!k_Parsed)
    {
        FailUnsupported(k_Parsed.error());
        return {};
    }
    const uint32_t k_V = AddFnVal(ValKind::ImmFloat, type);
    m_Cur.m_Vals[k_V].m_Imm = *k_Parsed;
    return EncodeRef(k_V, 2);
}

auto FastX64Sink::Poison(IrType type) -> Ref
{
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    const uint32_t k_V = AddFnVal(ValKind::Poison, type);
    return EncodeRef(k_V, 2);
}

auto FastX64Sink::Boolean(bool value) -> Ref
{
    const uint32_t k_V = AddFnVal(ValKind::ImmInt, m_Types.I1());
    m_Cur.m_Vals[k_V].m_Imm = value ? 1ULL : 0ULL;
    m_Cur.m_Vals[k_V].m_KnownBool = value;
    m_Cur.m_Vals[k_V].m_IsConstInt = true;
    return EncodeRef(k_V, 2);
}

auto FastX64Sink::KnownBool(Ref value) const -> std::optional<bool>
{
    if (IsFnRef(value))
    {
        return m_Cur.m_Vals[DecodeIdx(value)].m_KnownBool;
    }
    return std::nullopt;
}

auto FastX64Sink::Load(IrType type, Ref from) -> Ref
{
    return LoadAccess(type, from, 0, false);
}

void FastX64Sink::Store(IrType type, Ref value, Ref dest)
{
    StoreAccess(type, value, dest, 0, false);
}

auto FastX64Sink::NullPointer() -> Ref
{
    return m_NullPtrRef;
}

auto FastX64Sink::LoadAccess(IrType type, Ref from, unsigned, bool) -> Ref
{
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    const uint32_t k_Res = AddFnVal(ValKind::Slot, type);
    FastInst inst;
    inst.m_Kind = InstKind::Load;
    inst.m_Result = k_Res;
    inst.m_Type = type;
    inst.m_A = from;
    PushInst(std::move(inst));
    return EncodeRef(k_Res, 2);
}

void FastX64Sink::StoreAccess(IrType type, Ref value, Ref dest, unsigned, bool)
{
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return;
    }
    FastInst inst;
    inst.m_Kind = InstKind::Store;
    inst.m_Type = type;
    inst.m_A = value;
    inst.m_B = dest;
    PushInst(std::move(inst));
}

auto FastX64Sink::CheckAtomicScalar(IrType type) -> bool
{
    if (type->m_Kind == IrTypeNode::Kind::Ptr)
    {
        return true;
    }
    if (type->m_Kind == IrTypeNode::Kind::Int &&
        (type->m_Bits == 8 || type->m_Bits == 16 || type->m_Bits == 32 || type->m_Bits == 64))
    {
        return true;
    }
    FailUnsupported("atomic on unsupported type -> LLVM fallback");
    return false;
}

auto FastX64Sink::AtomicLoad(IrType type, Ref from, unsigned /*align*/, AtomicOrder order) -> Ref
{
    if (!CheckAtomicScalar(type))
    {
        return {};
    }
    const uint32_t k_Res = AddFnVal(ValKind::Slot, type);
    FastInst inst;
    inst.m_Kind = InstKind::AtomicLoad;
    inst.m_Result = k_Res;
    inst.m_Type = type;
    inst.m_A = from;
    inst.m_Op = static_cast<uint32_t>(order);
    PushInst(std::move(inst));
    return EncodeRef(k_Res, 2);
}

void FastX64Sink::AtomicStore(IrType type, Ref value, Ref dest, unsigned /*align*/, AtomicOrder order)
{
    if (!CheckAtomicScalar(type))
    {
        return;
    }
    FastInst inst;
    inst.m_Kind = InstKind::AtomicStore;
    inst.m_Type = type;
    inst.m_A = value;
    inst.m_B = dest;
    inst.m_Op = static_cast<uint32_t>(order);
    PushInst(std::move(inst));
}

auto FastX64Sink::AtomicRmw(enum AtomicRmw op, IrType type, Ref dest, Ref value, unsigned /*align*/,
                            AtomicOrder /*order*/) -> Ref
{
    if (!CheckAtomicScalar(type))
    {
        return {};
    }
    const uint32_t k_Res = AddFnVal(ValKind::Slot, type);
    FastInst inst;
    inst.m_Kind = InstKind::AtomicRmw;
    inst.m_Result = k_Res;
    inst.m_Type = type;
    inst.m_A = dest;
    inst.m_B = value;
    inst.m_Op = static_cast<uint32_t>(op);
    PushInst(std::move(inst));
    return EncodeRef(k_Res, 2);
}

auto FastX64Sink::Cmpxchg(IrType type, Ref dest, Ref expected, Ref desired, unsigned /*align*/, AtomicOrder /*success*/,
                          AtomicOrder /*failure*/, bool /*weak*/) -> Ref
{
    if (!CheckAtomicScalar(type))
    {
        return {};
    }
    const IrType k_PairTy = m_Types.Literal({type, m_Types.I1()}, true);
    const uint32_t k_Res = AddFnVal(ValKind::Slot, k_PairTy);
    FastInst inst;
    inst.m_Kind = InstKind::CmpXchg;
    inst.m_Result = k_Res;
    inst.m_Type = k_PairTy;
    inst.m_Type2 = type;
    inst.m_A = dest;
    inst.m_B = expected;
    inst.m_C = desired;
    PushInst(std::move(inst));
    return EncodeRef(k_Res, 2);
}

void FastX64Sink::Fence(AtomicOrder order, bool singleThread)
{
    FastInst inst;
    inst.m_Kind = InstKind::Fence;
    inst.m_Op = static_cast<uint32_t>(order);
    inst.m_Target1 = singleThread ? 1U : 0U;
    PushInst(std::move(inst));
}

void FastX64Sink::BlackBoxBarrier(Ref)
{
    // At O0 with no optimization passes, values stay in memory slots; barrier is
    // a no-op.
}

void FastX64Sink::SpinLoop()
{
    FastInst inst;
    inst.m_Kind = InstKind::SpinLoop;
    PushInst(std::move(inst));
}

auto FastX64Sink::Gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices, bool) -> Ref
{
    if (const auto k_Ok = CheckSupportedType(m_Types, source); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    bool allConst = true;
    // GEP sign-extends indices, then scales and adds modulo the pointer width.
    // Even checked code can contain a constant GEP on the untaken side of a
    // guard.
    uint64_t constOff = 0;
    IrType curTy = source;
    for (size_t i = 0; i < indices.size(); ++i)
    {
        const Ref k_IdxRef = indices[i].second;
        const bool k_IsCi = IsFnRef(k_IdxRef) && m_Cur.m_Vals[DecodeIdx(k_IdxRef)].m_IsConstInt;
        int64_t ciVal = 0;
        if (k_IsCi)
        {
            const auto& fv = m_Cur.m_Vals[DecodeIdx(k_IdxRef)];
            const unsigned k_Bits = fv.m_Type->m_Bits;
            if (k_Bits == 64)
            {
                ciVal = static_cast<int64_t>(fv.m_Imm);
            }
            else if (k_Bits == 32)
            {
                ciVal = static_cast<int64_t>(static_cast<int32_t>(fv.m_Imm));
            }
            else if (k_Bits == 16)
            {
                ciVal = static_cast<int64_t>(static_cast<int16_t>(fv.m_Imm));
            }
            else if (k_Bits == 8)
            {
                const uint8_t k_U8 = static_cast<uint8_t>(fv.m_Imm);
                ciVal = (k_U8 & 0x80U) ? (static_cast<int64_t>(k_U8) - 256) : static_cast<int64_t>(k_U8);
            }
            else if (k_Bits == 1)
            {
                ciVal = (fv.m_Imm & 1ULL) ? -1LL : 0LL;
            }
            else
            {
                FailUnsupported("unsupported GEP index width");
                return {};
            }
        }
        if (i == 0)
        {
            if (k_IsCi)
            {
                constOff += static_cast<uint64_t>(ciVal) * m_Types.AllocSize(curTy);
            }
            else
            {
                allConst = false;
            }
        }
        else if (curTy->m_Kind == IrTypeNode::Kind::Array)
        {
            curTy = curTy->m_Element;
            if (k_IsCi)
            {
                constOff += static_cast<uint64_t>(ciVal) * m_Types.AllocSize(curTy);
            }
            else
            {
                allConst = false;
            }
        }
        else if (curTy->m_Kind == IrTypeNode::Kind::Struct)
        {
            if (!k_IsCi || ciVal < 0)
            {
                FailUnsupported("non-constant struct GEP index");
                return {};
            }
            const auto k_Fi = static_cast<size_t>(ciVal);
            const auto k_Foff = PhysicalFieldOffset(m_Types, curTy, k_Fi);
            if (!k_Foff)
            {
                FailUnsupported(k_Foff.error());
                return {};
            }
            constOff += *k_Foff;
            curTy = (*m_Types.Fields(curTy))[k_Fi];
        }
        else
        {
            FailUnsupported("GEP into non-aggregate");
            return {};
        }
    }

    // Fold constant GEPs on globals / null / folded GEPs (matching
    // LlvmSink::folded).
    const bool k_ConstBase = IsModRef(base) || (IsFnRef(base) && m_Cur.m_Vals[DecodeIdx(base)].m_FoldedGep);
    if (allConst && k_ConstBase)
    {
        if (IsModRef(base))
        {
            const auto& mv = m_ModVals[DecodeIdx(base)];
            if (mv.m_Kind == ModVal::Kind::NullPtr)
            {
                const uint32_t k_V = AddFnVal(ValKind::ImmInt, m_Types.Ptr());
                m_Cur.m_Vals[k_V].m_Imm = constOff;
                m_Cur.m_Vals[k_V].m_FoldedGep = true;
                return EncodeRef(k_V, 2);
            }
            const uint32_t k_V = AddFnVal(ValKind::GlobalAddr, m_Types.Ptr());
            m_Cur.m_Vals[k_V].m_Sym = mv.m_Symbol;
            m_Cur.m_Vals[k_V].m_Addend = static_cast<int64_t>(constOff);
            m_Cur.m_Vals[k_V].m_FoldedGep = true;
            return EncodeRef(k_V, 2);
        }
        const FnVal k_BaseCopy = m_Cur.m_Vals[DecodeIdx(base)];
        if (k_BaseCopy.m_Kind == ValKind::GlobalAddr)
        {
            const uint32_t k_V = AddFnVal(ValKind::GlobalAddr, m_Types.Ptr());
            m_Cur.m_Vals[k_V].m_Sym = k_BaseCopy.m_Sym;
            m_Cur.m_Vals[k_V].m_Addend = static_cast<int64_t>(static_cast<uint64_t>(k_BaseCopy.m_Addend) + constOff);
            m_Cur.m_Vals[k_V].m_FoldedGep = true;
            return EncodeRef(k_V, 2);
        }
        if (k_BaseCopy.m_Kind == ValKind::ImmInt)
        {
            const uint32_t k_V = AddFnVal(ValKind::ImmInt, m_Types.Ptr());
            m_Cur.m_Vals[k_V].m_Imm = k_BaseCopy.m_Imm + constOff;
            m_Cur.m_Vals[k_V].m_FoldedGep = true;
            return EncodeRef(k_V, 2);
        }
    }

    const uint32_t k_Res = AddFnVal(ValKind::Slot, m_Types.Ptr());
    FastInst inst;
    inst.m_Kind = InstKind::Gep;
    inst.m_Result = k_Res;
    inst.m_Type = m_Types.Ptr();
    inst.m_Type2 = source;
    inst.m_A = base;
    inst.m_GepIndices = indices;
    PushInst(std::move(inst));
    return EncodeRef(k_Res, 2);
}

auto FastX64Sink::Folded(Ref value) const -> bool
{
    if (IsFnRef(value))
    {
        return m_Cur.m_Vals[DecodeIdx(value)].m_FoldedGep;
    }
    return false;
}

auto FastX64Sink::Icmp(Pred pred, IrType type, Ref a, Ref b) -> Ref
{
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    const uint32_t k_Res = AddFnVal(ValKind::Slot, m_Types.I1());
    FastInst inst;
    inst.m_Kind = InstKind::ICmp;
    inst.m_Result = k_Res;
    inst.m_Type = type;
    inst.m_A = a;
    inst.m_B = b;
    inst.m_Op = static_cast<uint32_t>(pred);
    PushInst(std::move(inst));
    return EncodeRef(k_Res, 2);
}

auto FastX64Sink::Fcmp(FPred pred, IrType type, Ref a, Ref b) -> Ref
{
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    const uint32_t k_Res = AddFnVal(ValKind::Slot, m_Types.I1());
    FastInst inst;
    inst.m_Kind = InstKind::FCmp;
    inst.m_Result = k_Res;
    inst.m_Type = type;
    inst.m_A = a;
    inst.m_B = b;
    inst.m_Op = static_cast<uint32_t>(pred);
    PushInst(std::move(inst));
    return EncodeRef(k_Res, 2);
}

auto FastX64Sink::Select(IrType type, Ref condition, Ref a, Ref b) -> Ref
{
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    const uint32_t k_Res = AddFnVal(ValKind::Slot, type);
    FastInst inst;
    inst.m_Kind = InstKind::Select;
    inst.m_Result = k_Res;
    inst.m_Type = type;
    inst.m_A = condition;
    inst.m_B = a;
    inst.m_C = b;
    PushInst(std::move(inst));
    return EncodeRef(k_Res, 2);
}

auto FastX64Sink::Binary(BinOp op, IrType type, Ref a, Ref b) -> Ref
{
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    const uint32_t k_Res = AddFnVal(ValKind::Slot, type);
    FastInst inst;
    inst.m_Kind = InstKind::Binary;
    inst.m_Result = k_Res;
    inst.m_Type = type;
    inst.m_A = a;
    inst.m_B = b;
    inst.m_Op = static_cast<uint32_t>(op);
    PushInst(std::move(inst));
    return EncodeRef(k_Res, 2);
}

auto FastX64Sink::Fneg(IrType type, Ref a) -> Ref
{
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    const uint32_t k_Res = AddFnVal(ValKind::Slot, type);
    FastInst inst;
    inst.m_Kind = InstKind::FNeg;
    inst.m_Result = k_Res;
    inst.m_Type = type;
    inst.m_A = a;
    PushInst(std::move(inst));
    return EncodeRef(k_Res, 2);
}

auto FastX64Sink::Cast(CastOp op, IrType from, Ref value, IrType to) -> Ref
{
    if (const auto k_Ok = CheckSupportedType(m_Types, from); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    if (const auto k_Ok = CheckSupportedType(m_Types, to); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    const uint32_t k_Res = AddFnVal(ValKind::Slot, to);
    FastInst inst;
    inst.m_Kind = InstKind::Cast;
    inst.m_Result = k_Res;
    inst.m_Type = to;
    inst.m_Type2 = from;
    inst.m_A = value;
    inst.m_Op = static_cast<uint32_t>(op);
    PushInst(std::move(inst));
    return EncodeRef(k_Res, 2);
}

auto FastX64Sink::Extract(IrType aggregate, Ref value, size_t index) -> Ref
{
    if (const auto k_Ok = CheckSupportedType(m_Types, aggregate); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    const auto* fields = m_Types.Fields(aggregate);
    if (!fields || index >= fields->size())
    {
        FailUnsupported("invalid extract index");
        return {};
    }
    const IrType k_ElemTy = (*fields)[index];
    const uint32_t k_Res = AddFnVal(ValKind::Slot, k_ElemTy);
    FastInst inst;
    inst.m_Kind = InstKind::Extract;
    inst.m_Result = k_Res;
    inst.m_Type = k_ElemTy;
    inst.m_Type2 = aggregate;
    inst.m_A = value;
    inst.m_Op = static_cast<uint32_t>(index);
    PushInst(std::move(inst));
    return EncodeRef(k_Res, 2);
}

auto FastX64Sink::Insert(IrType aggregate, Ref value, IrType elementType, Ref element, size_t index) -> Ref
{
    if (const auto k_Ok = CheckSupportedType(m_Types, aggregate); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    if (const auto k_Ok = CheckSupportedType(m_Types, elementType); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    const uint32_t k_Res = AddFnVal(ValKind::Slot, aggregate);
    FastInst inst;
    inst.m_Kind = InstKind::Insert;
    inst.m_Result = k_Res;
    inst.m_Type = aggregate;
    inst.m_Type2 = elementType;
    inst.m_A = value;
    inst.m_C = element;
    inst.m_Op = static_cast<uint32_t>(index);
    PushInst(std::move(inst));
    return EncodeRef(k_Res, 2);
}

auto FastX64Sink::ExtractElement(IrType, Ref, Ref) -> Ref
{
    FailUnsupported("extract_element (SIMD) -> LLVM fallback");
    return {};
}

auto FastX64Sink::InsertElement(IrType, Ref, Ref, Ref) -> Ref
{
    FailUnsupported("insert_element (SIMD) -> LLVM fallback");
    return {};
}

auto FastX64Sink::Shuffle(IrType, Ref, Ref, IrType, const std::vector<uint32_t>&) -> Ref
{
    FailUnsupported("shuffle (SIMD) -> LLVM fallback");
    return {};
}

auto FastX64Sink::Phi(IrType type, const std::vector<std::pair<Ref, std::string>>& incoming) -> Ref
{
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    const uint32_t k_Res = AddFnVal(ValKind::Slot, type);
    for (const auto& [k_Src, k_Label] : incoming)
    {
        const uint32_t k_Pred = GetOrCreateBlock(k_Label);
        const uint64_t k_EdgeKey = (static_cast<uint64_t>(k_Pred) << 32U) | m_CurBlock;
        m_Cur.m_PhiCopies[k_EdgeKey].push_back(PhiEdgeCopy{k_Res, k_Src, type});
    }
    return EncodeRef(k_Res, 2);
}

auto FastX64Sink::Call(const Callee& callee, const std::vector<Ref>& arguments, Ref sret) -> Ref
{
    const std::string k_Sym = Lowering::SymbolOf(callee);
    if (k_Sym.starts_with("llvm."))
    {
        CheckSupportedIntrinsic(k_Sym, callee);
        if (HasError())
        {
            return {};
        }
    }
    else
    {
        if (const auto k_R = PlanReturnAbi(m_Types, callee); !k_R)
        {
            FailUnsupported(k_R.error());
            return {};
        }
        if (const auto k_C = PlanCallAbi(m_Types, callee, m_IsWindows); !k_C)
        {
            FailUnsupported(k_C.error());
            return {};
        }
    }
    const bool k_IsVoid = callee.m_Result->m_Kind == IrTypeNode::Kind::Void;
    const uint32_t k_Res = k_IsVoid ? 0 : AddFnVal(ValKind::Slot, callee.m_Result);
    FastInst inst;
    inst.m_Kind = InstKind::Call;
    inst.m_Result = k_Res;
    inst.m_Type = callee.m_Result;
    inst.m_Callee = callee;
    inst.m_Args = arguments;
    inst.m_C = sret;
    PushInst(std::move(inst));
    return k_IsVoid ? Ref{} : EncodeRef(k_Res, 2);
}

auto FastX64Sink::CallIndirect(const Callee& signature, Ref target, const std::vector<Ref>& arguments, Ref sret) -> Ref
{
    if (const auto k_R = PlanReturnAbi(m_Types, signature); !k_R)
    {
        FailUnsupported(k_R.error());
        return {};
    }
    if (const auto k_C = PlanCallAbi(m_Types, signature, m_IsWindows); !k_C)
    {
        FailUnsupported(k_C.error());
        return {};
    }
    const bool k_IsVoid = signature.m_Result->m_Kind == IrTypeNode::Kind::Void;
    const uint32_t k_Res = k_IsVoid ? 0 : AddFnVal(ValKind::Slot, signature.m_Result);
    FastInst inst;
    inst.m_Kind = InstKind::CallIndirect;
    inst.m_Result = k_Res;
    inst.m_Type = signature.m_Result;
    inst.m_Callee = signature;
    inst.m_A = target;
    inst.m_Args = arguments;
    inst.m_C = sret;
    PushInst(std::move(inst));
    return k_IsVoid ? Ref{} : EncodeRef(k_Res, 2);
}

void FastX64Sink::Br(const std::string& target)
{
    FastInst inst;
    inst.m_Kind = InstKind::Br;
    inst.m_Target1 = GetOrCreateBlock(target);
    PushInst(std::move(inst));
}

void FastX64Sink::CondBr(Ref condition, const std::string& yes, const std::string& no)
{
    FastInst inst;
    inst.m_Kind = InstKind::CondBr;
    inst.m_A = condition;
    inst.m_Target1 = GetOrCreateBlock(yes);
    inst.m_Target2 = GetOrCreateBlock(no);
    PushInst(std::move(inst));
}

void FastX64Sink::CondBrWeighted(Ref condition, const std::string& yes, const std::string& no, uint32_t, uint32_t)
{
    CondBr(condition, yes, no);
}

void FastX64Sink::Switch(IrType type, Ref value, const std::string& otherwise,
                         const std::vector<std::pair<Ref, std::string>>& cases)
{
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return;
    }
    FastInst inst;
    inst.m_Kind = InstKind::Switch;
    inst.m_Type = type;
    inst.m_A = value;
    inst.m_Target1 = GetOrCreateBlock(otherwise);
    inst.m_SwitchCases.reserve(cases.size());
    for (const auto& [k_Val, k_Label] : cases)
    {
        inst.m_SwitchCases.emplace_back(k_Val, GetOrCreateBlock(k_Label));
    }
    PushInst(std::move(inst));
}

void FastX64Sink::Ret(IrType type, Ref value)
{
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return;
    }
    FastInst inst;
    inst.m_Kind = InstKind::Ret;
    inst.m_Type = type;
    inst.m_A = value;
    PushInst(std::move(inst));
}

void FastX64Sink::RetVoid()
{
    FastInst inst;
    inst.m_Kind = InstKind::RetVoid;
    PushInst(std::move(inst));
}

void FastX64Sink::Unreachable()
{
    FastInst inst;
    inst.m_Kind = InstKind::Unreachable;
    PushInst(std::move(inst));
}

} // namespace Agni::X64
