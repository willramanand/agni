#include "driver/EmitBatch.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "backend/IrFailure.hpp"
#include "backend/llvm/Emit.hpp"
#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/SinkCheck.hpp"
#include "backend/llvm/Targets.hpp"
#include "backend/x64/EmitX64.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "cache/CguKeys.hpp"
#include "cache/Products.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/CguArtifacts.hpp"
#include "driver/EmitUnit.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/IrFaultPlan.hpp"
#include "driver/LlvmSession.hpp"
#include "driver/OutputPlan.hpp"
#include "ffi/CHeader.hpp"
#include "ir/ArrayPassing.hpp"
#include "lowering/api/Emit.hpp"
#include "lowering/api/Options.hpp"
#include "model/Function.hpp"
#include "model/SummaryStale.hpp"
#include "native_tools.hpp"
#include "noop.hpp"
#include "partition/Partition.hpp"
#include "platform/Crash.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "progress.hpp"
#include "source/SourceFile.hpp"
#include "stage_timer.hpp"
#include "support/count/ParseCount.hpp"
#include "target.hpp"

namespace Agni {
namespace {
CrashEnvelope MakeCrashEnvelope(FileSession& session, IrFault fault) {
  const auto& file_request = session.file_request;
  auto& source = session.source;
  const auto& active = session.active;
  const auto& checks = session.checks;
  // D24: from here to the object, an LLVM fatal error or a crash ends the
  // process with this E9001 report, formatted now so the handlers only write
  // it.
  const auto report_text = [&](const std::string& message) {
    auto failed = checks;
    failed[active] = "failed";
    source.m_Diagnostics.push_back({"E9001", message, {0, 0}, std::nullopt});
    std::ostringstream text;
    source.Report(file_request.json, failed, "build", file_request.target, text,
                  text, false, file_request.version);
    source.m_Diagnostics.pop_back();
    return text.str();
  };
  CrashEnvelope envelope;
  envelope.m_Fd = file_request.json ? 1 : 2;
  envelope.m_Json = file_request.json;
  envelope.m_RefaultForTest = fault == IrFault::LlvmFatalRefault;
  envelope.m_Crash = report_text(
      "internal compiler error: compiler crashed during code generation; "
      "please report");
  const std::string reason_mark = "@crux-llvm-reason@";
  const auto fatal =
      report_text("internal compiler error: LLVM failed: " + reason_mark +
                  "; please report");
  const auto reason_at = fatal.find(reason_mark);
  envelope.m_FatalPrefix = fatal.substr(0, reason_at);
  envelope.m_FatalSuffix = fatal.substr(reason_at + reason_mark.size());

  return envelope;
}

std::uint64_t CguWeight(const FileRequest& file_request, const Partition& cgus,
                        std::size_t cgu_index) {
  std::uint64_t weight = 0;
  for (const auto& entry : cgus.m_Cgus[cgu_index].m_Fns) {
    const Function& f = *entry.m_Function;
    if ((f.m_Test && !file_request.test_build) ||
        (f.m_Bench && !file_request.bench_build && !file_request.test_build) ||
        f.m_CAbi == Function::CAbi::Extern || f.m_Builtin) {
      continue;
    }
    const std::uint64_t span =
        f.m_Span.m_End > f.m_Span.m_Start
            ? static_cast<std::uint64_t>(f.m_Span.m_End - f.m_Span.m_Start)
            : 0;
    weight += span + 64;
  }
  return weight;
}
}  // namespace

std::expected<void, SummaryStale> EmissionBatch::Run(
    FileSession& session, std::optional<progress::Scope>& codegen_stage) const {
  const auto& file_request = session.file_request;
  auto& source = session.source;
  auto& timings = session.timings;
  const auto fault = fault_plan.Mode();
  const auto cgu_count = cgus.m_Cgus.size();
  const bool copying = cgus.m_CrossUnitInline;
  const LoweringOptions lowering_options{
      file_request.trace_resources,
      fault == IrFault::Type,
      fault == IrFault::Width,
      fault == IrFault::Verify,
      LlvmFatalFault(fault),
      file_request.debug_level,
      file_request.remap,
      file_plan.address_sanitizer,
      file_plan.thread_sanitizer,
      file_plan.fuzzer
          ? FuzzTargetFunction(program, file_request.fuzz_target)->m_LinkName
          : std::string(),
      file_plan.unsafe_checks,
      file_request.test_build,
      file_request.bench_build,
      (file_request.library_kind == "shared" ||
       file_request.library_kind == "reloadable") &&
          std::string_view(file_plan.selected->os) == "windows",
      library_header.m_AbiSymbol};
  const auto sink_check_env = TryEnvironmentValue("AGNI_INTERNAL_SINK_CHECK");
  const bool check_sinks_enabled =
      sink_check_env && *sink_check_env == std::optional<std::string>("1");
  // A module LLVM rejects is a compiler bug (E9000): reported with a bounded
  // excerpt, its text (TextSink: the built module discards local names) kept,
  // bounded, as the slot's one failed-module.ll.
  const auto reject = [&](const std::string& diagnostic,
                          const std::string& text) {
    const auto dump = FailedIrPath(cache);
    std::string saved;
    if (auto wr = TryWriteWholeFile(staged_ir, text); !wr) {
      saved = "; IR not saved: " + wr.error();
    } else if (auto pub = TryPublishFile(staged_ir, dump); !pub) {
      saved = "; IR not saved: " + pub.error();
    } else {
      saved = "; IR saved to " + dump.string();
    }
    const auto excerpt = IrErrorExcerpt(diagnostic, staged_ir.string(),
                                          dump.filename().string());
    RecordFailure(
        source,
        Diagnostic{
            "E9000",
            "internal compiler error: LLVM rejected the generated IR: " +
                (excerpt.empty() ? std::string("no diagnostic") : excerpt) +
                saved + "; please report",
            {0, 0}, source.Locate({0, 0})});
  };
  auto envelope = MakeCrashEnvelope(session, fault);
  // Nothing to build (every object reused, the executable stale or missing), OR
  // every missed CGU handled by fast_x64: LLVM-C.dll is loaded lazily ONLY when
  // at least one CGU requires LLVM!
  std::optional<CrashGuard> crash_guard;
  std::optional<LlvmFatalScope> fatal_scope;
  if (!artifacts.misses.empty()) {
    StageScope setup("lowering_setup");
    crash_guard.emplace(std::move(envelope));
    SettleLoweringMemos(program);
  }
  // Test-only: AGNI_INTERNAL_IR_FAULT_CGU=k moves the llvm-fatal / llvm-crash /
  // llvm-abort fault into CGU k (an index past the last injects nothing).
  // Default: llvm-fatal in the entry CGU, crash and abort in CGU 0.
  std::size_t crash_cgu = 0;
  std::size_t fatal_cgu = static_cast<std::size_t>(
      std::find_if(cgus.m_Cgus.begin(), cgus.m_Cgus.end(),
                   [](const Cgu& unit) { return unit.m_Entry; }) -
      cgus.m_Cgus.begin());
  if (const auto chosen_env = TryEnvironmentValue("AGNI_INTERNAL_IR_FAULT_CGU");
      chosen_env && *chosen_env) {
    if (const auto index = Agni::ParseCount(**chosen_env)) {
      crash_cgu = fatal_cgu = *index;
    }
  }
  std::vector<CguOutcome> outcomes(cgu_count);
  const auto options_for = [&](std::size_t cgu) {
    auto options = lowering_options;
    options.m_FatalFault = LlvmFatalFault(fault) && cgu == fatal_cgu;
    return options;
  };
  const UnitEmission emission{
      file_request, file_plan, fault_plan, program, cgus,
      staging,      staged_ir, staged_irs, secret,  check_sinks_enabled,
      crash_cgu};
  const auto build_cgu = [&](std::size_t cgu, bool run_slow_spin) {
    return emission.EmitLlvm(cgu, options_for(cgu), run_slow_spin,
                             outcomes[cgu]);
  };
  codegen_stage.emplace(progress::Stage::codegen, artifacts.misses.size());
  progress::add(progress::state.cached, cgu_count - artifacts.misses.size());
  if (!artifacts.misses.empty()) {
    // R10.3: schedule missed CGUs in Longest Processing Time first (LPT) order
    // across all opt levels so heavy instance shards or large modules never
    // tail the pool.
    std::vector<std::uint64_t> miss_weights(cgus.m_Cgus.size(), 0);
    for (const std::size_t cgu : artifacts.misses) {
      miss_weights[cgu] = CguWeight(file_request, cgus, cgu);
    }
    std::stable_sort(artifacts.misses.begin(), artifacts.misses.end(),
                     [&](std::size_t a, std::size_t b) {
                       return miss_weights[a] > miss_weights[b];
                     });

    // Phase 5A: partition missed CGUs into fast_x64 candidates vs LLVM CGUs.
    // Run fast_x64 first without touching LLVM-C.dll; any CGU that hits an
    // unsupported construct seamlessly joins `llvm_misses`.
    const bool allow_fast =
        file_plan.backend_key == "fast" && fault == IrFault::None;
    std::vector<std::size_t> fast_candidates;
    std::vector<std::size_t> llvm_misses;
    for (const std::size_t cgu : artifacts.misses) {
      if (allow_fast &&
          FastX64Eligible(*file_plan.selected, file_request.opt_level,
                          options_for(cgu), cgus.m_Cgus[cgu],
                          file_request.emit_llvm, file_plan.thin_lto,
                          check_sinks_enabled)) {
        fast_candidates.push_back(cgu);
      } else {
        llvm_misses.push_back(cgu);
      }
    }
    bool slow_spin_done = false;
    timings.measure("cgu_codegen", [&] {
      if (!fast_candidates.empty()) {
        const std::size_t fast_workers = DefaultCodegenWorkers(
            fast_candidates.size(), file_request.opt_level, file_request.jobs);
        (void)RunFrontendPool(
            fast_workers, fast_candidates.size(), [&](std::size_t idx) {
              const std::size_t cgu = fast_candidates[idx];
              auto& outcome = outcomes[cgu];
              const auto started = std::chrono::steady_clock::now();
              auto res = EmitCguFastX64(program, cgus, cgu, options_for(cgu));
              if (!res.m_Supported &&
                  res.m_Failure != Lowering::LowerFailureKind::None) {
                if (res.m_Failure == Lowering::LowerFailureKind::SummaryStale) {
                  outcome.summary_stale = true;
                  return false;
                }
                if (res.m_Failure == Lowering::LowerFailureKind::Diagnostic &&
                    res.m_Diagnostic) {
                  outcome.diagnostic = std::move(res.m_Diagnostic);
                  return false;
                }
                outcome.internal_error = std::move(res.m_FallbackReason);
                return false;
              }
              if (res.m_Supported) {
                double spin_ms = 0.0;
                if (cgu == artifacts.misses.front()) {
                  const auto spin_started = std::chrono::steady_clock::now();
                  RunSlowIrHook();
                  spin_ms = ElapsedMs(spin_started);
                }
                const progress::Step step(nullptr);
                if (auto wr = TryWriteWholeFile(staging / ObjectName(cgu),
                                                res.m_Object);
                    !wr) {
                  outcome.internal_error = wr.error();
                  return false;
                }
                outcome.digest = ProductDigest(secret, res.m_Object);
                outcome.size = res.m_Object.size();
                outcome.counts = std::move(res.m_Counts);
                outcome.llvm_ir_ms = res.m_LoweringMs + spin_ms;
                outcome.object_generation_ms = res.m_EmitMs;
                outcome.fast_x64_ms = ElapsedMs(started);
                outcome.fast_used = true;
                outcome.ran = true;
              } else {
                outcome.fast_fallback_reason = std::move(res.m_FallbackReason);
              }
              return true;
            });
        bool fast_failed = false;
        for (std::size_t idx = 0; idx < fast_candidates.size(); ++idx) {
          const std::size_t cgu = fast_candidates[idx];
          if (outcomes[cgu].summary_stale ||
              outcomes[cgu].diagnostic.has_value() ||
              outcomes[cgu].internal_error.has_value()) {
            // Do not fall back to LLVM on a stale summary or internal lowering
            // error.
            fast_failed = true;
          } else if (!outcomes[cgu].fast_used) {
            llvm_misses.push_back(cgu);
          } else if (cgu == artifacts.misses.front()) {
            slow_spin_done = true;
          }
        }
        if (fast_failed) {
          llvm_misses.clear();
        }
      }
      if (!llvm_misses.empty()) {
        // Lazy LLVM-C.dll load + target setup ONLY when needed!
        {
          StageScope llvm_setup("cgu_codegen.llvm_setup");
          const auto api_res = TryGetLlvmApi();
          if (!api_res) {
            RecordFailure(source,
                          Diagnostic{"E9000", api_res.error(), {0, 0},
                                     source.Locate({0, 0})});
            return;
          }
          fatal_scope.emplace(**api_res);
          InitializeLlvmTarget(file_plan.triple);
          if (file_plan.fuzzer) {
            // D81: the `sancov-module` options are process-global cl::opts.
            InitializeFuzzerCoverage();
          }
        }
        std::stable_sort(llvm_misses.begin(), llvm_misses.end(),
                         [&](std::size_t a, std::size_t b) {
                           return miss_weights[a] > miss_weights[b];
                         });
        const std::size_t workers = DefaultCodegenWorkers(
            llvm_misses.size(), file_request.opt_level, file_request.jobs);
        if (workers > 1) {
          WarmLlvmParallelEmit(
              {file_plan.triple, file_plan.optimize, true, false,
               file_plan.address_sanitizer, file_plan.fuzzer,
               file_plan.thread_sanitizer, llvm_target_cpu(file_plan.build),
               llvm_target_features(file_plan.build), file_request.opt_level,
               file_plan.thin_lto},
              DriverLlvmPool());
        }
        // Codegen lowers recursive AST/ConstEval/Borrow/Type graphs sized for
        // the 256 MiB frontend stack (matching `-j 1`); use RunFrontendPool
        // so parallel `-j N` builds never overflow an 8 MiB worker stack.
        (void)RunFrontendPool(
            workers, llvm_misses.size(), [&](std::size_t idx) {
              const std::size_t cgu = llvm_misses[idx];
              const progress::Step step(nullptr);
              return build_cgu(cgu, !slow_spin_done && idx == 0);
            });
      }
    });
    // Report stale summaries and internal errors before scheduled outcome
    // checks so skipped LLVM/pool CGUs (!outcome.ran) never mask an earlier or
    // later failure.
    if (!source.m_Diagnostics.empty()) {
      return {};
    }
    for (const std::size_t cgu : artifacts.misses) {
      if (outcomes[cgu].summary_stale) {
        return std::unexpected(SummaryStale{});
      }
    }
    for (const std::size_t cgu : artifacts.misses) {
      if (outcomes[cgu].diagnostic.has_value()) {
        const auto& d = *outcomes[cgu].diagnostic;
        const Source& loc_src = d.m_Source ? *d.m_Source : source;
        RecordFailure(source,
                      Diagnostic{d.m_Code, d.m_Message, d.m_Span,
                                 loc_src.Locate(d.m_Span)});
        return {};
      }
    }
    for (const std::size_t cgu : artifacts.misses) {
      if (outcomes[cgu].internal_error.has_value()) {
        RecordFailure(source,
                      Diagnostic{"E9000", *outcomes[cgu].internal_error, {0, 0},
                                 source.Locate({0, 0})});
        return {};
      }
    }
    for (std::size_t miss = 0; miss < artifacts.misses.size(); ++miss) {
      const std::size_t cgu = artifacts.misses[miss];
      const auto& outcome = outcomes[cgu];
      timings.stages["llvm_ir"] += outcome.llvm_ir_ms;
      timings.stages["object_generation"] += outcome.object_generation_ms;
      timings.stages["llvm_passes"] += outcome.llvm_passes_ms;
      timings.stages["llvm_mc_emit"] += outcome.llvm_mc_emit_ms;
      if (outcome.fast_x64_ms > 0) {
        timings.stages["fast_x64"] += outcome.fast_x64_ms;
      }
      if (check_sinks_enabled) {
        timings.stages["sink_check"] += outcome.sink_check_ms;
      }
      timings.counters.functions_lowered += outcome.counts.m_Functions;
      timings.counters.ir_instructions += outcome.counts.m_Instructions;
      if (!outcome.parse_error.empty()) {
        reject(outcome.parse_error, outcome.faulted_text);
        return {};
      }
      if (!outcome.verify_error.empty()) {
        auto text = LlvmIr(program, cgus, cgu, options_for(cgu));
        if (!text.Ok()) {
          if (text.SummaryStale()) {
            return std::unexpected(SummaryStale{});
          }
          if (text.HasDiagnostic()) {
            const auto& d = *text.m_Diagnostic;
            const Source& loc_src = d.m_Source ? *d.m_Source : source;
            RecordFailure(source, Diagnostic{d.m_Code, d.m_Message, d.m_Span,
                                             loc_src.Locate(d.m_Span)});
            return {};
          }
          RecordFailure(source,
                        Diagnostic{"E9000", text.m_Message, {0, 0},
                                   source.Locate({0, 0})});
          return {};
        }
        reject("error: " + outcome.verify_error, text.m_Text);
        return {};
      }
      if (!outcome.sink_mismatch.empty()) {
        // A disagreement is a compiler bug whatever its class; a class the
        // audit already knows is named so it never reads as a new one.
        const auto known = KnownSinkDifference(outcome.sink_mismatch);
        std::string message = "internal compiler error: IR sinks disagree: ";
        if (!known.empty()) {
          message += "known " + known + ": ";
        }
        message += outcome.sink_mismatch;
        message += "; please report";
        RecordFailure(source,
                      Diagnostic{"E9000", std::move(message), {0, 0},
                                 source.Locate({0, 0})});
        return {};
      }
      if (!outcome.emit_error.empty()) {
        fatal_scope.reset();
        crash_guard.reset();
        RecordFailure(
            source,
            Diagnostic{"E9001",
                       "LLVM object generation failed: " + outcome.emit_error,
                       {0, 0}, source.Locate({0, 0})});
        return {};
      }
      if (!outcome.ran) {
        // Unreachable: a CGU is skipped only above a failed one, reported
        // above.
        RecordFailure(
            source,
            Diagnostic{"E9000",
                       "internal compiler error: CGU " + std::to_string(cgu) +
                           " was not built; please report",
                       {0, 0}, source.Locate({0, 0})});
        return {};
      }
      artifacts.digests[cgu] = outcome.digest;
      artifacts.sizes[cgu] = outcome.size;
      artifacts.objects[cgu] = staging / ObjectName(cgu);
      ++timings.counters.cgus_built;
      if (outcome.fast_used) {
        ++timings.counters.fast_cgus;
      } else {
        ++timings.counters.llvm_cgus;
      }
      if (copying) {
        // What this lowering referenced, answered against this program state.
        artifacts.callees[cgu] = outcome.counts.m_CrossUnitCallees;
        const std::size_t cgu_unit =
            (cgus.m_Cgus[cgu].m_WholeProgram || cgus.m_Cgus[cgu].m_Instances)
                ? SIZE_MAX
                : cgus.m_Cgus[cgu].m_Unit;
        artifacts.keys[cgu] =
            CopyKey(secret, artifacts.base_keys[cgu], program, cgus,
                    *artifacts.callees[cgu], unit_input, cgu_unit);
      }
    }
    if (file_request.explain_cache) {
      const progress::Hold quiet;
      std::cerr << "[cache] codegen backend=" << file_plan.backend_key
                << " fast_cgus=" << timings.counters.fast_cgus
                << " llvm_cgus=" << timings.counters.llvm_cgus
                << " llvm_loaded=" << (native_tools::IsLlvmMapped() ? "1" : "0")
                << '\n';
      for (const std::size_t cgu : artifacts.misses) {
        if (!outcomes[cgu].fast_fallback_reason.empty()) {
          std::cerr << "[cache] cgu " << cgu << " fast_x64 fallback -> llvm: "
                    << outcomes[cgu].fast_fallback_reason << '\n';
        }
      }
    }
  }
  fatal_scope.reset();
  crash_guard.reset();
  return {};
}
}  // namespace Agni
