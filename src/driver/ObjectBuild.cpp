#include "driver/ObjectBuild.hpp"

#include <llvm-c/Analysis.h>

#include <cstddef>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include "backend/llvm/Emit.hpp"
#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/Lower.hpp"
#include "backend/llvm/Ownership.hpp"
#include "backend/llvm/Targets.hpp"
#include "backend/x64/EmitX64.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/Dependencies.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/LlvmSession.hpp"
#include "driver/PartitionPlan.hpp"
#include "ir/ArrayPassing.hpp"
#include "lowering/api/ErrorTraces.hpp"
#include "lowering/api/Options.hpp"
#include "model/BodySummaries.hpp"
#include "model/Program.hpp"
#include "model/SummaryStale.hpp"
#include "native_tools.hpp"
#include "noop.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "progress.hpp"
#include "source/SourceFile.hpp"
#include "target.hpp"

namespace Agni {
namespace fs = std::filesystem;

std::expected<int, SummaryStale> EmitObjects(FileSession& session,
                                              const FilePlan& file_plan,
                                              Program& program,
                                              const BodySummaries* summaries) {
  const auto& file_request = session.file_request;
  auto& source = session.source;
  auto& timings = session.timings;
  // H7.0b (D919): `build --emit-obj` lowers and emits every CGU for the
  // selected profile into the `output` directory as `cgu-<i>.o` (COFF / ELF /
  // Mach-O per the triple) and stops: no store, no runtime object, no link, no
  // no-op manifest. The objects reference the runtime (`crux_panic` ..)
  // undefined; linking them is the caller's (H8 owns cross links). Sequential,
  // one LLVM context per CGU.
  const auto fail = [&](std::string code, std::string message) -> int {
    RecordFailure(source, Diagnostic{std::move(code), std::move(message),
                                     {0, 0}, source.Locate({0, 0})});
    return 1;
  };
  session.active = "code_generation";
  const Lowering::ErrorTraceScope error_trace_scope(file_request.error_traces);
  auto planned_cgus =
      TryPlanPartition(program, file_request.opt_level, ReachabilityOptions{});
  if (!planned_cgus) {
    if (planned_cgus.error().m_Kind == ReachabilityError::Kind::SummaryStale) {
      return std::unexpected(SummaryStale{});
    }
    return fail("E9000", planned_cgus.error().m_Message);
  }
  if (!source.m_Diagnostics.empty()) {
    return 1;
  }
  const auto cgus = std::move(*planned_cgus);
  const LoweringOptions lowering_options{file_request.trace_resources,
                                         false,
                                         false,
                                         false,
                                         false,
                                         file_request.debug_level,
                                         file_request.remap,
                                         false,
                                         false,
                                         std::string(),
                                         file_plan.unsafe_checks,
                                         false,
                                         false,
                                         false,
                                         {}};
  std::error_code dir_ec;
  fs::create_directories(file_request.output, dir_ec);
  if (dir_ec) {
    return fail("E9000", "cannot create output directory " +
                             file_request.output.string() + ": " +
                             dir_ec.message());
  }
  SettleLoweringMemos(program);
  const bool allow_fast_obj = file_plan.backend_key == "fast";
  // Same backend choice as the linking build, which sends every CGU through
  // LLVM under the sink check: the emitted objects stay byte-identical to the
  // stored ones.
  const auto sink_check_env = TryEnvironmentValue("AGNI_INTERNAL_SINK_CHECK");
  const bool check_sinks_obj =
      sink_check_env && *sink_check_env == std::optional<std::string>("1");
  std::optional<LlvmFatalScope> emit_obj_fatal;
  bool llvm_ready = false;
  auto ensure_llvm_ready = [&]() -> bool {
    if (llvm_ready) {
      return true;
    }
    const auto api_res = TryGetLlvmApi();
    if (!api_res) {
      RecordFailure(source, Diagnostic{"E9000", api_res.error(), {0, 0},
                                       source.Locate({0, 0})});
      return false;
    }
    emit_obj_fatal.emplace(**api_res);
    if (!InitializeLlvmTarget(file_plan.triple)) {
      RecordFailure(source,
                    Diagnostic{"E9001",
                               "LLVM object generation failed: no LLVM target "
                               "for " +
                                   std::string(file_plan.triple),
                               {0, 0}, source.Locate({0, 0})});
      return false;
    }
    llvm_ready = true;
    return true;
  };
  const progress::Scope codegen_stage(progress::Stage::codegen,
                                      cgus.m_Cgus.size());
  for (std::size_t cgu = 0; cgu < cgus.m_Cgus.size(); ++cgu) {
    const progress::Step step(nullptr);
    if (allow_fast_obj &&
        FastX64Eligible(*file_plan.selected, file_request.opt_level,
                        lowering_options, cgus.m_Cgus[cgu], false,
                        file_plan.thin_lto, check_sinks_obj)) {
      auto fast = EmitCguFastX64(program, cgus, cgu, lowering_options);
      if (!fast.m_Supported &&
          fast.m_Failure != Lowering::LowerFailureKind::None) {
        if (fast.m_Failure == Lowering::LowerFailureKind::SummaryStale) {
          return std::unexpected(SummaryStale{});
        }
        if (fast.m_Failure == Lowering::LowerFailureKind::Diagnostic &&
            fast.m_Diagnostic) {
          const auto& d = *fast.m_Diagnostic;
          const Source& loc_src = d.m_Source ? *d.m_Source : source;
          RecordFailure(source, Diagnostic{d.m_Code, d.m_Message, d.m_Span,
                                           loc_src.Locate(d.m_Span)});
          return 1;
        }
        return fail("E9000", fast.m_FallbackReason);
      }
      if (fast.m_Supported) {
        if (auto wr = TryWriteWholeFile(
                file_request.output / ("cgu-" + std::to_string(cgu) + ".o"),
                fast.m_Object);
            !wr) {
          return fail("E9000", wr.error());
        }
        timings.counters.functions_lowered += fast.m_Counts.m_Functions;
        timings.counters.ir_instructions += fast.m_Counts.m_Instructions;
        ++timings.counters.cgus_built;
        ++timings.counters.fast_cgus;
        continue;
      }
    }
    if (!ensure_llvm_ready()) {
      return 1;
    }
    const auto api_res = TryGetLlvmApi();
    if (!api_res) {
      return fail("E9000", api_res.error());
    }
    LlvmModule built(**api_res);
    Lowering::LowerFailureKind failure = Lowering::LowerFailureKind::None;
    Lowering::LowerDiagnostic diag;
    auto lowered = LowerToLlvm(program, cgus, cgu, lowering_options,
                               built.m_Context, false, nullptr, &failure, &diag);
    if (!lowered) {
      if (failure == Lowering::LowerFailureKind::SummaryStale) {
        return std::unexpected(SummaryStale{});
      }
      if (failure == Lowering::LowerFailureKind::Diagnostic) {
        const Source& loc_src = diag.m_Source ? *diag.m_Source : source;
        RecordFailure(source, Diagnostic{diag.m_Code, diag.m_Message, diag.m_Span,
                                         loc_src.Locate(diag.m_Span)});
        return 1;
      }
      return fail("E9000", lowered.error());
    }
    built.m_Module = *lowered;
    char* message = nullptr;
    if (built.m_Api.m_LlvmVerifyModule(built.m_Module, LLVMReturnStatusAction,
                                   &message)) {
      return fail("E9000",
                  "internal compiler error: LLVM rejected the generated IR: " +
                      TakeLlvmMessage(built.m_Api, message, "no diagnostic") +
                      "; please report");
    } else if (message) {
      built.m_Api.m_LlvmDisposeMessage(message);
    }
    const auto emitted =
        EmitObject(built.m_Module,
                   {file_plan.triple, file_plan.optimize, true, check_sinks_obj,
                    false, false, false, llvm_target_cpu(file_plan.build),
                    llvm_target_features(file_plan.build),
                    file_request.opt_level, file_plan.thin_lto},
                   DriverLlvmPool());
    if (!emitted.m_Error.empty()) {
      return fail("E9001", "LLVM object generation failed: " + emitted.m_Error);
    }
    if (auto wr = TryWriteWholeFile(
            file_request.output / ("cgu-" + std::to_string(cgu) + ".o"),
            emitted.m_Object);
        !wr) {
      return fail("E9000", wr.error());
    }
    ++timings.counters.cgus_built;
    ++timings.counters.llvm_cgus;
  }
  session.checks["code_generation"] = "passed";
  if (!file_request.timings_path.empty()) {
    timings.counters.instance_verdict_hits =
        program.m_InstanceVerdictCheckerHits;
    timings.counters.instance_verdict_misses =
        program.m_InstanceVerdictCheckerMisses;
    timings.counters.split_surface_cutoffs =
        summaries ? summaries->m_SplitSurfaceCutoffs : 0;
    timings.counters.split_surface_invalidations =
        summaries ? summaries->m_SplitSurfaceInvalidations : 0;
    timings.counters.summary_view_edges = program.m_SummaryViewEdges;
    if (auto wr = TryWriteWholeFile(file_request.timings_path,
                                    timings.json(native_tools::IsLlvmMapped()));
        !wr) {
      return fail("E9000", wr.error());
    }
  }
  if (!file_request.emit_deps_path.empty()) {
    if (auto dep = WriteDepfile(
            file_request, file_request.output.string(),
            CollectDependencies(file_request, program,
                                session.models != nullptr, {}));
        !dep) {
      return fail("E9000", dep.error());
    }
  }
  progress::stop();
  source.Report(file_request.json, session.checks, "build", file_request.target,
                std::cout, std::cerr, false, file_request.version);
  if (!file_request.json) {
    std::cout << "Emitted " << cgus.m_Cgus.size() << " object(s) to "
              << file_request.output.string() << '\n';
  }
  return 0;
}
}  // namespace Agni
