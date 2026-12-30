#pragma once

#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>

#include <string>

#include "backend/llvm/Emit.hpp"
#include "backend/llvm/Optimization.hpp"

namespace Agni
{

namespace LlvmInternal
{
// The target machine and its associated data layout move together.
struct PooledMachine
{
    LLVMTargetMachineRef m_Tm = nullptr;
    LLVMTargetDataRef m_DataLayout = nullptr;
};

// The recipe and key are owned by the emission call and outlive the leases.
// Only a fully successful emission marks a target machine reusable.
struct MachineLease
{
    MachineLease(const LlvmApi& llvm, const std::string& identity, LlvmPoolPolicy policy);
    ~MachineLease();
    MachineLease(const MachineLease&) = delete;
    auto operator=(const MachineLease&) -> MachineLease& = delete;
    const LlvmApi& m_Api;
    const std::string& m_Key;
    bool m_Resident;
    PooledMachine m_Pm;
    bool m_Reusable = false;
};

struct PassOptionsLease
{
    PassOptionsLease(const LlvmApi& llvm, const OptRecipe& options, bool isResident);
    ~PassOptionsLease();
    PassOptionsLease(const PassOptionsLease&) = delete;
    auto operator=(const PassOptionsLease&) -> PassOptionsLease& = delete;
    const LlvmApi& m_Api;
    const OptRecipe& m_Recipe;
    bool m_Resident;
    LLVMPassBuilderOptionsRef m_Handle = nullptr;
};
} // namespace LlvmInternal

} // namespace Agni
