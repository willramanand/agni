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
#include "target.hpp"

namespace {

void Require(bool ok, std::string_view what) {
  if (!ok) {
    std::cerr << what << '\n';
    std::exit(EXIT_FAILURE);
  }
}

void CheckEligibility() {
  Agni::LoweringOptions options;
  Agni::Cgu unit;
  const auto eligible = [&](const Agni::TargetDescription& target, int opt = 0,
                            bool ir = false, bool lto = false,
                            bool compare = false) {
    return Agni::FastX64Eligible(target, opt, options, unit, ir, lto, compare);
  };
  const Agni::Lowering::ErrorTraceScope disabled(false);
  int accepted = 0;
  for (const auto& target : Agni::target_descriptions()) {
    const std::string_view name(target.name);
    const bool supported = name == "windows-x64" || name == "linux-x64";
    Require(eligible(target) == supported, name);
    if (!supported) {
      continue;
    }
    ++accepted;
    Require(!eligible(target, 1) && !eligible(target, 2), "optimization");
    Require(!eligible(target, 0, true), "emit IR");
    Require(!eligible(target, 0, false, true), "ThinLTO");
    Require(!eligible(target, 0, false, false, true), "sink comparison");
    unit.whole_program = true;
    Require(!eligible(target), "whole program");
    unit.whole_program = false;
    options.debug = Agni::LoweringOptions::Debug::Lines;
    Require(eligible(target), "line tables");
    options.debug = Agni::LoweringOptions::Debug::Full;
    Require(!eligible(target), "full debug info");
    options.debug = Agni::LoweringOptions::Debug::None;
    for (auto flag : {&Agni::LoweringOptions::address_sanitizer,
                      &Agni::LoweringOptions::thread_sanitizer,
                      &Agni::LoweringOptions::dll_export,
                      &Agni::LoweringOptions::type_fault,
                      &Agni::LoweringOptions::width_fault,
                      &Agni::LoweringOptions::verify_fault,
                      &Agni::LoweringOptions::fatal_fault}) {
      options.*flag = true;
      Require(!eligible(target), "sanitizer, DLL export or injected fault");
      options.*flag = false;
    }
    options.fuzz_target = "fuzz";
    Require(!eligible(target), "fuzz target");
    options.fuzz_target.clear();
    options.abi_symbol = "abi";
    Require(!eligible(target), "ABI symbol");
    options.abi_symbol.clear();
    const Agni::Lowering::ErrorTraceScope enabled(true);
    Require(!eligible(target), "error traces");
  }
  Require(accepted == 2, "expected both supported x64 targets");
}

void CheckCallingConventions() {
  namespace x64 = Agni::x64;
  Agni::Lowering::IrTypes types;
  Agni::Lowering::Callee call;
  call.result = types.integer(128);
  const auto result_res = x64::PlanReturnAbi(types, call);
  Require(result_res.has_value(), result_res ? "" : result_res.error());
  const auto& result = *result_res;
  Require(result.leaves.size() == 2 && result.leaves[0].reg_idx == 0 &&
              result.leaves[1].reg_idx == 1 && result.leaves[1].offset == 8,
          "i128 return register pair");

  call.params = {types.i64(), types.f64(), types.i64(), types.f64(),
                 types.i64()};
  const auto win_res = x64::PlanCallAbi(types, call, true);
  Require(win_res.has_value(), win_res ? "" : win_res.error());
  const auto& win = *win_res;
  Require(
      win.outgoing_bytes == 40 && win.leaves.size() == 5 &&
          win.leaves[0].reg == x64::kRcx && win.leaves[1].reg == x64::kXmm1 &&
          win.leaves[2].reg == x64::kR8 && win.leaves[3].reg == x64::kXmm3 &&
          !win.leaves[4].in_reg && win.leaves[4].stack_slot == 0,
      "Win64 positional registers and shadow space");
  const auto sysv_res = x64::PlanCallAbi(types, call, false);
  Require(sysv_res.has_value(), sysv_res ? "" : sysv_res.error());
  const auto& sysv = *sysv_res;
  Require(
      sysv.outgoing_bytes == 0 && sysv.xmm_args == 2 &&
          sysv.leaves.size() == 5 && sysv.leaves[0].reg == x64::kRdi &&
          sysv.leaves[1].reg == x64::kXmm0 && sysv.leaves[2].reg == x64::kRsi &&
          sysv.leaves[3].reg == x64::kXmm1 && sysv.leaves[4].reg == x64::kRdx,
      "System V independent register banks");

  // The seventh integer already occupies stack slot zero. A spilled
  // 128-bit pair must start at slot two, leaving an alignment gap.
  call.params.assign(7, types.i64());
  call.params.push_back(types.integer(128));
  const auto wide_res = x64::PlanCallAbi(types, call, false);
  Require(wide_res.has_value(), wide_res ? "" : wide_res.error());
  const auto& wide = *wide_res;
  Require(wide.outgoing_bytes == 32 && wide.leaves.size() == 9 &&
              !wide.leaves[7].in_reg && wide.leaves[7].stack_slot == 2 &&
              !wide.leaves[8].in_reg && wide.leaves[8].stack_slot == 3,
          "System V aligned i128 spill");
}

void CheckUnsupportedSignatures() {
  Agni::Lowering::IrTypes types;
  const auto rejected = [&](Agni::Lowering::IrType type,
                            std::string_view reason) {
    Agni::Lowering::Callee call;
    call.result = types.i32();
    call.params = {type};
    const auto res = Agni::x64::PlanReturnAbi(types, call);
    Require(!res.has_value(),
            "missing x64 rejection for " + std::string(reason));
    Require(res.error() == reason, res.error());
  };
  rejected(types.f16(), "f16/bf16 not supported in fast_x64");
  rejected(types.bf16(), "f16/bf16 not supported in fast_x64");
  rejected(types.vector(4, types.i32()),
           "SIMD/vector types not supported in fast_x64");
  rejected(types.array(2, types.integer(17)), "unsupported integer width i17");
}

void CheckAssembler() {
  namespace x64 = Agni::x64;
  x64::X64Asm assembler;
  const auto entry = assembler.NewLabel();
  const auto done = assembler.NewLabel();
  assembler.Bind(entry);
  assembler.Jmp(done);
  assembler.Ret();
  assembler.Bind(done);
  assembler.Jmp(entry);
  const auto ok = assembler.FinalizeLabels();
  Require(ok.has_value(), ok ? "" : ok.error());
  // rel32 displacements are relative to the next instruction. The first
  // jump skips one byte, the second jumps back eleven bytes.
  const std::vector<uint8_t> expected = {0xe9, 1,    0,    0,    0,   0xc3,
                                         0xe9, 0xf5, 0xff, 0xff, 0xff};
  Require(assembler.Code() == expected, "signed branch displacements");
  assembler.Jmp(assembler.NewLabel());
  const auto bad = assembler.FinalizeLabels();
  Require(!bad.has_value(), "accepted an unbound label");
  Require(bad.error() == "branch to unbound label", bad.error());
}

void CheckDuplicateSymbol() {
  namespace x64 = Agni::x64;
  x64::ObjBuilder object;
  const auto text = object.AddSection(".text", x64::ObjSectionKind::kText, 16);
  const auto first =
      object.AddSymbol("entry", text, 0, 0, x64::ObjLinkage::kExternal, true);
  Require(first.has_value(), first ? "" : first.error());
  const auto dup =
      object.AddSymbol("entry", text, 0, 0, x64::ObjLinkage::kLocal, true);
  Require(!dup.has_value(), "accepted a duplicate object symbol");
  Require(dup.error() == "duplicate symbol definition: entry", dup.error());
  Require(object.symbols.size() == 1, "registered duplicate object symbol");
}

void CheckBytes(std::string_view fixture, const std::string& bytes,
                std::string_view expected) {
  const auto actual = Agni::HashHex(bytes);
  if (actual != expected) {
    Require(false, std::string(fixture) + " bytes changed, got " + actual);
  }
}

// BLAKE3 over every byte emitted by the pre-split backend at 4b9cc393a.
// Both host systems emit both formats. The hash suite separately decodes
// section tables, visibility, symbols, relocation addends and group records.
void CheckObjects() {
  const auto objects = Agni::x64::FastX64SelftestObjects();
  Require(objects.phi_swap_staged, "parallel PHI swap");
  CheckBytes(
      "coff_bytes", objects.coff_bytes,
      "a61ea16092ce68329e1bcd4d19ccd24562329af6ebc4da7404836e9a33352aa9");
  CheckBytes(
      "elf_bytes", objects.elf_bytes,
      "74646338c9378ffeca2aca808f22e29bca00ad51ebf7be68ddd8743153468fbd");
  CheckBytes(
      "phi_swap_coff", objects.phi_swap_coff,
      "6f007284a731959c7d90b282c2abfe63f7bdf5ba4d0a393880e820dea4f8c446");
  CheckBytes(
      "phi_swap_elf", objects.phi_swap_elf,
      "9b7dde2d2e14c3cba463917703473ec4d1bef340d2350112f61d0ea44412d101");
  CheckBytes(
      "pic_vis_elf", objects.pic_vis_elf,
      "afb36d3bba19bdae28095539f66c0871f3a34a49be7980f749038590c0a0407f");
  CheckBytes(
      "debug_lines_coff", objects.debug_lines_coff,
      "050e3d19181aeab503af407c3bcf8685e36460740ef7064a13065b8f93a1be42");
  CheckBytes(
      "debug_lines_elf", objects.debug_lines_elf,
      "3ed9d495d95c71a9443dfbe0e92373a76acfc1cebc2382989435229d165e2413");
  CheckBytes(
      "bigobj_coff", objects.bigobj_coff,
      "710cef9e86c109662f58f8f330a672c58804a46802f6a6b14f58ddbbbb2fe6c2");
  CheckBytes(
      "elf_xindex", objects.elf_xindex,
      "3bcbf12f3923fa3e7b301730d86f13094ab90bfaca6a9d211c3bc12c0f0e0947");
}

}  // namespace

int main() {
  try {
    CheckEligibility();
    CheckCallingConventions();
    CheckUnsupportedSignatures();
    CheckAssembler();
    CheckDuplicateSymbol();
    CheckObjects();
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  } catch (...) {
    std::fputs("unexpected x64 test failure\n", stderr);
    return 1;
  }
}
