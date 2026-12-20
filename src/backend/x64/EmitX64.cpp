#include "backend/x64/EmitX64.hpp"

#include <chrono>
#include <cstddef>
#include <ratio>
#include <string_view>
#include <utility>

#include "backend/x64/Sink.hpp"
#include "ir/Builder.hpp"
#include "lowering/api/ErrorTraces.hpp"
#include "lowering/api/Lower.hpp"
#include "lowering/api/Options.hpp"
#include "model/Program.hpp"
#include "partition/Partition.hpp"
#include "target.hpp"

namespace Agni {

bool FastX64Eligible(const TargetDescription& target, int opt_level,
                     const LoweringOptions& options, const Cgu& cgu,
                     bool emit_llvm, bool thin_lto, bool check_sinks) {
  if (opt_level != 0 || emit_llvm || thin_lto || check_sinks) {
    return false;
  }
  if (std::string_view(target.arch) != "x86_64") {
    return false;
  }
  const std::string_view os(target.os);
  if (os != "windows" && os != "linux") {
    return false;
  }
  if (options.debug == LoweringOptions::Debug::Full ||
      options.address_sanitizer || options.thread_sanitizer ||
      !options.fuzz_target.empty() || options.dll_export ||
      options.type_fault || options.width_fault || options.verify_fault ||
      options.fatal_fault || !options.abi_symbol.empty() ||
      Lowering::ErrorTracesEnabled()) {
    return false;
  }
  if (cgu.whole_program) {
    return false;
  }
  return true;
}

FastX64Result EmitCguFastX64(const Program& program, const Partition& partition,
                             size_t cgu, const LoweringOptions& options) {
  FastX64Result out;
  const bool is_windows = std::string_view(program.m_Target->os) == "windows";
  const bool debug_lines = options.debug == LoweringOptions::Debug::Lines;
  Lowering::IrTypes types;
  x64::FastX64Sink sink(types, is_windows, debug_lines);
  const auto t0 = std::chrono::steady_clock::now();
  auto lowered = Lowering::Lower(program, partition, cgu, options, types, sink);
  const auto t1 = std::chrono::steady_clock::now();
  if (!lowered.ok()) {
    out.supported = false;
    out.failure = lowered.failure;
    out.fallback_reason = std::move(lowered.message);
    out.diagnostic = std::move(lowered.diagnostic);
    return out;
  }
  out.counts = std::move(lowered.counts);
  if (sink.HasError()) {
    out.supported = false;
    out.fallback_reason = sink.UnsupportedReason();
    return out;
  }
  out.object = sink.EmitObjectBytes();
  const auto t2 = std::chrono::steady_clock::now();
  if (sink.HasError()) {
    out.supported = false;
    out.fallback_reason = sink.UnsupportedReason();
    out.object.clear();
    return out;
  }
  out.lowering_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
  out.emit_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
  out.supported = true;
  return out;
}

}  // namespace Agni
