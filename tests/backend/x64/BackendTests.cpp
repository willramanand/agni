#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "backend/x64/Abi.hpp"
#include "backend/x64/Assembler.hpp"
#include "backend/x64/EmitX64.hpp"
#include "backend/x64/Object.hpp"
#include "backend/x64/Registers.hpp"
#include "base/Hash.hpp"
#include "ir/Builder.hpp"
#include "lowering/api/ErrorTraces.hpp"
#include "lowering/api/Options.hpp"
#include "ObjectFixturesTest.hpp"
#include "partition/Partition.hpp"
#include "Target.hpp"

namespace
{

void Require(bool ok, std::string_view what)
{
    if (!ok)
    {
        std::cerr << what << '\n';
        std::exit(EXIT_FAILURE);
    }
}

void CheckEligibility()
{
    Agni::LoweringOptions options;
    Agni::Cgu unit;
    const auto k_Eligible =
        [&](const Agni::TargetDescription& target, int opt = 0, bool ir = false, bool lto = false, bool compare = false)
    {
        return Agni::FastX64Eligible(target, opt, options, unit, ir, lto, compare);
    };
    const Agni::Lowering::ErrorTraceScope k_Disabled(false);
    int accepted = 0;
    for (const auto& target : Agni::TargetDescriptions())
    {
        const std::string_view k_Name(target.m_Name);
        const bool k_Supported =
            k_Name == "windows-x64" || k_Name == "windows-x64-gnu" || k_Name == "linux-x64";
        Require(k_Eligible(target) == k_Supported, k_Name);
        if (!k_Supported)
        {
            continue;
        }
        ++accepted;
        Require(!k_Eligible(target, 1) && !k_Eligible(target, 2), "optimization");
        Require(!k_Eligible(target, 0, true), "emit IR");
        Require(!k_Eligible(target, 0, false, true), "ThinLTO");
        Require(!k_Eligible(target, 0, false, false, true), "sink comparison");
        unit.m_WholeProgram = true;
        Require(!k_Eligible(target), "whole program");
        unit.m_WholeProgram = false;
        options.m_Debug = Agni::LoweringOptions::Debug::Lines;
        Require(k_Eligible(target), "line tables");
        options.m_Debug = Agni::LoweringOptions::Debug::Full;
        Require(!k_Eligible(target), "full debug info");
        options.m_Debug = Agni::LoweringOptions::Debug::None;
        for (const auto k_Flag : {&Agni::LoweringOptions::m_AddressSanitizer, &Agni::LoweringOptions::m_ThreadSanitizer,
                                  &Agni::LoweringOptions::m_DllExport, &Agni::LoweringOptions::m_TypeFault,
                                  &Agni::LoweringOptions::m_WidthFault, &Agni::LoweringOptions::m_VerifyFault,
                                  &Agni::LoweringOptions::m_FatalFault})
        {
            options.*k_Flag = true;
            Require(!k_Eligible(target), "sanitizer, DLL export or injected fault");
            options.*k_Flag = false;
        }
        options.m_FuzzTarget = "fuzz";
        Require(!k_Eligible(target), "fuzz target");
        options.m_FuzzTarget.clear();
        options.m_AbiSymbol = "abi";
        Require(!k_Eligible(target), "ABI symbol");
        options.m_AbiSymbol.clear();
        const Agni::Lowering::ErrorTraceScope k_Enabled(true);
        Require(!k_Eligible(target), "error traces");
    }
    Require(accepted == 3, "expected all three supported x64 targets");
}

void CheckCallingConventions()
{
    namespace X64 = Agni::X64;
    Agni::Lowering::IrTypes types;
    Agni::Lowering::Callee call;
    call.m_Result = types.Integer(128);
    const auto k_ResultRes = X64::PlanReturnAbi(types, call);
    Require(k_ResultRes.has_value(), k_ResultRes ? "" : k_ResultRes.error());
    const auto& result = *k_ResultRes;
    Require(result.m_Leaves.size() == 2 && result.m_Leaves[0].m_RegIdx == 0 && result.m_Leaves[1].m_RegIdx == 1 &&
                result.m_Leaves[1].m_Offset == 8,
            "i128 return register pair");

    call.m_Params = {types.I64(), types.F64(), types.I64(), types.F64(), types.I64()};
    const auto k_WinRes = X64::PlanCallAbi(types, call, true);
    Require(k_WinRes.has_value(), k_WinRes ? "" : k_WinRes.error());
    const auto& win = *k_WinRes;
    Require(win.m_OutgoingBytes == 40 && win.m_Leaves.size() == 5 &&
                win.m_Leaves[0].m_Reg == X64::RegNum(X64::Reg::Rcx) &&
                win.m_Leaves[1].m_Reg == X64::XmmNum(X64::Xmm::Xmm1) &&
                win.m_Leaves[2].m_Reg == X64::RegNum(X64::Reg::R8) &&
                win.m_Leaves[3].m_Reg == X64::XmmNum(X64::Xmm::Xmm3) && !win.m_Leaves[4].m_InReg &&
                win.m_Leaves[4].m_StackSlot == 0,
            "Win64 positional registers and shadow space");
    const auto k_SysvRes = X64::PlanCallAbi(types, call, false);
    Require(k_SysvRes.has_value(), k_SysvRes ? "" : k_SysvRes.error());
    const auto& sysv = *k_SysvRes;
    Require(sysv.m_OutgoingBytes == 0 && sysv.m_XmmArgs == 2 && sysv.m_Leaves.size() == 5 &&
                sysv.m_Leaves[0].m_Reg == X64::RegNum(X64::Reg::Rdi) &&
                sysv.m_Leaves[1].m_Reg == X64::XmmNum(X64::Xmm::Xmm0) &&
                sysv.m_Leaves[2].m_Reg == X64::RegNum(X64::Reg::Rsi) &&
                sysv.m_Leaves[3].m_Reg == X64::XmmNum(X64::Xmm::Xmm1) &&
                sysv.m_Leaves[4].m_Reg == X64::RegNum(X64::Reg::Rdx),
            "System V independent register banks");

    // The seventh integer already occupies stack slot zero. A spilled
    // 128-bit pair must start at slot two, leaving an alignment gap.
    call.m_Params.assign(7, types.I64());
    call.m_Params.push_back(types.Integer(128));
    const auto k_WideRes = X64::PlanCallAbi(types, call, false);
    Require(k_WideRes.has_value(), k_WideRes ? "" : k_WideRes.error());
    const auto& wide = *k_WideRes;
    Require(wide.m_OutgoingBytes == 32 && wide.m_Leaves.size() == 9 && !wide.m_Leaves[7].m_InReg &&
                wide.m_Leaves[7].m_StackSlot == 2 && !wide.m_Leaves[8].m_InReg && wide.m_Leaves[8].m_StackSlot == 3,
            "System V aligned i128 spill");
}

void CheckUnsupportedSignatures()
{
    Agni::Lowering::IrTypes types;
    const auto k_Rejected = [&](Agni::Lowering::IrType type, std::string_view reason)
    {
        Agni::Lowering::Callee call;
        call.m_Result = types.I32();
        call.m_Params = {type};
        const auto k_Res = Agni::X64::PlanReturnAbi(types, call);
        Require(!k_Res.has_value(), "missing x64 rejection for " + std::string(reason));
        Require(k_Res.error() == reason, k_Res.error());
    };
    k_Rejected(types.F16(), "f16/bf16 not supported in fast_x64");
    k_Rejected(types.Bf16(), "f16/bf16 not supported in fast_x64");
    k_Rejected(types.Vector(4, types.I32()), "SIMD/vector types not supported in fast_x64");
    k_Rejected(types.Array(2, types.Integer(17)), "unsupported integer width i17");
}

void CheckAssembler()
{
    namespace X64 = Agni::X64;
    X64::X64Asm assembler;
    const auto k_Entry = assembler.NewLabel();
    const auto k_Done = assembler.NewLabel();
    assembler.Bind(k_Entry);
    assembler.Jmp(k_Done);
    assembler.Ret();
    assembler.Bind(k_Done);
    assembler.Jmp(k_Entry);
    const auto k_Ok = assembler.FinalizeLabels();
    Require(k_Ok.has_value(), k_Ok ? "" : k_Ok.error());
    // rel32 displacements are relative to the next instruction. The first
    // jump skips one byte, the second jumps back eleven bytes.
    const std::vector<uint8_t> k_Expected = {0xe9, 1, 0, 0, 0, 0xc3, 0xe9, 0xf5, 0xff, 0xff, 0xff};
    Require(assembler.Code() == k_Expected, "signed branch displacements");
    assembler.Jmp(assembler.NewLabel());
    const auto k_Bad = assembler.FinalizeLabels();
    Require(!k_Bad.has_value(), "accepted an unbound label");
    Require(k_Bad.error() == "branch to unbound label", k_Bad.error());
}

void CheckDuplicateSymbol()
{
    namespace X64 = Agni::X64;
    X64::ObjBuilder object;
    const auto k_Text = object.AddSection(".text", X64::ObjSectionKind::Text, 16);
    const auto k_First = object.AddSymbol("entry", k_Text, 0, 0, X64::ObjLinkage::External, true);
    Require(k_First.has_value(), k_First ? "" : k_First.error());
    const auto k_Dup = object.AddSymbol("entry", k_Text, 0, 0, X64::ObjLinkage::Local, true);
    Require(!k_Dup.has_value(), "accepted a duplicate object symbol");
    Require(k_Dup.error() == "duplicate symbol definition: entry", k_Dup.error());
    Require(object.m_Symbols.size() == 1, "registered duplicate object symbol");
}

void CheckBytes(std::string_view fixture, const std::string& bytes, std::string_view expected)
{
    const auto k_Actual = Agni::HashHex(bytes);
    if (k_Actual != expected)
    {
        Require(false, std::string(fixture) + " bytes changed, got " + k_Actual);
    }
}

// BLAKE3 over every byte emitted by the pre-split backend at 4b9cc393a.
// Both host systems emit both formats. The hash suite separately decodes
// section tables, visibility, symbols, relocation addends and group records.
void CheckObjects()
{
    const auto k_Objects = Agni::X64::FastX64SelftestObjects();
    Require(k_Objects.m_PhiSwapStaged, "parallel PHI swap");
    CheckBytes("coff_bytes", k_Objects.m_CoffBytes, "a61ea16092ce68329e1bcd4d19ccd24562329af6ebc4da7404836e9a33352aa9");
    CheckBytes("elf_bytes", k_Objects.m_ElfBytes, "74646338c9378ffeca2aca808f22e29bca00ad51ebf7be68ddd8743153468fbd");
    CheckBytes("phi_swap_coff", k_Objects.m_PhiSwapCoff,
               "6f007284a731959c7d90b282c2abfe63f7bdf5ba4d0a393880e820dea4f8c446");
    CheckBytes("phi_swap_elf", k_Objects.m_PhiSwapElf,
               "9b7dde2d2e14c3cba463917703473ec4d1bef340d2350112f61d0ea44412d101");
    CheckBytes("pic_vis_elf", k_Objects.m_PicVisElf,
               "afb36d3bba19bdae28095539f66c0871f3a34a49be7980f749038590c0a0407f");
    CheckBytes("debug_lines_coff", k_Objects.m_DebugLinesCoff,
               "f61fc503b4ab2f0a5cfbf5c61914846468a87f35cad962d91eef8528d234d1b8");
    CheckBytes("debug_lines_elf", k_Objects.m_DebugLinesElf,
               "69d4e8d4bf4d621cbabe5db7052e8632a0a2f696681fe9d94cc0717405b019f0");
    CheckBytes("bigobj_coff", k_Objects.m_BigobjCoff,
               "710cef9e86c109662f58f8f330a672c58804a46802f6a6b14f58ddbbbb2fe6c2");
    CheckBytes("elf_xindex", k_Objects.m_ElfXindex, "3bcbf12f3923fa3e7b301730d86f13094ab90bfaca6a9d211c3bc12c0f0e0947");
}

} // namespace

auto main() -> int
{
    CheckEligibility();
    CheckCallingConventions();
    CheckUnsupportedSignatures();
    CheckAssembler();
    CheckDuplicateSymbol();
    CheckObjects();
    return 0;
}
