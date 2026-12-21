#include "lsp/DocumentsInternal.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "analysis/ModuleAdmission.hpp"
#include "analysis/Recheck.hpp"
#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "analysis_session.hpp"
#include "async_checks.hpp"
#include "base/Cancellation.hpp"
#include "borrow/Check.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "doc/Check.hpp"
#include "lint/Lint.hpp"
#include "lint_policy.hpp"
#include "lsp/Documents.hpp"
#include "lsp/internal/ProjectContext.hpp"
#include "lsp/Positions.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "modules/Load.hpp"
#include "platform/Environment.hpp"
#include "sema/CheckProgram.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "support/GeneratedSourceTree.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "syntax/Token.hpp"
#include "target.hpp"

namespace Agni::lsp {
namespace {
// Test-only hold (history.md#lsp): AGNI_INTERNAL_ANALYSIS_STALL="<file
// name>:<ms>[:<poll>]" keeps the analysis of that document running for at least
// <ms> (it still stops at once on cancellation), so the cancellation tests need
// no build-speed-dependent fixture. Without <poll> the hold is at the start of
// every analysis; with it, once per process at the <poll>th cancellation poll
// of the first root recheck after the new root is installed (1 = its first
// declaration), which puts a cancel inside a recheck. AGNI_INTERNAL_PROBE_STALL
// uses the same forms for probes, including prewarms. Its optional poll applies
// only to the first probe recheck. Unset in normal use.
struct StallSpec {
  long millis = 0;
  long poll = 0;  // 0: at the start
};

std::optional<StallSpec> ReadStallSpec(const fs::path& path, bool probing) {
  static const std::string kAnalysis =
      TryEnvironmentValue("AGNI_INTERNAL_ANALYSIS_STALL")
          .value_or(std::nullopt)
          .value_or(std::string());
  static const std::string kProbe =
      TryEnvironmentValue("AGNI_INTERNAL_PROBE_STALL")
          .value_or(std::nullopt)
          .value_or(std::string());
  const std::string& spec = probing ? kProbe : kAnalysis;
  const auto first = spec.find(':');
  const auto last = spec.rfind(':');
  if (last == std::string::npos ||
      spec.substr(0, first) != path.filename().string()) {
    return std::nullopt;
  }
  StallSpec found;
  found.millis = std::clamp(std::strtol(spec.c_str() + first + 1, nullptr, 10),
                            0L, 60000L);
  if (last != first) {
    found.poll =
        std::max(1L, std::strtol(spec.c_str() + last + 1, nullptr, 10));
  }
  return found;
}

std::atomic<int64_t> holds_begun{0};

void HoldFor(long millis) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(millis);
  while (std::chrono::steady_clock::now() < deadline) {
    if (PollCancellationNonThrowing()) {
      RecordThreadCancelled();
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

std::string PathBytes(const fs::path& path) {
  const auto text = path.generic_u8string();
  return {text.begin(), text.end()};
}

enum class Recheck { kRefused, kRerun, kComplete, kStopped, kCancelled };

// The root recheck (D241): when the rules allow, `base`'s program takes the new
// root `module` in place of its units[0] and checks only that unit. Refused:
// nothing changed, the full analysis runs on (reason in result.fallback).
// Rerun: the program changed but the result may differ from a full analysis's,
// which must run from scratch (reason in `rerun`).
Recheck Recheck(Analysis& result, Analysis& base, Module& module,
                const ProjectContext& context, const BuildConfig& build,
                const SourceProvider& overlays, bool syntax_failed,
                bool trust_disk, std::string& rerun) {
  const auto& target = *build.target;
  auto& source = *result.source;
  const auto refuse = [&](std::string reason) {
    result.fallback = std::move(reason);
    return Recheck::kRefused;
  };
  if (!base.reusable || !base.program || base.program->m_Units.empty()) {
    return refuse("not reusable");
  }
  auto& program = *base.program;
  if (base.target != target.name || program.m_Target != &target ||
      program.m_Build.test_build != build.test_build) {
    return refuse("target");
  }
  // L4: only the loader reads `@build::embed` files (package-root check, input
  // record).
  if (!module.m_Embeds.empty()) {
    return refuse("embed");
  }
  if (base.project != result.project) {
    return refuse("project");
  }
  if (auto why = base_blocker(program, base.origins, overlays, trust_disk);
      !why.empty()) {
    return refuse(std::move(why));
  }
  if (auto why =
          root_blocker(program, module, context.plan.get(), source.m_Text.size());
      !why.empty()) {
    return refuse(std::move(why));
  }
  // Committed: the base's program changes from here. A cancelled recheck leaves
  // it reusable (forget_root_checking runs again first); anything else retires
  // it. Until the program is taken, its root points back at the base's own text
  // and index. A probe's references moved from the base go back with it (the
  // next recheck reads only the other units' ones).
  struct Hold {
    Analysis& base;
    Analysis& result;
    bool taken = false, moved = false;
    std::vector<SymbolReference>
        root_references{};  // the root's, erased from the base's list
    ~Hold() {
      if (!taken) {
        Restore();
      }
    }
    void Restore() {
      base.program->m_Units[0]->m_Source = base.source.get();
      base.program->m_Resolutions = &base.index;
      if (moved) {
        // The other units' links move back with the root's own: the base stays
        // reusable, so its list must be complete again (index.references
        // invariant).
        const std::string root = result.source->m_Path;
        base.index.m_References = std::move(result.index.m_References);
        std::erase_if(base.index.m_References,
                      [&](const SymbolReference& reference) {
                        return reference.m_File == root;
                      });
        base.index.m_References.insert(
            base.index.m_References.end(),
            std::make_move_iterator(root_references.begin()),
            std::make_move_iterator(root_references.end()));
      }
    }
  } hold{base, result};
  base.reusable = false;
  const auto again = [&](std::string reason) {
    rerun = std::move(reason);
    return Recheck::kRerun;
  };
  bool stopped = false, needs_full = false;
  auto cancel_recheck = [&]() {
    base.reusable = true;
    return Recheck::kCancelled;
  };
  auto bail_after_step = [&]() -> std::optional<enum Recheck> {
    if (!HasThreadBail()) {
      return std::nullopt;
    }
    if (CurrentThreadBail() == ThreadBailKind::Cancelled) {
      return cancel_recheck();
    }
    ClearThreadBail();
    return again("stopped");
  };
    ForgetRootChecking(program);
    if (auto bailed = bail_after_step()) {
      return *bailed;
    }
    std::vector<Span> inactive;
    prepare_root(source, module, context.plan.get(), build, inactive);
    if (auto bailed = bail_after_step()) {
      return *bailed;
    }
    install_root(program, source, std::move(module), std::move(inactive));
    if (auto bailed = bail_after_step()) {
      return *bailed;
    }
    if (!RefuseStdOnly(*program.m_Units[0])) {
      return again("stopped");
    }
    program.m_Resolutions = &result.index;
    // The other units' links. A probe's base is the probe's alone (job_for), so
    // its references are moved, not copied (D272).
    if (result.index.m_Probing) {
      hold.moved = true;
      result.index.m_References = std::move(base.index.m_References);
      const auto split = std::stable_partition(
          result.index.m_References.begin(), result.index.m_References.end(),
          [&](const SymbolReference& reference) {
            return reference.m_File != source.m_Path;
          });
      hold.root_references.assign(
          std::make_move_iterator(split),
          std::make_move_iterator(result.index.m_References.end()));
      result.index.m_References.erase(split, result.index.m_References.end());
    } else {
      for (const auto& reference : base.index.m_References) {
        if (reference.m_File != source.m_Path) {
          result.index.m_References.push_back(reference);
        }
      }
    }
    std::optional<PollObserver> hold_observer;  // test hold inside the recheck
    if (auto observer = RecheckHold(source.m_Path, result.index.m_Probing)) {
      hold_observer.emplace(std::move(observer));
    }
      RecheckRoot(program, false, needs_full);
      if (CurrentThreadBail() == ThreadBailKind::Cancelled) {
        return cancel_recheck();
      }
      if (HasThreadBail() || !program.m_PhasesComplete ||
          !source.m_Diagnostics.empty()) {
        ClearThreadBail();
        stopped = true;
      } else if (syntax_failed) {
        stopped = true;  // an incomplete file is never borrow-checked (D227)
      } else if (!result.index.m_Probing) {  // probes skip the borrow check (D259)
        uint64_t borrow_work = 0;
        if (!TryCheckBorrows(program, borrow_work, true, &result.facts)) {
          if (CurrentThreadBail() == ThreadBailKind::Cancelled) {
            return cancel_recheck();
          }
          ClearThreadBail();
          stopped = true;
        } else {
          check_editor_suspensions(program);
          if (CurrentThreadBail() == ThreadBailKind::Cancelled) {
            return cancel_recheck();
          }
          if (HasThreadBail()) {
            ClearThreadBail();
            stopped = true;
          }
        }
      }
  if (needs_full) {
    return again("shape");  // D242
  }
  for (size_t i = 1; i < program.m_Units.size(); ++i) {
    if (!program.m_Units[i]->m_Source->m_Diagnostics.empty()) {
      return again("import diagnostics");
    }
  }
  // D243: a budget the recheck hit may be one the full check would not have.
  if (std::any_of(source.m_Diagnostics.begin(), source.m_Diagnostics.end(),
                  [](const Diagnostic& diagnostic) {
                    return diagnostic.m_Code == "E0002";
                  })) {
    return again("budget");
  }
  hold.taken = true;
  result.program = std::move(base.program);
  base.program.reset();
  result.inputs = base.inputs;
  result.depends_on_everything = false;
  result.origins = std::move(base.origins);
  result.incremental = true;
  result.units_checked = 1;
  return stopped ? Recheck::kStopped : Recheck::kComplete;
}

std::shared_ptr<Analysis> AnalyzeOnce(
    const fs::path& path, const std::string& text, int64_t version,
    const SourceProvider& overlays, const TargetDescription& target,
    bool probing, Analysis* base, std::optional<size_t> focus, bool trust_disk,
    bool test_build, std::string& rerun) {
  BuildConfig build{&target};
  build.test_build = test_build;
  auto result = std::make_shared<Analysis>();
  result->version = version;
  result->target = target.name;
  result->index.m_Probing =
      probing;  // a probe recheck records into this index too (D256)
  auto path_text = TryPathString(path);
  if (!path_text) {
    // The narrow path form can be unrepresentable (Windows code page); report,
    // never crash.
    result->source = std::make_unique<Source>(Source{"<document>", text, {}});
    result->source->m_Diagnostics.push_back(
        {"E9000", "cannot analyze this document path: " + path_text.error(),
         {0, 0}, std::nullopt});
    return result;
  }
  result->source =
      std::make_unique<Source>(Source{std::move(*path_text), text, {}});
  auto& source = *result->source;
  std::optional<PackageSpellingScope>
      spelling;  // bound for the checker's detail strings
    bool analysis_stopped = false;
    if (!source.TryValidate()) {
      result->complete = false;
      return result;
    }
    std::vector<Token> tokens;
    Module module;
    if (!TryLex(source, tokens) ||
        !TryParse(source, tokens, module, {.m_Layout = &result->layout})) {
      result->complete = false;
      return result;
    }
    for (const auto& import : module.m_Imports) {
      result->imports.emplace_back(import.m_Path, import.m_Span);
      result->import_aliases[import.m_Alias] = import.m_Path;
    }
    // Recovered syntax errors: what parsed still loads and type-checks, so
    // hover and definition keep working while one function is mid-edit (D227).
    const bool syntax_failed = !source.m_Diagnostics.empty();
    result->syntax_failed = syntax_failed;
    auto context = ResolveProjectContext(path);
    result->context_note = std::move(context.note);
    result->outside_roots = context.outside_roots;
    result->project = ProjectIdentity(context);
    result->navigation = std::move(context.navigation);
    if (context.plan) {
      result->spellings = BuildPackageSpellings(*context.plan);
    }
    spelling.emplace(result->spellings);
    // Selecting here keeps inactive ranges even when loading later stops.
    if (!TrySelectTarget(source, module, build, result->inactive)) {
      result->complete = false;
      return result;
    }
    // D270: a probe recheck checks only the root body holding the cursor; a
    // full probe checks every body (it is the reference a recheck must match).
    // Tests turn the body scope off to compare a scoped recheck with an
    // unscoped one.
    static const bool kAllBodies =
        TryEnvironmentValue("AGNI_INTERNAL_PROBE_ALL_BODIES")
            .value_or(std::nullopt) == "1";
    if (base && probing && !kAllBodies) {
      result->index.m_ProbeFocus = focus;
    }
    const auto outcome =
        base ? Recheck(*result, *base, module, context, build, overlays,
                       syntax_failed, trust_disk, rerun)
             : Recheck::kRefused;
    if (outcome == Recheck::kCancelled ||
        CurrentThreadBail() == ThreadBailKind::Cancelled) {
      RecordThreadCancelled();
      return nullptr;
    }
    if (outcome == Recheck::kRerun) {
      return nullptr;
    }
    if (outcome != Recheck::kRefused) {
      result->complete = outcome == Recheck::kComplete;
    } else {
      result->index.m_ProbeFocus.reset();
      result->index.m_ProbeBodiesSkipped = 0;
      result->program.emplace(LoadProgram(source, std::move(module),
                                          context.root, context.plan.get(),
                                          build, overlays));
      if (CurrentThreadBail() == ThreadBailKind::Cancelled) {
        return nullptr;
      }
      if (HasThreadBail()) {
        ClearThreadBail();
        result->program.reset();
        result->complete = false;
        analysis_stopped = true;
      } else {
        auto& program = *result->program;
        result->depends_on_everything = false;
        for (const auto& unit : program.m_Units) {
          result->inputs.insert(PathKey(unit->m_Source->m_Path));
        }
        result->units_checked = program.m_Units.size();
        result->origins =
            unit_origins(program, overlays);  // right after the reads
        program.m_Resolutions = &result->index;
        Check(program, false);
        if (CurrentThreadBail() == ThreadBailKind::Cancelled) {
          return nullptr;
        }
        if (HasThreadBail() || !program.m_PhasesComplete ||
            !source.m_Diagnostics.empty()) {
          ClearThreadBail();
          result->complete = false;
          analysis_stopped = true;
        } else if (syntax_failed) {
          result->complete =
              false;  // an incomplete file is never borrow-checked (D227)
        } else {
          if (!probing) {              // probes skip the borrow check (D259)
            uint64_t borrow_work = 0;  // the editor reports no timings
            if (!TryCheckBorrows(program, borrow_work, false, &result->facts)) {
              if (CurrentThreadBail() == ThreadBailKind::Cancelled) {
                return nullptr;
              }
              ClearThreadBail();
              result->complete = false;
              analysis_stopped = true;
            } else {
              check_editor_suspensions(program);
              if (CurrentThreadBail() == ThreadBailKind::Cancelled) {
                return nullptr;
              }
              if (HasThreadBail()) {
                ClearThreadBail();
                result->complete = false;
                analysis_stopped = true;
              }
            }
          }
          if (!analysis_stopped) {
            result->complete = true;
          }
        }
      }
    }
    // D347: the open file's doc checks (`agni check --doc-check`) as warnings,
    // once the program checked clean; W0700 (missing docs) stays a CI lint, not
    // an as-you-type one.
    if (!analysis_stopped && !probing && result->complete &&
        source.m_Diagnostics.empty() && result->program) {
      // D-C219: lints of the open file (W0920 counting `for`, with a quick
      // fix).
      auto lints = try_lint_with_policy(*result->program, &source, false,
                                        context.plan.get(),
                                        Project::k_GeneratedSourceTree);
      if (!lints) {
        result->complete = false;
        source.m_Diagnostics.push_back(
            {"E0005",
             "lint policy unavailable, results incomplete: " + lints.error(),
             {0, 0},
             std::nullopt});
      } else {
        for (auto& d : *lints) {
          source.m_Warnings.push_back(std::move(d));
        }
      }
      for (auto& d : Doc::CheckDocs(*result->program, {}, &source)) {
        if (d.m_Code != "W0700") {
          source.m_Warnings.push_back(std::move(d));
        }
      }
    }
  if (!probing && result->program && !result->program->m_Units.empty() &&
      result->program->m_Structures) {
    IndexDeclarations(*result->program, 0, result->index);
  }
  // D241: a base needs every phase run over every unit (root errors allowed:
  // checking went on past them) and its imports' origins. A probe's serves only
  // the next probe (D256).
  result->reusable =
      result->program && !result->program->m_Units.empty() &&
      result->program->m_PhasesComplete &&
      result->origins.size() + 1 == result->program->m_Units.size();
  return result;
}
}  // namespace

void StallForTests(const fs::path& path, bool probing) {
  if (const auto spec = ReadStallSpec(path, probing); spec && spec->poll == 0) {
    HoldFor(spec->millis);
  }
}

// The hold inside a recheck: installs the poll observer that holds once (see
// above).
std::function<void()> RecheckHold(const fs::path& path, bool probing) {
  static std::atomic<bool> used{false}, probe_used{false};
  const auto spec = ReadStallSpec(path, probing);
  if (!spec || spec->poll == 0 ||
      (probing ? probe_used : used).exchange(true)) {
    return nullptr;
  }
  return [millis = spec->millis, at = spec->poll, seen = 0L]() mutable {
    if (++seen == at) {
      holds_begun.fetch_add(1, std::memory_order_relaxed);
      HoldFor(millis);
    }
  };
}

int64_t AnalysisHolds() { return holds_begun.load(std::memory_order_relaxed); }

std::vector<std::string> OverlayKeys(const Overlays& overlays) {
  std::vector<std::string> keys;
  keys.reserve(overlays.texts_.size());
  for (const auto& [key, text] : overlays.texts_) {
    (void)text;
    keys.push_back(key);
  }
  return keys;
}

// What the loader reads from a project context besides the files (D241): the
// module root and every plan field. Length-prefixed, so no two contexts
// serialize alike.
std::string ProjectIdentity(const ProjectContext& context) {
  std::string out;
  const auto add = [&](const std::string& field) {
    out += std::to_string(field.size());
    out += ':';
    out += field;
  };
  add(PathBytes(context.root));
  if (const auto* plan = context.plan.get()) {
    add(plan->m_EntryPackage);
    add(plan->m_Identity);
    for (const auto& [id, package] : plan->m_Packages) {
      add(id);
      add(PathBytes(package.m_Root));
      add(PathBytes(package.m_SourceRoot));
      add(PathBytes(package.m_Entry));
      add(package.m_Name);
      add(package.m_Version);
      add(package.m_Label);
      for (const auto& [name, dependency] : package.m_Dependencies) {
        add(name);
        add(dependency);
      }
      add("");
    }
  }
  return out;
}

std::shared_ptr<Analysis> Analyze(const fs::path& path, const std::string& text,
                                  int64_t version,
                                  const SourceProvider& overlays,
                                  const TargetDescription& target, bool probing,
                                  const std::shared_ptr<Analysis>& base,
                                  std::optional<size_t> focus, bool trust_disk,
                                  bool test_build) {
  ClearThreadBail();
  if (PollCancellationNonThrowing()) {  // superseded before it started
    RecordThreadCancelled();
    return nullptr;
  }
  StallForTests(path, probing);
  if (CurrentThreadBail() == ThreadBailKind::Cancelled) {
    return nullptr;
  }
  std::string rerun;
  auto result = AnalyzeOnce(path, text, version, overlays, target, probing,
                            base.get(), focus, trust_disk, test_build, rerun);
  if (CurrentThreadBail() == ThreadBailKind::Cancelled) {
    return nullptr;
  }
  if (!result) {
    result = AnalyzeOnce(path, text, version, overlays, target, probing,
                         nullptr, focus, false, test_build, rerun);
    if (CurrentThreadBail() == ThreadBailKind::Cancelled) {
      return nullptr;
    }
    if (result) {
      result->fallback = rerun;
    }
  }
  if (result) {
    result->interned_type_name_bytes = InternedTypeNameBytes();
  }
  return result;
}

}  // namespace Agni::lsp
