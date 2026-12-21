#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/PanicGate.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "driver/PartitionPlan.hpp"
#include "ir/ArrayPassing.hpp"
#include "lowering/api/Emit.hpp"
#include "lowering/api/Options.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/SummaryStale.hpp"
#include "model/Unit.hpp"
#include "partition/PanicGraph.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "platform/Files.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"

namespace Agni {

namespace {
// An allowlist is a small hand-written file (D1008).
constexpr size_t kMaxAllowlistBytes = size_t{1} << 20;

std::string Trim(std::string_view text) {
  const auto first = text.find_first_not_of(" \t\r");
  if (first == std::string_view::npos) {
    return {};
  }
  const auto last = text.find_last_not_of(" \t\r");
  return std::string(text.substr(first, last - first + 1));
}

struct Symbols {
  explicit Symbols(const Program& program);

  std::unordered_map<std::string, std::string> display;
  std::map<std::string, std::pair<const Unit*, const Function*>> exports;
  std::unordered_map<std::string, std::string> aliases;
};

Symbols::Symbols(const Program& program) {
  for (const auto& unit : program.m_Units) {
    const auto prefix = "crux_fn_" + unit->m_Module.m_Name + '$';
    // The source spelling of the module path (`rhift::hash`; stored dotted).
    // RF2.d.6 (F-043): a project build stores `p_<identity>.lib`; display_name
    // spells the root package's modules bare (`lib`) and a dependency's under
    // its name (`rhift::core`).
    const std::string module = DisplayName(unit->m_Module.m_Name);
    // The root package's modules also answer to `<package>::<module>::name`.
    std::string qualified;
    if (const auto dot = unit->m_Module.m_Name.find('.');
        unit->m_Module.m_Name.starts_with("p_") && dot != std::string::npos) {
      const auto label =
          UserText(std::string_view(unit->m_Module.m_Name).substr(0, dot));
      std::string head(label);
      head += "::";
      if (!label.starts_with("p_") && !module.starts_with(head)) {
        qualified = std::move(head);
        qualified += module;
      }
    }
    for (const auto& f : unit->m_Module.m_Functions) {
      if (f.m_LinkName.empty()) {
        continue;
      }
      if (f.m_CAbi == Function::CAbi::Extern ||
          f.m_CAbi == Function::CAbi::Export) {
        display.emplace(f.m_LinkName, f.m_LinkName);
        if (f.m_CAbi == Function::CAbi::Export) {
          exports.emplace(f.m_LinkName, std::pair{unit.get(), &f});
        }
      } else if (f.m_LinkName.starts_with(prefix)) {
        const auto item = f.m_LinkName.substr(prefix.size());
        std::string shown = module;
        shown += "::";
        shown += item;
        if (!qualified.empty()) {
          std::string alias = qualified;
          alias += "::";
          alias += item;
          aliases.emplace(std::move(alias), shown);
        }
        display.emplace(f.m_LinkName, std::move(shown));
      }
    }
  }
}

// The allowlist (D1008): `name: reason` per line, `#` comments and blank lines
// skipped. Every name must be a program function (by its display name) or
// `crux_allocate`, and every entry needs a reason, so the file documents each
// accepted panic.
bool ReadPanicAllowlist(const Program& program, Source& report,
                        const PanicGateOptions& options, const Symbols& symbols,
                        std::set<std::string>& allowed) {
  const auto fail = [&](std::string code, std::string message) -> bool {
    RecordFailure(report, Diagnostic{std::move(code), std::move(message),
                                     {0, 0}, report.Locate({0, 0})});
    return false;
  };
  const auto& display = symbols.display;
  const auto& aliases = symbols.aliases;
  if (!options.allowlist_path.empty()) {
    const auto text_res =
        TryReadWholeFile(options.allowlist_path, kMaxAllowlistBytes);
    if (!text_res) {
      return fail("E0005",
                  "cannot read --panic-allowlist '" + options.allowlist_path +
                      "': " + text_res.error());
    }
    const auto& text = *text_res;
    std::set<std::string> known;
    for (const auto& [symbol, name] : display) {
      known.insert(name);
    }
    size_t number = 0, start = 0;
    while (start < text.size()) {
      auto end = text.find('\n', start);
      if (end == std::string::npos) {
        end = text.size();
      }
      auto line = Trim(std::string_view(text).substr(start, end - start));
      start = end + 1;
      ++number;
      if (line.empty() || line.starts_with('#')) {
        continue;
      }
      auto where = options.allowlist_path;
      where += ':';
      where += std::to_string(number);
      where += ": ";
      // RF2.d.5 (F-040, D-C389): `@target::os(windows, linux) name: reason`
      // applies on those target OSes only (skipped elsewhere, so a symbol that
      // exists on one OS needs no per-OS file); `name?: reason` = optional, no
      // error when the program has no such function.
      if (line.starts_with("@target::os(")) {
        const auto close = line.find(')');
        if (close == std::string::npos) {
          where +=
              "`@target::os(` needs `)`: `@target::os(windows) name: reason`";
          return fail("E0005", where);
        }
        bool matches = false;
        const auto list = std::string_view(line).substr(12, close - 12);
        for (size_t at = 0; at <= list.size();) {
          const auto comma = std::min(list.find(',', at), list.size());
          const auto os = Trim(list.substr(at, comma - at));
          at = comma + 1;
          if (os != "windows" && os != "linux" && os != "macos" &&
              os != "none" && os != "uefi") {
            where +=
                "`@target::os(..)` takes windows, linux, macos, none or uefi";
            return fail("E0005", where);
          }
          matches = matches || os == std::string_view(program.m_Target->os);
        }
        line = Trim(std::string_view(line).substr(close + 1));
        if (!matches) {
          continue;
        }
      }
      const auto colon = line.find(": ");
      auto name = Trim(std::string_view(line).substr(0, colon));
      const bool optional = name.ends_with('?');
      if (optional) {
        name.pop_back();
      }
      if (const auto alias = aliases.find(name); alias != aliases.end()) {
        name = alias->second;
      }
      if (colon == std::string::npos ||
          Trim(std::string_view(line).substr(colon + 2)).empty()) {
        where += "allowlist entry '";
        where += name;
        where += "' needs a reason: `name: why its panic is accepted`";
        return fail("E0005", where);
      }
      if (name != PanicGraph::k_AllocationSymbol && !known.contains(name)) {
        if (optional) {
          continue;
        }
        where += "allowlist names '";
        where += name;
        where +=
            "', which is no function of the program (C functions by symbol, "
            "others "
            "as `module::name`) and not `crux_allocate`";
        return fail("E0005", where);
      }
      allowed.insert(name);
    }
  }

  return true;
}
}  // namespace

std::expected<void, SummaryStale> CheckPanicReachability(
    Program& program, Source& report, const PanicGateOptions& options) {
  const auto fail = [&](std::string code, std::string message) -> void {
    RecordFailure(report, Diagnostic{std::move(code), std::move(message),
                                     {0, 0}, report.Locate({0, 0})});
  };
  const Symbols symbols(program);
  const auto& exports = symbols.exports;
  for (const auto& entry : options.entries) {
    if (!exports.contains(entry)) {
      fail("E0005", "--deny-panic-from names no `export C fn` '" + entry +
                        "' (give the C symbol)");
      return {};
    }
  }

  std::set<std::string> allowed;
  if (!ReadPanicAllowlist(program, report, options, symbols, allowed)) {
    return {};
  }
  // The build's own lowering: the same partition and checks give the same
  // calls.
  LoweringOptions lowering;
  // RF2.d.6 (F-043, D1094): the gate leaves out the P0008 unsafe-precondition
  // checks: they are a dev-build debugging aid (off in release,
  // `--unsafe-checks`), so a dev `agni check` judges the same panics as the
  // release library ships with. The dev binary keeps them.
  lowering.m_UnsafeChecks = false;
  auto planned_cgus =
      TryPlanPartition(program, options.release, ReachabilityOptions{});
  if (!planned_cgus) {
    if (planned_cgus.error().m_Kind == ReachabilityError::Kind::SummaryStale) {
      return std::unexpected(SummaryStale{});
    }
    fail("E9000", planned_cgus.error().m_Message);
    return {};
  }
  if (!report.m_Diagnostics.empty()) {
    return {};
  }
  const auto cgus = std::move(*planned_cgus);
  SettleLoweringMemos(program);
  PanicGraph graph;
  for (size_t i = 0; i < cgus.m_Cgus.size(); ++i) {
    auto lowered = LlvmIr(program, cgus, i, lowering);
    if (!lowered.Ok()) {
      if (lowered.SummaryStale()) {
        return std::unexpected(SummaryStale{});
      }
      if (lowered.HasDiagnostic()) {
        const auto& d = *lowered.m_Diagnostic;
        const Source& loc_src = d.m_Source ? *d.m_Source : report;
        RecordFailure(report, Diagnostic{d.m_Code, d.m_Message, d.m_Span,
                                         loc_src.Locate(d.m_Span)});
        return {};
      }
      fail("E9000", lowered.m_Message);
      return {};
    }
    graph.AddModule(lowered.m_Text);
  }
  for (const auto& entry : options.entries) {
    const auto path = graph.ShortestPath(entry, symbols.display, allowed);
    if (!path) {
      continue;
    }
    const auto& [unit, function] = exports.at(entry);
    std::string message = "`export C fn` '";
    message += entry;
    message += "' can panic (--deny-panic-from): ";
    message += *path;
    message +=
        "; remove the panic or list the function in --panic-allowlist with a "
        "reason";
    Diagnostic d{"E0613", std::move(message), function->m_Span, std::nullopt};
    if (unit->m_Source != &report) {
      d.m_Location = unit->m_Source->Locate(function->m_Span);
    }
    RecordFailure(report, std::move(d));
  }
  return {};
}

}  // namespace Agni
