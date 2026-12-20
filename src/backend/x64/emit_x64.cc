#include "backend/x64/emit_x64.h"
#include <chrono>
#include <cstddef>
#include <exception>
#include <new>
#include <string_view>
#include "backend/x64/sink.h"
#include "backend/x64/unsupported.h"
#include "lowering/api/options.h"
#include "lowering/builder.hpp"
#include "lowering/sink.hpp"
#include "lowering/ir.hpp"
#include "codegen/cgu.hpp"
#include "model/program.h"
#include "target.hpp"

namespace crux {

bool FastX64Eligible(const TargetDescription& target, int opt_level,
                       const LoweringOptions& options, const Cgu& cgu, bool emit_llvm,
                       bool thin_lto, bool check_sinks) {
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
    if (options.debug == LoweringOptions::Debug::Full || options.address_sanitizer ||
        options.thread_sanitizer || !options.fuzz_target.empty() || options.dll_export ||
        options.type_fault || options.width_fault || options.verify_fault || options.fatal_fault ||
        !options.abi_symbol.empty() || lowering::error_traces_enabled()) {
        return false;
    }
    if (cgu.whole_program) {
        return false;
    }
    return true;
}

FastX64Result EmitCguFastX64(const Program& program, const Partition& partition, size_t cgu,
                                const LoweringOptions& options) {
    FastX64Result out;
    const bool is_windows = std::string_view(program.target->os) == "windows";
    const bool debug_lines = options.debug == LoweringOptions::Debug::Lines;
    try {
        lowering::IrTypes types;
        x64::FastX64Sink sink(types, is_windows, debug_lines);
        const auto t0 = std::chrono::steady_clock::now();
        out.counts = lowering::lower(program, partition, cgu, options, types, sink);
        const auto t1 = std::chrono::steady_clock::now();
        out.object = sink.EmitObjectBytes();
        const auto t2 = std::chrono::steady_clock::now();
        out.lowering_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        out.emit_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
        out.supported = true;
    } catch (const x64::FastX64Unsupported& e) {
        out.supported = false;
        out.fallback_reason = e.reason;
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& e) {
        out.supported = false;
        out.fallback_reason = e.what();
    }
    return out;
}

}  // namespace crux
