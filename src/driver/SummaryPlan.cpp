#include "driver/SummaryPlan.hpp"

#include <expected>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>
#include <utility>

#include "backend/IrFailure.hpp"
#include "cache/KeyFile.hpp"
#include "cache/StdlibCache.hpp"
#include "cache/StdlibSummaries.hpp"
#include "cache/Summary.hpp"
#include "cache/SummaryFiles.hpp"
#include "cache/SummaryFormat.hpp"
#include "cache/SummaryReach.hpp"
#include "daemon/MetadataCache.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/NoopProbe.hpp"
#include "driver/PartitionStrategy.hpp"
#include "driver/SnapshotPlan.hpp"
#include "model/BodySummaries.hpp"
#include "noop.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "progress.hpp"
#include "target.hpp"

namespace Agni {
namespace fs = std::filesystem;

namespace {
fs::path AbsolutePath(const fs::path& path) {
  std::error_code ec;
  const auto abs = fs::absolute(path, ec);
  return ec ? path : abs;
}
}  // namespace

SummaryPlan::SummaryPlan(const fs::path& cache_root, fs::path slot)
    : request_slot(std::move(slot)),
      summary_file(AbsolutePath(cache_root / request_slot / "summaries")),
      summary_size_file(
          AbsolutePath(cache_root / request_slot / "summaries.size")) {}

std::expected<void, std::string> SummaryPlan::Read(
    const FileRequest& file_request, const FilePlan& file_plan,
    const BuildIdentity& build_identity, const NoopProbe& input_probe,
    SnapshotPlan& snapshots, Timings& timings, SummaryOptions options) {
  auto& summaries = bodies;
  // P2 b4 (src/cache/summary.h): module summaries on builds that reach the CGU
  // store; every mode that reads checked bodies elsewhere (layout / lint / docs
  // / header / emit-obj / panic gate / borrow facts / O2's whole-program CGU)
  // runs without them. P2 a4b (D-P2.32): --release too, keeping the bodies O2
  // per-module CGUs copied checked.
  if (!options.warm && file_request.command != "check" &&
      !(file_plan.optimize && GetO2Cgus() == O2Cgus::kWhole) &&
      !file_request.emit_obj && !file_request.emit_llvm &&
      options.fault == IrFault::None && !file_plan.library &&
      file_request.header_path.empty() && file_request.layout_path.empty() &&
      !file_request.lint_check && !file_request.doc_check &&
      !file_request.check_conventions && !file_request.doc_command &&
      !file_plan.fuzzer && file_request.panic_gate.entries.empty() &&
      file_request.panic_gate.allowlist_path.empty() &&
      file_request.test_modules_path.empty() &&
      [&] {
        const auto env = TryEnvironmentValue("AGNI_INTERNAL_BORROW_FACTS");
        return !env || !*env;
      }() &&
      [&] {
        const auto env = TryEnvironmentValue("AGNI_INTERNAL_SUMMARIES");
        return !env || *env != "off";
      }()) {
    summaries.emplace();
    summaries->m_Read =
        !options.retry && !file_request.no_incremental;  // still recorded
    summaries->m_Trace =
        file_request.explain_cache || !file_request.timings_path.empty();
    if (!summaries->m_Read) {
      summaries->m_Miss = options.retry ? "stale_retry" : "bypassed";
    }
    summaries->m_Context =
        build_identity.compiler_identity + "\n" +
        target_description_json(*file_plan.selected) +
        "\ncommand=" + file_request.command +
        (file_request.test_build ? " test" : "") +
        (file_request.bench_build ? " bench" : "") +
        "\nconditions=" + build_conditions_key(file_plan.build) +
        "\nsanitize=" + file_plan.sanitize_key +
        "\nunsafe=" + file_plan.unsafe_checks_key +
        "\nrelease=" + (file_plan.optimize ? O2CgusName(GetO2Cgus()) : "0") +
        (file_request.opt_level == 1 || file_request.opt_level == 3
             ? "\nopt=" + file_plan.option
             : std::string()) +
        (file_plan.lto_key.empty() ? std::string()
                                   : "\nlto=" + file_plan.lto_key);
    // Every input-manifest context field too (borrow-work-scale, limits, stack
    // size): what can change a check's outcome must change the prediction.
    for (const auto& field : noop_context_fields(build_identity.request)) {
      summaries->m_Context += '\n' + std::to_string(field.size()) + ':' + field;
    }
    if (input_probe.secret_value) {
      summaries->m_Secret = *input_probe.secret_value;
    } else {
      auto loaded = LoadOrCreateCacheSecret();
      if (!loaded) {
        return std::unexpected(loaded.error());
      }
      summaries->m_Secret = *loaded;
    }
    summaries->m_StdContext =
        StdSummaryContext(file_request, file_plan, build_identity);
    snapshots.EnsureStdCache(file_request, summaries->m_Secret);
    snapshots.std_ctx_key = StdlibCache::SummaryContextKey(
        summaries->m_Secret, summaries->m_StdContext);
    // Slice 2: read before the load, so recorded body spans can skip lexing.
    if (summaries->m_Read) {
      std::expected<void, std::string> links_result;
      timings.measure("summary_read", [&] {
        links_result =
            try_check_cache_links(file_request.cache_root, request_slot);
        if (!links_result) {
          return;
        }
        if (auto cached_sum =
                DaemonLookupSummaryFile(summary_file, summaries->m_Secret)) {
          summaries->m_Loaded = std::move(*cached_sum);
        } else if (auto file = ReadSummaries(summaries->m_Secret, summary_file,
                                             summary_size_file)) {
          DaemonStoreSummaryFile(summary_file, summaries->m_Secret, *file);
          summaries->m_Loaded = std::move(*file);
        } else if (summaries->m_Trace) {
          std::error_code ec;
          summaries->m_Miss = !fs::exists(summary_file, ec) && !ec
                                ? "missing_file"
                                : "invalid_file";
        }
        // When `std.cxmod` snapshot is active, leave `std_loaded` off so any
        // unhydrated stdlib units check with complete bodies and publish a 100%
        // self-contained snapshot (avoiding partial/skipped bodies in
        // `std.cxmod`).
        if (snapshots.std_cache && snapshots.std_cache->Enabled() &&
            !snapshots.std_snapshot_want) {
          if (auto std_sum =
                  snapshots.std_cache->LoadSummaries(snapshots.std_ctx_key)) {
            summaries->m_StdLoaded = std::move(*std_sum);
          }
        }
      });
      if (!links_result) {
        return links_result;
      }
    }
    summaries->Index();
  }
  return {};
}
std::expected<void, std::string> SummaryPlan::Publish(
    const FileRequest& file_request, SnapshotPlan& snapshots, Timings& timings,
    const SummaryProducts& products) {
  // P2 b4: this build's summaries (every unit no plain body tainted), beside
  // the input manifest's slot; unchanged bytes are left alone.
  if (!bodies) return {};
  auto& summaries = bodies;
  std::expected<void, std::string> result;
  timings.measure("summary_write", [&] {
    if (const auto links_ok =
            try_check_cache_links(file_request.cache_root, request_slot);
        !links_ok) {
      result = links_ok;
      return;
    }
    // a4b: what this build's O2 CGUs copied (built or recorded) stays checked.
    const auto copied =
        CollectSummaryCopies(products.program, products.cgus, products.callees);
    const auto collected_sum =
        CollectSummaries(products.program, products.unit_inputs, &copied);
    if (summaries->m_Trace) {
      auto report =
          summaries->Report(products.program, file_request.explain_cache);
      timings.counters.units_tainted = report.m_UnitsTainted;
      timings.counters.fns_tainted = report.m_FnsTainted;
      timings.summary_json = std::move(report.m_Json);
      if (file_request.explain_cache) {
        const progress::Hold quiet;
        std::cerr << report.m_Explanation;
      }
    }
    const auto text = FormatSummaries(summaries->m_Secret, collected_sum);
    const auto current = ReadBounded(summary_file, text.size() + 1);
    if (current.m_Status != BoundedRead::Status::Ok || current.m_Text != text) {
      std::error_code ec;
      fs::create_directories(summary_file.parent_path(), ec);
      if (auto wr = TryReplaceFileContents(summary_file, text); !wr) {
        result = std::unexpected(wr.error());
        return;
      }
    }
    DaemonStoreSummaryFile(summary_file, summaries->m_Secret, collected_sum);
    // The size sidecar bounds the next build's pre-load read (cache/summary.h).
    const auto size_text = FormatSummarySize(summaries->m_Secret, text.size());
    const auto sized = ReadBounded(summary_size_file, size_text.size() + 1);
    if (sized.m_Status != BoundedRead::Status::Ok || sized.m_Text != size_text) {
      if (auto wr = TryReplaceFileContents(summary_size_file, size_text); !wr) {
        result = std::unexpected(wr.error());
        return;
      }
    }
    const auto reach_text =
        FormatSummaryReach(summaries->m_Secret, products.program, *summaries,
                           products.summary_reach);
    const auto reached =
        ReadBounded(products.summary_reach_file, reach_text.size() + 1);
    if (reached.m_Status != BoundedRead::Status::Ok || reached.m_Text != reach_text) {
      if (auto wr =
              TryReplaceFileContents(products.summary_reach_file, reach_text);
          !wr) {
        result = std::unexpected(wr.error());
        return;
      }
    }
    if (auto parsed_reach = ParseSummaryReach(summaries->m_Secret, reach_text,
                                              reach_text.size() + 1)) {
      DaemonStoreSummaryReach(products.summary_reach_file, summaries->m_Secret,
                              *parsed_reach);
    }
    if (products.use_store && snapshots.std_cache &&
        snapshots.std_cache->Enabled()) {
      const auto fresh_std_sum = CollectStdSummaries(
          products.program, products.cgus, products.unit_inputs, &copied);
      if (!fresh_std_sum.m_Units.empty()) {
        const auto fresh_std_reach =
            CollectStdSummaryReach(products.program, *summaries,
                                   products.summary_reach, products.std_reach);
        snapshots.std_cache->PublishSummaries(snapshots.std_ctx_key,
                                              fresh_std_sum, fresh_std_reach);
      }
    }
  });
  return result;
}
}  // namespace Agni
