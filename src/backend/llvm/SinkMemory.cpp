#include <llvm-c/Core.h>
#include <llvm-c/Types.h>

#include <charconv>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <system_error>

#include "backend/llvm/LlvmSink.hpp"
#include "backend/llvm/SinkSupport.hpp"
#include "ir/Builder.hpp"

namespace Agni
{

using Lowering::AtomicOrder;
using Lowering::AtomicRmw;
using Lowering::IrType;
using Lowering::Ref;

auto LlvmSink::Integer(IrType ir, const std::string& digits) -> Ref
{
    std::optional<bool> literal;
    if (digits.size() == 1 && (digits[0] == '0' || digits[0] == '1'))
    {
        literal = (digits[0] == '1');
    }
    LLVMValueRef cv = nullptr;
    if (ir->m_Bits <= 64 && !digits.empty())
    {
        if (digits[0] == '-')
        {
            int64_t sval = 0;
            const auto [k_Ptr, k_Ec] = std::from_chars(digits.data(), digits.data() + digits.size(), sval);
            if (k_Ec == std::errc{} && k_Ptr == digits.data() + digits.size())
            {
                cv = m_Api.m_LlvmConstInt(LlvmType(ir), static_cast<unsigned long long>(sval), 1);
            }
        }
        else
        {
            uint64_t uval = 0;
            const auto [k_Ptr, k_Ec] = std::from_chars(digits.data(), digits.data() + digits.size(), uval);
            if (k_Ec == std::errc{} && k_Ptr == digits.data() + digits.size())
            {
                cv = m_Api.m_LlvmConstInt(LlvmType(ir), uval, 0);
            }
        }
    }
    if (!cv)
    {
        cv = m_Api.m_LlvmConstIntOfString(LlvmType(ir), digits.c_str(), 10);
    }
    auto made = MakeRef(cv, literal);
    m_Records.back().m_Integer = true;
    return made;
}
auto LlvmSink::Floating(IrType ir, const std::string& bits) -> Ref
{
    return MakeRef(FloatingValue(ir, bits));
}
auto LlvmSink::Poison(IrType ir) -> Ref
{
    return MakeRef(m_Api.m_LlvmGetPoison(LlvmType(ir)));
}
auto LlvmSink::Boolean(bool truth) -> Ref
{
    return MakeRef(m_Api.m_LlvmConstInt(m_Api.m_LlvmIntTypeInContext(m_Context, 1), truth ? 1 : 0, 0), truth);
}
auto LlvmSink::KnownBool(Ref operand) const -> std::optional<bool>
{
    if (!operand)
    {
        LlvmInternal::SinkError("use of a null IR value");
    }
    return static_cast<const Record*>(operand.m_P)->m_Literal;
}

auto LlvmSink::Load(IrType ir, Ref from) -> Ref
{
    return MakeRef(m_Api.m_LlvmBuildLoad2(m_Resources.m_Builder, LlvmType(ir), ValueOf(from), TemporaryName()));
}
void LlvmSink::Store(IrType, Ref stored, Ref dest)
{
    m_Api.m_LlvmBuildStore(m_Resources.m_Builder, ValueOf(stored), ValueOf(dest));
}
auto LlvmSink::NullPointer() -> Ref
{
    return MakeAddress(m_Api.m_LlvmConstNull(m_Api.m_LlvmPointerTypeInContext(m_Context, 0)));
}
auto LlvmSink::LoadAccess(IrType ir, Ref from, unsigned align, bool isVolatile) -> Ref
{
    auto* built = m_Api.m_LlvmBuildLoad2(m_Resources.m_Builder, LlvmType(ir), ValueOf(from), TemporaryName());
    if (align != 0)
    {
        m_Api.m_LlvmSetAlignment(built, align);
    }
    if (isVolatile)
    {
        m_Api.m_LlvmSetVolatile(built, 1);
    }
    return MakeRef(built);
}
void LlvmSink::StoreAccess(IrType, Ref stored, Ref dest, unsigned align, bool isVolatile)
{
    auto* built = m_Api.m_LlvmBuildStore(m_Resources.m_Builder, ValueOf(stored), ValueOf(dest));
    if (align != 0)
    {
        m_Api.m_LlvmSetAlignment(built, align);
    }
    if (isVolatile)
    {
        m_Api.m_LlvmSetVolatile(built, 1);
    }
}
// The builders without a name parameter: the next temporary's name, as the
// others take it.
void LlvmSink::NameInstruction(LLVMValueRef built)
{
    const char* name = TemporaryName();
    if (*name != 0)
    {
        m_Api.m_LlvmSetValueName2(built, name, std::strlen(name));
    }
}
namespace
{
auto LlvmOrder(AtomicOrder order) -> LLVMAtomicOrdering
{
    switch (order)
    {
    case AtomicOrder::Monotonic:
        return LLVMAtomicOrderingMonotonic;
    case AtomicOrder::Acquire:
        return LLVMAtomicOrderingAcquire;
    case AtomicOrder::Release:
        return LLVMAtomicOrderingRelease;
    case AtomicOrder::AcqRel:
        return LLVMAtomicOrderingAcquireRelease;
    case AtomicOrder::SeqCst:
        break;
    }
    return LLVMAtomicOrderingSequentiallyConsistent;
}
auto LlvmRmw(AtomicRmw op) -> LLVMAtomicRMWBinOp
{
    switch (op)
    {
    case AtomicRmw::Xchg:
        return LLVMAtomicRMWBinOpXchg;
    case AtomicRmw::Add:
        return LLVMAtomicRMWBinOpAdd;
    case AtomicRmw::Sub:
        return LLVMAtomicRMWBinOpSub;
    case AtomicRmw::And:
        return LLVMAtomicRMWBinOpAnd;
    case AtomicRmw::Nand:
        return LLVMAtomicRMWBinOpNand;
    case AtomicRmw::Or:
        return LLVMAtomicRMWBinOpOr;
    case AtomicRmw::Xor:
        return LLVMAtomicRMWBinOpXor;
    case AtomicRmw::Max:
        return LLVMAtomicRMWBinOpMax;
    case AtomicRmw::Min:
        return LLVMAtomicRMWBinOpMin;
    case AtomicRmw::UMax:
        return LLVMAtomicRMWBinOpUMax;
    case AtomicRmw::UMin:
        break;
    }
    return LLVMAtomicRMWBinOpUMin;
}
} // namespace
auto LlvmSink::AtomicLoad(IrType ir, Ref from, unsigned align, AtomicOrder order) -> Ref
{
    auto* built = m_Api.m_LlvmBuildLoad2(m_Resources.m_Builder, LlvmType(ir), ValueOf(from), TemporaryName());
    m_Api.m_LlvmSetAlignment(built, align);
    m_Api.m_LlvmSetOrdering(built, LlvmOrder(order));
    return MakeRef(built);
}
void LlvmSink::AtomicStore(IrType, Ref stored, Ref dest, unsigned align, AtomicOrder order)
{
    auto* built = m_Api.m_LlvmBuildStore(m_Resources.m_Builder, ValueOf(stored), ValueOf(dest));
    m_Api.m_LlvmSetAlignment(built, align);
    m_Api.m_LlvmSetOrdering(built, LlvmOrder(order));
}
auto LlvmSink::AtomicRmw(Lowering::AtomicRmw op, IrType, Ref dest, Ref operand, unsigned align, AtomicOrder order)
    -> Ref
{
    auto* built = m_Api.m_LlvmBuildAtomicRmw(m_Resources.m_Builder, LlvmRmw(op), ValueOf(dest), ValueOf(operand),
                                             LlvmOrder(order), 0);
    m_Api.m_LlvmSetAlignment(built, align);
    NameInstruction(built);
    return MakeRef(built);
}
auto LlvmSink::Cmpxchg(IrType, Ref dest, Ref expected, Ref desired, unsigned align, AtomicOrder success,
                       AtomicOrder failure, bool weak) -> Ref
{
    auto* built = m_Api.m_LlvmBuildAtomicCmpXchg(m_Resources.m_Builder, ValueOf(dest), ValueOf(expected),
                                                 ValueOf(desired), LlvmOrder(success), LlvmOrder(failure), 0);
    m_Api.m_LlvmSetAlignment(built, align);
    if (weak)
    {
        m_Api.m_LlvmSetWeak(built, 1);
    }
    NameInstruction(built);
    return MakeRef(built);
}
void LlvmSink::Fence(AtomicOrder order, bool singleThread)
{
    m_Api.m_LlvmBuildFence(m_Resources.m_Builder, LlvmOrder(order), singleThread ? 1 : 0, "");
}
void LlvmSink::BlackBoxBarrier(Ref pointer)
{
    auto* voidType = m_Api.m_LlvmVoidTypeInContext(m_Context);
    if (!pointer)
    {
        auto* fnType = m_Api.m_LlvmFunctionType(voidType, nullptr, 0, 0);
        auto* asmFn = m_Api.m_LlvmGetInlineAsm(fnType, "", 0, "~{memory}", 9, 1, 0, LLVMInlineAsmDialectATT, 0);
        m_Api.m_LlvmBuildCall2(m_Resources.m_Builder, fnType, asmFn, nullptr, 0, "");
        return;
    }
    auto* ptrType = m_Api.m_LlvmPointerTypeInContext(m_Context, 0);
    auto* fnType = m_Api.m_LlvmFunctionType(voidType, &ptrType, 1, 0);
    auto* asmFn = m_Api.m_LlvmGetInlineAsm(fnType, "", 0, "r,~{memory}", 11, 1, 0, LLVMInlineAsmDialectATT, 0);
    auto* arg = ValueOf(pointer);
    m_Api.m_LlvmBuildCall2(m_Resources.m_Builder, fnType, asmFn, &arg, 1, "");
}
void LlvmSink::SpinLoop()
{
    auto* voidType = m_Api.m_LlvmVoidTypeInContext(m_Context);
    auto* fnType = m_Api.m_LlvmFunctionType(voidType, nullptr, 0, 0);
    if (m_IsX86)
    {
        auto* pause = m_Api.m_LlvmGetNamedFunction(m_Resources.m_Module, "llvm.x86.sse2.pause");
        if (!pause)
        {
            pause = m_Api.m_LlvmAddFunction(m_Resources.m_Module, "llvm.x86.sse2.pause", fnType);
        }
        m_Api.m_LlvmBuildCall2(m_Resources.m_Builder, fnType, pause, nullptr, 0, "");
        return;
    }
    const char* asmText = m_IsArm64 ? "isb" : "";
    const size_t k_AsmLen = m_IsArm64 ? 3U : 0U;
    auto* asmFn = m_Api.m_LlvmGetInlineAsm(fnType, asmText, k_AsmLen, "~{memory}", 9, 1, 0, LLVMInlineAsmDialectATT, 0);
    m_Api.m_LlvmBuildCall2(m_Resources.m_Builder, fnType, asmFn, nullptr, 0, "");
}

} // namespace Agni
