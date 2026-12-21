#include "cli/BenchRunner.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "cli/ProgramRun.hpp"
#include "cli/ProjectBuild.hpp"
#include "cli/ProjectOptions.hpp"
#include "cli/ProjectReport.hpp"
#include "cli/Relay.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "support/ToolName.hpp"

namespace Agni::cli {
namespace {
namespace cp = Agni::Project;
namespace fs = std::filesystem;

struct BenchEntry {
  std::string module, name;
  size_t index = 0;
};
struct BenchSampleRun {
  std::vector<double> ns_per_iter;
  uint64_t iters = 0, total_wall_ns = 0, total_cpu_ns = 0, bytes_per_iter = 0;
};
std::expected<std::vector<BenchEntry>, cp::Error> ListBenchEntries(
    const fs::path& binary) {
  const auto listing = Agni::TryCaptureProcess(
      {binary.string(), "--crux-bench-list"}, kProgramOutputLimit);
  if (!listing) {
    return std::unexpected(
        cp::Error("PKG0010", "bench binary did not list its benches: " +
                                 listing.error()));
  }
  if (listing->m_ExitCode) {
    return std::unexpected(cp::Error(
        "PKG0010", "bench binary did not list its benches: " + listing->m_Err));
  }
  std::vector<BenchEntry> entries;
  std::istringstream lines(listing->m_Out);
  for (std::string line; std::getline(lines, line);) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty()) {
      continue;
    }
    const auto tab = line.find('\t');
    if (tab == std::string::npos) {
      return std::unexpected(
          cp::Error("PKG0010", "bench binary listed a malformed line"));
    }
    entries.push_back(
        {line.substr(0, tab), line.substr(tab + 1), entries.size()});
  }
  return entries;
}

std::expected<BenchSampleRun, cp::Error> RunBenchProcess(const fs::path& binary,
                                                         size_t index,
                                                         size_t warmup_ms,
                                                         size_t samples) {
  auto res = Agni::TryCaptureProcess(
      {binary.string(), "--crux-bench-run", std::to_string(index),
       "--warmup-ms", std::to_string(warmup_ms), "--samples",
       std::to_string(samples)},
      kProgramOutputLimit, false, 0, nullptr, nullptr, nullptr, nullptr, false,
      true);
  if (!res) {
    return std::unexpected(cp::Error(
        "PKG0010", "bench #" + std::to_string(index) + " failed: " +
                       res.error()));
  }
  if (res->m_ExitCode != 0) {
    return std::unexpected(cp::Error(
        "PKG0010", "bench #" + std::to_string(index) + " failed: " + res->m_Err));
  }
  BenchSampleRun out;
  std::istringstream lines(res->m_Out);
  for (std::string line; std::getline(lines, line);) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.starts_with("crux-bench-sample ")) {
      std::istringstream ls(line.substr(18));
      size_t idx = 0;
      uint64_t iters = 0, wall = 0;
      if (ls >> idx >> iters >> wall && idx == index && iters > 0) {
        out.iters = iters;
        out.total_wall_ns += wall;
        out.ns_per_iter.push_back(static_cast<double>(wall) /
                                  static_cast<double>(iters));
      }
    } else if (line.starts_with("crux-bench-end ")) {
      std::istringstream ls(line.substr(15));
      size_t idx = 0;
      uint64_t cpu = 0, bpi = 0;
      if (ls >> idx >> cpu >> bpi && idx == index) {
        out.total_cpu_ns = cpu;
        out.bytes_per_iter = bpi;
      }
    }
  }
  if (out.ns_per_iter.empty()) {
    return std::unexpected(cp::Error(
        "PKG0010", "bench #" + std::to_string(index) + " produced no samples"));
  }
  return out;
}

double BenchMedian(std::vector<double> vals) {
  std::sort(vals.begin(), vals.end());
  const size_t n = vals.size();
  return (n % 2 == 1) ? vals[n / 2] : 0.5 * (vals[n / 2 - 1] + vals[n / 2]);
}
}  // namespace

std::expected<int, cp::Error> RunBenchmarks(
    ProjectReport& report, const ProjectBuild& build,
    const Project::FeatureSets& features, const std::string& filter) {
  const auto& options = build.options.bench;
  std::error_code ec;
  fs::path save_path;
  if (!options.save.empty()) {
    save_path = fs::absolute(options.save, ec);
    if (ec) {
      return std::unexpected(
          cp::Error("PKG0002", "cannot resolve --save path"));
    }
  }
  fs::path ab_path;
  if (!options.ab.empty()) {
    ab_path = fs::absolute(options.ab, ec);
    if (ec) {
      return std::unexpected(cp::Error("PKG0002", "cannot resolve --ab path"));
    }
  }
  const auto& max_ratio = options.max_ratio;
  const auto& entry = report.graph->m_Packages.at(report.graph->m_Entry);
  const auto binary = build.effective_build_root /
                      (build.options.build.release ? "release" : "dev") /
                      "bench" / (entry.m_Name + "-bench" + kExecutableSuffix);
  const auto built_res =
      build.CompilePrimary(report, features, binary, CompileKind::kBenchmarks);
  if (!built_res) {
    return std::unexpected(built_res.error());
  }
  const int built = *built_res;
  if (built) {
    report.Emit(built);
    return built;
  }
  if (!report.json && report.compiler) {
    Relay(std::cout, report.compiler->m_Out);
    Relay(std::cerr, report.compiler->m_Err);
  }
  report.compiler.reset();
  const auto all = ListBenchEntries(binary);
  if (!all) {
    return std::unexpected(all.error());
  }
  std::vector<BenchEntry> pending;
  for (const auto& e : *all) {
    if (filter.empty() ||
        (e.module + "::" + e.name).find(filter) != std::string::npos) {
      pending.push_back(e);
    }
  }
  std::vector<BenchEntry> ab_entries;
  if (!ab_path.empty()) {
    if (!fs::exists(ab_path, ec)) {
      return std::unexpected(
          cp::Error("PKG0001", "--ab binary not found: " + ab_path.string()));
    }
    auto listed = ListBenchEntries(ab_path);
    if (!listed) {
      return std::unexpected(listed.error());
    }
    ab_entries = std::move(*listed);
  }
  report.bench_ran = true;
  bool ratio_exceeded = false;
  for (const auto& b : pending) {
    const auto run_res = RunBenchProcess(binary, b.index, 300, 25);
    if (!run_res) {
      return std::unexpected(run_res.error());
    }
    const auto& run = *run_res;
    std::vector<double> sorted = run.ns_per_iter;
    std::sort(sorted.begin(), sorted.end());
    const size_t n = sorted.size();
    const double med = (n % 2 == 1) ? sorted[n / 2]
                                    : 0.5 * (sorted[n / 2 - 1] + sorted[n / 2]);
    const size_t p95_idx = std::min(n - 1, (n * 95) / 100);
    const double p95 = sorted[p95_idx];
    const double min_v = sorted.front();
    std::vector<double> abs_dev;
    abs_dev.reserve(n);
    for (double x : sorted) {
      abs_dev.push_back(x >= med ? x - med : med - x);
    }
    const double mad = BenchMedian(std::move(abs_dev));
    const double cw = run.total_wall_ns > 0
                          ? static_cast<double>(run.total_cpu_ns) /
                                static_cast<double>(run.total_wall_ns)
                          : 1.0;
    std::optional<double> mbps;
    if (run.bytes_per_iter > 0 && med > 0.0) {
      mbps = (static_cast<double>(run.bytes_per_iter) * 1000.0) / med;
    }
    BenchCaseResult row{b.module, b.name, n,   run.iters, med,
                        p95,      min_v,  mad, cw,        mbps};
    if (cw < 0.9 && !report.json) {
      std::cerr << Agni::k_ToolName << ": warning: bench " << b.module
                << "::" << b.name << " cpu/wall = " << cw
                << " (< 0.9, possible machine contention)\n";
    }
    if (!ab_path.empty()) {
      const BenchEntry* other = nullptr;
      for (const auto& candidate : ab_entries) {
        if (candidate.module == b.module && candidate.name == b.name) {
          other = &candidate;
          break;
        }
      }
      if (!other) {
        for (const auto& candidate : ab_entries) {
          if (candidate.name == b.name) {
            other = &candidate;
            break;
          }
        }
      }
      if (!other) {
        return std::unexpected(
            cp::Error("PKG0010", "--ab binary has no matching bench '" +
                                     b.module + "::" + b.name + "'"));
      }
      constexpr size_t kRounds = 10;
      std::vector<double> ratios;
      ratios.reserve(kRounds);
      for (size_t r = 0; r < kRounds; ++r) {
        std::expected<BenchSampleRun, cp::Error> sa =
            std::unexpected(cp::Error("PKG0010", ""));
        std::expected<BenchSampleRun, cp::Error> sb =
            std::unexpected(cp::Error("PKG0010", ""));
        if ((r & 1) == 0) {
          sa = RunBenchProcess(binary, b.index, 80, 5);
          if (!sa) {
            return std::unexpected(sa.error());
          }
          sb = RunBenchProcess(ab_path, other->index, 80, 5);
          if (!sb) {
            return std::unexpected(sb.error());
          }
        } else {
          sb = RunBenchProcess(ab_path, other->index, 80, 5);
          if (!sb) {
            return std::unexpected(sb.error());
          }
          sa = RunBenchProcess(binary, b.index, 80, 5);
          if (!sa) {
            return std::unexpected(sa.error());
          }
        }
        const double ma = BenchMedian(sa->ns_per_iter);
        const double mb = BenchMedian(sb->ns_per_iter);
        if (mb > 0.0) {
          ratios.push_back(ma / mb);
        }
      }
      if (!ratios.empty()) {
        std::sort(ratios.begin(), ratios.end());
        row.ratio_min = ratios.front();
        row.ratio_max = ratios.back();
        const size_t rn = ratios.size();
        row.ratio_median = (rn % 2 == 1)
                               ? ratios[rn / 2]
                               : 0.5 * (ratios[rn / 2 - 1] + ratios[rn / 2]);
        if (max_ratio && *row.ratio_median > *max_ratio) {
          ratio_exceeded = true;
        }
      }
    }
    if (!report.json) {
      std::cout << "bench " << row.module << "::" << row.name << " ... "
                << row.median_ns << " ns/iter (p95=" << row.p95_ns
                << ", min=" << row.min_ns << ", mad=" << row.mad_ns
                << ", cpu/wall=" << row.cpu_wall_ratio << ")";
      if (row.mb_per_sec) {
        std::cout << " [" << *row.mb_per_sec << " MB/s]";
      }
      if (row.ratio_median) {
        std::cout << " [A/B median=" << *row.ratio_median
                  << "x, range=" << *row.ratio_min << ".." << *row.ratio_max
                  << "x]";
      }
      std::cout << '\n';
    }
    report.bench_cases.push_back(std::move(row));
  }
  if (!save_path.empty()) {
    std::ostringstream saved;
    saved << "{\"bench_cases\":[";
    for (size_t i = 0; i < report.bench_cases.size(); ++i) {
      const auto& b = report.bench_cases[i];
      if (i) {
        saved << ',';
      }
      saved << "{\"module\":" << Agni::Support::JsonString(b.module)
            << ",\"name\":" << Agni::Support::JsonString(b.name)
            << ",\"samples\":" << b.samples
            << ",\"iters_per_sample\":" << b.iters_per_sample
            << ",\"median_ns\":" << b.median_ns << ",\"p95_ns\":" << b.p95_ns
            << ",\"min_ns\":" << b.min_ns << ",\"mad_ns\":" << b.mad_ns
            << ",\"cpu_wall_ratio\":" << b.cpu_wall_ratio << '}';
    }
    saved << "]}\n";
    if (const auto written = Agni::TryWriteWholeFile(save_path, saved.str());
        !written) {
      return std::unexpected(cp::Error("PKG0002", written.error()));
    }
  }
  if (ratio_exceeded) {
    report.Emit(1, "PKG0010",
                "benchmark A/B median ratio exceeded --max-ratio");
    return 1;
  }
  report.Emit(0);
  return 0;
}
}  // namespace Agni::cli
