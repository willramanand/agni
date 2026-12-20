#include "cli/unit_test_runner.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/concurrency/worker_limits.h"
#include "base/concurrency/worker_pool.h"
#include "cli/program_run.h"
#include "cli/project_build.h"
#include "cli/project_options.h"
#include "cli/project_report.h"
#include "cli/relay.h"
#include "cli/symbolize_support.h"
#include "diagnostic_render.hpp"
#include "package/error.h"
#include "package/features.h"
#include "platform/subprocess.h"
#include "progress.hpp"
#include "support/count/ParseCount.hpp"

namespace crux::cli {
namespace {
namespace cp = crux::project;
namespace fs = std::filesystem;

// The `agni test` progress summary (stderr, progress on only): counts, wall
// time, and the slowest tests by begin-to-end time as the watch saw it.
void PrintTestSummary(
    size_t passed, size_t failed, size_t skips,
    std::chrono::steady_clock::duration wall,
    const std::vector<size_t>& pending, const std::vector<std::string>& labels,
    const std::vector<std::optional<std::chrono::steady_clock::time_point>>&
        began,
    const std::vector<std::optional<std::chrono::steady_clock::time_point>>&
        ended) {
  const auto seconds = [](std::chrono::steady_clock::duration spent) {
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(spent).count();
    return ms < 1000 ? std::to_string(ms) + " ms"
                     : std::to_string(ms / 1000) + "." +
                           std::to_string(ms / 100 % 10) + "s";
  };
  std::vector<std::pair<std::chrono::steady_clock::duration, size_t>> times;
  for (const size_t index : pending) {
    if (began[index] && ended[index] && *ended[index] >= *began[index]) {
      times.emplace_back(*ended[index] - *began[index], index);
    }
  }
  constexpr size_t kSlowest = 3;
  const auto shown = std::min(times.size(), kSlowest);
  std::partial_sort(
      times.begin(), times.begin() + static_cast<std::ptrdiff_t>(shown),
      times.end(),
      [](const auto& a, const auto& b) { return a.first > b.first; });
  std::string line = "progress: tests done: " + std::to_string(passed) +
                     " passed, " + std::to_string(failed) + " failed, " +
                     std::to_string(skips) + " skipped in " + seconds(wall);
  for (size_t i = 0; i < shown; ++i) {
    line += (i ? ", " : "; slowest: ") + labels[times[i].second] + " " +
            seconds(times[i].first);
  }
  crux::progress::print_line(line);
}
}  // namespace

// L3 (D639): builds the unit test binary of the entry package, lists its tests,
// filters by command-line options, and runs parallelizable tests across worker
// threads (default: host core count) followed by `@test::serial` tests on one
// worker; a panic ends that child process, which continues with the remaining
// indices of its batch. Nonzero = build failure (emitted; `report.unit_ran`
// false) or failed test (emitted only with `opts.fail_fast`).
std::expected<int, cp::Error> RunUnitTests(ProjectReport& report,
                                           const ProjectBuild& build,
                                           const project::FeatureSets& features,
                                           const std::string& filter,
                                           std::size_t test_workers) {
  const auto& opts = build.options.test;
  const auto& entry = report.graph->packages.at(report.graph->entry);
  const auto binary = build.effective_build_root /
                      (build.options.build.release ? "release" : "dev") /
                      "tests" / (entry.name + "-tests" + kExecutableSuffix);
  const auto built_res =
      build.CompilePrimary(report, features, binary, CompileKind::kUnitTests);
  if (!built_res) {
    return std::unexpected(built_res.error());
  }
  const int built = *built_res;
  if (built) {
    report.Emit(built);
    return built;
  }
  if (!report.json && report.compiler) {
    Relay(std::cout, report.compiler->out);
    Relay(std::cerr, report.compiler->err);
  }
  report.compiler.reset();
  report.unit_ran = true;
  const auto listing = crux::TryCaptureProcess(
      {binary.string(), "--crux-test-list"}, kProgramOutputLimit);
  if (!listing) {
    return std::unexpected(
        cp::Error("PKG0010", "test binary did not list its tests: " +
                                 listing.error()));
  }
  if (listing->exit_code) {
    return std::unexpected(cp::Error(
        "PKG0010", "test binary did not list its tests: " + listing->err));
  }
  std::vector<UnitTestResult> all;
  std::istringstream lines(listing->out);
  for (std::string line; std::getline(lines, line);) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const auto first = line.find('\t');
    const auto second =
        first == std::string::npos ? first : line.find('\t', first + 1);
    if (second == std::string::npos) {
      return std::unexpected(
          cp::Error("PKG0010", "test binary listed a malformed line"));
    }
    const auto third = line.find('\t', second + 1);
    const auto panics = line.substr(first + 1, second - first - 1);
    const auto name = third == std::string::npos
                          ? line.substr(second + 1)
                          : line.substr(second + 1, third - second - 1);
    bool serial = false;
    std::vector<std::string> tags;
    if (third != std::string::npos) {
      const auto meta = line.substr(third + 1);
      for (size_t pos = 0; pos <= meta.size();) {
        const auto comma = std::min(meta.find(',', pos), meta.size());
        const auto item = meta.substr(pos, comma - pos);
        if (item == "@serial") {
          serial = true;
        } else if (!item.empty()) {
          tags.push_back(item);
        }
        pos = comma + 1;
      }
    }
    all.push_back({line.substr(0, first), name,
                   panics == "-" ? std::string() : panics, "", "", "", "",
                   serial, std::move(tags)});
  }
  const auto matches_filter = [&](const UnitTestResult& test) -> bool {
    const std::string full = test.module + "::" + test.name;
    if (full.find(filter) == std::string::npos) {
      return false;
    }
    for (const auto& excluded : opts.excludes) {
      if (full.find(excluded) != std::string::npos) {
        return false;
      }
    }
    auto has_tag = [&](const std::string& wanted) {
      return std::find(test.tags.begin(), test.tags.end(), wanted) !=
             test.tags.end();
    };
    if (!opts.include_tags.empty() &&
        std::none_of(opts.include_tags.begin(), opts.include_tags.end(),
                     has_tag)) {
      return false;
    }
    if (std::any_of(opts.exclude_tags.begin(), opts.exclude_tags.end(),
                    has_tag)) {
      return false;
    }
    return true;
  };
  std::vector<size_t> pending, parallel_pending, serial_pending;
  for (size_t i = 0; i < all.size(); ++i) {
    if (matches_filter(all[i])) {
      pending.push_back(i);
      (all[i].serial ? serial_pending : parallel_pending).push_back(i);
    } else {
      ++report.unit_filtered;
    }
  }
  const auto start = std::chrono::steady_clock::now();
  std::vector<bool> done(all.size());
  std::vector<size_t> print_order;
  print_order.reserve(parallel_pending.size() + serial_pending.size());
  print_order.insert(print_order.end(), parallel_pending.begin(),
                     parallel_pending.end());
  print_order.insert(print_order.end(), serial_pending.begin(),
                     serial_pending.end());
  std::vector<std::string> rendered(all.size());
  size_t next_to_print = 0;
  using Clock = std::chrono::steady_clock;
  const bool live = crux::progress::enabled();
  std::vector<std::string> labels;
  std::vector<std::optional<Clock::time_point>> began, ended;
  if (live) {
    labels.reserve(all.size());
    for (const auto& test : all) {
      labels.push_back(test.module + "::" + test.name);
    }
    began.resize(all.size());
    ended.resize(all.size());
  }
  std::optional<crux::progress::Scope> stage;
  if (live) {
    stage.emplace(crux::progress::Stage::tests, pending.size());
  }
  std::mutex io_mu;
  const auto print_result = [&](const std::string& text) {
    const crux::progress::Hold hold;
    std::cout << text;
    std::cout.flush();
  };
  const auto flush_ordered = [&] {
    while (next_to_print < print_order.size() &&
           done[print_order[next_to_print]]) {
      const size_t idx = print_order[next_to_print++];
      if (!rendered[idx].empty()) {
        print_result(rendered[idx]);
        rendered[idx].clear();
      }
    }
  };
  const auto finish = [&](size_t index, bool returned, const std::string& panic,
                          bool ended_in_watch) {
    auto& test = all[index];
    const bool expected =
        test.expected_panic.empty() ? returned : panic == test.expected_panic;
    test.status = expected ? "pass" : "fail";
    if (!expected) {
      test.message =
          test.expected_panic.empty()
              ? (panic.empty() ? "the test process ended" : "panicked " + panic)
          : returned
              ? "expected panic " + test.expected_panic + ", test returned"
              : "expected panic " + test.expected_panic + ", got " +
                    (panic.empty() ? "an abnormal exit" : panic);
    }
    std::lock_guard<std::mutex> lock(io_mu);
    done[index] = true;
    if (live) {
      if (!expected) {
        crux::progress::add(crux::progress::state.failed);
      }
      if (!ended_in_watch) {
        crux::progress::advance();
      }
    }
    if (!report.json && !(report.quiet && expected)) {
      const auto p = crux::ansi_palette(report.color);
      const std::string status_label =
          expected
              ? (std::string(p.green_bold) + "ok" + std::string(p.reset))
              : (std::string(p.red_bold) + "FAILED" + std::string(p.reset));
      rendered[index] =
          "test " + test.module + "::" + test.name + " ... " + status_label +
          '\n' +
          (expected ? std::string() : "  " + test.message + '\n' + test.err);
    }
    flush_ordered();
  };
  // L-3 (D1049): `std::test::skip(reason)` printed `crux-test-skip <reason>`
  // and exited 77.
  const auto skipped = [&](size_t index, const std::string& reason) {
    auto& test = all[index];
    test.status = "skipped";
    test.message = reason;
    std::lock_guard<std::mutex> lock(io_mu);
    done[index] = true;
    if (live) {
      crux::progress::add(crux::progress::state.skipped);
      crux::progress::advance();
    }
    if (!report.json && !report.quiet) {
      const auto p = crux::ansi_palette(report.color);
      rendered[index] = "test " + test.module + "::" + test.name + " ... " +
                        std::string(p.yellow_bold) + "skipped" +
                        std::string(p.reset) +
                        (reason.empty() ? std::string() : ": " + reason) + '\n';
    }
    flush_ordered();
  };
  constexpr int kSkipStatus = 77;
  // P2 a1: one run's argv stays under the Windows command-line limit (32767
  // UTF-16 units, quotes included), so a package with thousands of tests runs
  // them in batches.
  constexpr size_t kTestRunCommandLimit = 16384;
  const auto run_slice = [&](const std::vector<size_t>& items,
                             size_t slice_begin, size_t slice_end) {
    size_t pos = slice_begin;
    std::string partial_line;
    const std::function<void(std::string_view)> watch =
        [&](std::string_view chunk) {
          for (const char c : chunk) {
            if (c != '\n') {
              if (partial_line.size() <
                  64) {  // markers are short; longer lines are output
                partial_line += c;
              }
              continue;
            }
            std::string_view line(partial_line);
            if (line.ends_with('\r')) {
              line.remove_suffix(1);
            }
            const bool begin = line.starts_with("crux-test-begin ");
            if (begin || line.starts_with("crux-test-end ")) {
              const auto digits = line.substr(begin ? 16 : 14);
              const auto index = Agni::ParseCount(digits);
              if (index && *index < all.size()) {
                (begin ? began : ended)[*index] = Clock::now();
                std::lock_guard<std::mutex> lock(io_mu);
                if (begin) {
                  crux::progress::working_on(&labels[*index]);
                } else {
                  crux::progress::advance();
                }
              }
            }
            partial_line.clear();
          }
        };
    while (pos < slice_end) {
      partial_line.clear();
      std::vector<std::string> run{binary.string(), "--crux-test-run"};
      size_t length = binary.string().size() + 20;
      size_t batch_end = pos;
      for (; batch_end < slice_end; ++batch_end) {
        auto index = std::to_string(items[batch_end]);
        if (batch_end > pos &&
            length + index.size() + 3 > kTestRunCommandLimit) {
          break;
        }
        length += index.size() + 3;  // quotes + separator
        run.push_back(std::move(index));
      }
      auto result = crux::TryCaptureProcess(run, kProgramOutputLimit, false, 0,
                                            nullptr, nullptr, nullptr,
                                            live ? &watch : nullptr, false,
                                            true);
      if (!result) {
        for (; pos < slice_end; ++pos) {
          all[items[pos]].err = result.error();
          finish(items[pos], false, "", false);
        }
        break;
      }
      const auto run_ended = Clock::now();
      std::optional<size_t> current;
      std::optional<std::string> skip_reason;  // of `current`
      std::string output;
      std::istringstream stream(result->out);
      for (std::string line; std::getline(stream, line);) {
        if (!line.empty() && line.back() == '\r') {
          line.pop_back();
        }
        if (line.starts_with("crux-test-begin ") ||
            line.starts_with("crux-test-end ")) {
          const bool begin = line.starts_with("crux-test-begin ");
          const auto parsed_index =
              Agni::ParseCount(line.substr(begin ? 16 : 14));
          if (!parsed_index) {
            continue;
          }
          const auto index = static_cast<size_t>(*parsed_index);
          if (begin) {
            current = index;
            skip_reason.reset();
            output.clear();
          } else if (current == index && index < all.size()) {
            while (!output.empty() && output.back() == '\n') {
              output.pop_back();
            }
            all[index].out = output.empty() ? output : output + '\n';
            finish(index, true, "", true);
            current.reset();
            ++pos;
          }
          continue;
        }
        if (current && line.starts_with("crux-test-skip ")) {
          skip_reason = line.substr(15);
          continue;
        }
        if (current) {
          output += line + '\n';
        }
      }
      if (live && current && !ended[*current]) {
        ended[*current] =
            run_ended;  // a skip or a panic ends the run inside the test
      }
      if (current && skip_reason && result->exit_code == kSkipStatus) {
        while (!output.empty() && output.back() == '\n') {
          output.pop_back();
        }
        all[*current].out = output.empty() ? output : output + '\n';
        skipped(*current, *skip_reason);
        ++pos;
        continue;
      }
      if (!current) {
        if (pos == batch_end && pos < slice_end) {
          continue;  // this batch ran to the end: start the next one
        }
        if (pos < slice_end) {
          // Ended between tests (not a panic inside one): every remaining test
          // fails.
          for (; pos < slice_end; ++pos) {
            all[items[pos]].err = result->err;
            finish(items[pos], false, "", false);
          }
        }
        break;
      }
      // The process died inside `*current`: the panic line is `file:line:col:
      // Pxxxx: ...`.
      std::string err = result->err;
      if (err.find("crux-frame ") != std::string::npos) {
        std::string warning;
        err = SymbolizeLog(binary, err, warning);
      }
      std::string panic;
      for (size_t at = err.find(": P"); at != std::string::npos;
           at = err.find(": P", at + 1)) {
        const auto code = err.substr(at + 2, 6);
        if (code.size() == 6 && code[5] == ':' &&
            std::all_of(code.begin() + 1, code.begin() + 5,
                        [](char c) { return c >= '0' && c <= '9'; })) {
          panic = code.substr(0, 5);
          break;
        }
      }
      while (!output.empty() && output.back() == '\n') {
        output.pop_back();
      }
      all[*current].out = output.empty() ? output : output + '\n';
      all[*current].err = err;
      finish(*current, false, panic, false);
      ++pos;
    }
  };
  const size_t workers =
      test_workers > 0
          ? std::min(test_workers, std::max<size_t>(1, parallel_pending.size()))
          : crux::DefaultWorkers(parallel_pending.size());
  if (!parallel_pending.empty()) {
    if (workers <= 1) {
      run_slice(parallel_pending, 0, parallel_pending.size());
    } else {
      const size_t chunk =
          std::clamp<size_t>(parallel_pending.size() / (workers * 4), 1, 32);
      const size_t chunk_count = (parallel_pending.size() + chunk - 1) / chunk;
      const auto escaped =
          crux::RunPool(workers, chunk_count, [&](size_t chunk_idx) {
            const size_t begin = chunk_idx * chunk;
            const size_t end = std::min(begin + chunk, parallel_pending.size());
            run_slice(parallel_pending, begin, end);
            return true;
          });
      for (const auto& error : escaped) {
        if (error) {
          return std::unexpected(
              cp::Error("PKG0010", "internal unit test worker failure"));
        }
      }
    }
  }
  if (!serial_pending.empty()) {
    run_slice(serial_pending, 0, serial_pending.size());
  }
  report.unit_tests.reserve(pending.size());
  for (const size_t index : pending) {
    report.unit_tests.push_back(std::move(all[index]));
  }
  report.phases.push_back(
      {"unit_tests", ElapsedMilliseconds(start), std::nullopt});
  size_t failed = 0, skips = 0;
  for (const auto& test : report.unit_tests) {
    failed += test.status == "fail" ? 1 : 0;
    skips += test.status == "skipped" ? 1 : 0;
  }
  if (live) {
    crux::progress::reset_counts(pending.size(), report.unit_tests.size());
    stage.reset();  // the plain `progress: tests` line, before the summary
    PrintTestSummary(report.unit_tests.size() - failed - skips, failed, skips,
                     Clock::now() - start, pending, labels, began, ended);
  }
  if (!report.json) {
    const auto p = crux::ansi_palette(report.color);
    const std::string summary_status =
        failed ? (std::string(p.red_bold) + "FAILED" + std::string(p.reset))
               : (std::string(p.green_bold) + "ok" + std::string(p.reset));
    std::cout << "test result: " << summary_status << ". "
              << report.unit_tests.size() - failed - skips << " passed; "
              << failed << " failed; " << skips << " skipped; "
              << report.unit_filtered << " filtered out\n";
  }
  if (failed) {
    if (opts.fail_fast) {
      report.Emit(1, "PKG0010", std::to_string(failed) + " test(s) failed");
    }
    return 1;
  }
  return 0;
}
}  // namespace crux::cli
