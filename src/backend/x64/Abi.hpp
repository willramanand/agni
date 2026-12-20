#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <vector>

#include "ir/Builder.hpp"

namespace Agni::X64
{

// Plan the same lowered signature for callers and callees. Offsets name
// bytes in the lowered value, not source-level field numbers.

using Lowering::Callee;
using Lowering::IrType;
using Lowering::IrTypes;

// Check if a Callee signature can be lowered with exact ABI parity to LLVM on
// x86_64.
struct AbiReturnPlan
{
    bool m_IsVoid = true;
    bool m_IsStruct = false;
    struct Leaf
    {
        IrType m_Type;
        uint64_t m_Offset = 0;
        bool m_IsFp = false;
        uint8_t m_RegIdx = 0; // 0..2 -> RAX/RDX/RCX, or 0..1 -> XMM0/XMM1
    };
    std::vector<Leaf> m_Leaves;
};

struct AbiParamLeaf
{
    uint32_t m_ParamIndex = 0; // index in expanded parameter list (including sret at 0 if sret)
    uint64_t m_FieldOffset = 0;
    IrType m_Type;
    bool m_IsFp = false;
    bool m_Zext = false;
    bool m_Sext = false;
    bool m_InReg = false;
    uint8_t m_Reg = 0;       // Reg or Xmm
    int32_t m_StackSlot = 0; // 0-based outgoing stack slot index
    uint8_t m_I128Half = 0;  // 0 = normal, 1 = i128 lo half, 2 = i128 hi half
};

struct AbiCallPlan
{
    std::vector<AbiParamLeaf> m_Leaves;
    uint32_t m_OutgoingBytes = 0; // bytes needed at [rsp + 0 .. outgoing_bytes)
    uint8_t m_XmmArgs = 0;        // SysV register arguments, including fixed parameters
};

[[nodiscard]]
auto PlanReturnAbi(const IrTypes& types, const Callee& callee) -> std::expected<AbiReturnPlan, std::string>;
// Plan register/stack assignments for all incoming/outgoing parameters of
// `callee`.
[[nodiscard]]
auto PlanCallAbi(const IrTypes& types, const Callee& callee, bool isWindows) -> std::expected<AbiCallPlan, std::string>;

} // namespace Agni::X64
