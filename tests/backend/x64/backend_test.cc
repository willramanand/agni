#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

#include "codegen/cgu.hpp"
#include "backend/x64/emit_x64.h"
#include "object_fixtures.h"
#include "hash.hpp"
#include "lowering/api/options.h"
#include "lowering/ir.hpp"
#include "target.hpp"

namespace {

void Require(bool ok, std::string_view what) {
  if (!ok) {
    throw std::runtime_error(std::string(what));
  }
}

void CheckEligibility() {
  crux::LoweringOptions options;
  crux::Cgu unit;
  const auto eligible = [&](const crux::TargetDescription& target, int opt = 0,
                            bool ir = false, bool lto = false,
                            bool compare = false) {
    return crux::FastX64Eligible(target, opt, options, unit, ir, lto,
                                   compare);
  };
  const crux::lowering::ErrorTraceScope disabled(false);
  int accepted = 0;
  for (const auto& target : crux::target_descriptions()) {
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
    options.debug = crux::LoweringOptions::Debug::Lines;
    Require(eligible(target), "line tables");
    options.debug = crux::LoweringOptions::Debug::Full;
    Require(!eligible(target), "full debug info");
    options.debug = crux::LoweringOptions::Debug::None;
    for (auto flag : {&crux::LoweringOptions::address_sanitizer,
                      &crux::LoweringOptions::thread_sanitizer,
                      &crux::LoweringOptions::dll_export,
                      &crux::LoweringOptions::type_fault,
                      &crux::LoweringOptions::width_fault,
                      &crux::LoweringOptions::verify_fault,
                      &crux::LoweringOptions::fatal_fault}) {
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
    const crux::lowering::ErrorTraceScope enabled(true);
    Require(!eligible(target), "error traces");
  }
  Require(accepted == 2, "expected both supported x64 targets");
}

void CheckBytes(std::string_view fixture, const std::string& bytes,
                std::string_view expected) {
  const auto actual = crux::hash_hex(bytes);
  if (actual != expected) {
    throw std::runtime_error(std::string(fixture) + " bytes changed, got " +
                             actual);
  }
}

// BLAKE3 over every byte emitted by the pre-split backend at 4b9cc393a.
// Both host systems emit both formats. The hash suite separately decodes
// section tables, visibility, symbols, relocation addends and group records.
void CheckObjects() {
  const auto objects = crux::x64::FastX64SelftestObjects();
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
    CheckObjects();
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
