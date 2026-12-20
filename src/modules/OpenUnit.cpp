#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "analysis/ModuleAdmission.hpp"
#include "base/FileMetadata.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "modules/LoadObserver.hpp"
#include "modules/InputLog.hpp"
#include "modules/Loader.hpp"
#include "modules/PathScope.hpp"
#include "modules/SnapshotProvider.hpp"
#include "platform/Files.hpp"
#include "source/BodySkips.hpp"
#include "source/FilesystemProbe.hpp"
#include "source/InputProbe.hpp"
#include "source/ModuleLookup.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/SourceOrigin.hpp"
#include "source/Span.hpp"
#include "support/StageTimer.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/LexerInternal.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "syntax/Token.hpp"
#include "target.hpp"
#include "utf8.h"

namespace Agni::modules_internal {

namespace {
bool TryLexSkipping(Source& s, const std::vector<Span>& skips,
                    std::optional<std::vector<Token>>& out) {
  size_t i = s.m_Text.starts_with("\xef\xbb\xbf") ? 3 : 0;
  std::vector<Token> tokens;
  for (const auto& skip : skips) {
    if (skip.m_Start < i || skip.m_End <= skip.m_Start || skip.m_End > s.m_Text.size() ||
        s.m_Text[skip.m_Start] != '{' || s.m_Text[skip.m_End - 1] != '}') {
      out.reset();
      return true;
    }
    std::vector<Token> part;
    if (!syntax_internal::TryLexRange(s, i, skip.m_Start, nullptr, part)) {
      out.reset();
      return false;
    }
    if (part.back().span.m_Start != skip.m_Start) {
      out.reset();
      return true;
    }
    part.pop_back();
    if (tokens.empty()) {
      tokens = std::move(part);
    } else {
      tokens.insert(tokens.end(), std::make_move_iterator(part.begin()),
                    std::make_move_iterator(part.end()));
    }
    tokens.push_back({std::string(kLazyBodyText), skip, Token::kSymbol});
    i = skip.m_End;
  }
  std::vector<Token> rest;
  if (!syntax_internal::TryLexRange(s, i, s.m_Text.size(), nullptr, rest)) {
    out.reset();
    return false;
  }
  tokens.insert(tokens.end(), std::make_move_iterator(rest.begin()),
                std::make_move_iterator(rest.end()));
  out = std::move(tokens);
  return true;
}
}  // namespace

bool TryValidateSource(Source& source) {
  if (source.m_Text.size() > SourceSizeLimit()) {
    FailAndStop(source, "E0002", "source exceeds " + SourceSizeLimitText(),
                {0, 0});
    return false;
  }
  const auto validation = crux_utf8_validate(
      reinterpret_cast<const unsigned char*>(source.m_Text.data()),
      source.m_Text.size());
  if (!validation.valid) {
    FailAndStop(source, "E0001", "source is not valid UTF-8",
                {validation.error_offset, validation.error_offset + 1});
    return false;
  }
  source.IndexLines();
  return true;
}

bool TryRefuseStdOnly(const Unit& unit) {
  if (!unit.shipped_std && unit.module.declared_std_root.m_End != 0) {
    FailAndStop(
        *unit.source, "E0116",
        "only the shipped standard library can declare modules under the "
        "reserved root 'std'; rename the first module component",
        unit.module.declared_std_root);
    return false;
  }
  if (!unit.shipped_std && !unit.module.std_only.empty()) {
    FailAndStop(*unit.source, "E0111",
                "pub(std) is reserved for the shipped std; use pub",
                unit.module.std_only.begin()->second);
    return false;
  }
  return true;
}

bool ModuleLoader::LexAndParse(Source& source, Module& module,
                               std::vector<Span>* used_skips,
                               bool decl_only) const {
  if (used_skips) {
    used_skips->clear();
  }
  if (decl_only) {
    StageTimer lex_scope(observer_.Timings(), "load_modules.lex");
    std::vector<Token> tokens;
    const bool lexed = TryLex(source, tokens);
    lex_scope.Stop();
    if (!lexed) {
      return false;
    }
    StageTimer parse_scope(observer_.Timings(), "load_modules.parse");
    const bool parsed = TryParseDeclOnly(source, tokens, module);
    parse_scope.Stop();
    if (!parsed) {
      return false;
    }
    if (used_skips) {
      for (const auto& f : module.functions) {
        if (f.lazy_body.m_End != 0) {
          used_skips->push_back(f.lazy_body);
        }
      }
    }
    return true;
  }
  if (body_skips_) {
    const auto spans = body_skips_->SkippedBodies(source);
    if (!spans.empty()) {
      const size_t diagnostics = source.m_Diagnostics.size();
      const size_t warnings = source.m_Warnings.size();
      bool taken = false;
      StageTimer lex_scope(observer_.Timings(), "load_modules.lex");
      std::optional<std::vector<Token>> tokens;
      const bool lexed = TryLexSkipping(source, spans, tokens);
      lex_scope.Stop();
      if (lexed && tokens) {
        StageTimer parse_scope(observer_.Timings(), "load_modules.parse");
        const bool parsed = TryParse(source, *tokens, module);
        parse_scope.Stop();
        if (parsed) {
          const auto lazy = std::ranges::count_if(
              module.functions,
              [](const Function& f) { return f.lazy_body.m_End != 0; });
          taken = source.m_Diagnostics.size() == diagnostics &&
                  source.m_Warnings.size() == warnings &&
                  static_cast<size_t>(lazy) == spans.size();
        }
      }
      if (taken) {
        if (used_skips) {
          *used_skips = spans;
        }
        return true;
      }
      source.m_Diagnostics.resize(diagnostics);
      source.m_Warnings.resize(warnings);
      module = Module{};
    }
  }
  StageTimer lex_scope(observer_.Timings(), "load_modules.lex");
  std::vector<Token> tokens;
  const bool lexed = TryLex(source, tokens);
  lex_scope.Stop();
  if (!lexed) {
    return false;
  }
  StageTimer parse_scope(observer_.Timings(), "load_modules.parse");
  const bool parsed = TryParse(source, tokens, module);
  parse_scope.Stop();
  return parsed;
}

ModuleLoader::Opened ModuleLoader::OpenUnit(
    fs::path& path, const fs::path& allowed_root, bool shipped_std,
    const std::string& package_id, size_t& dependency, std::error_code& error) {
  const auto* open = Overlay(path);
  bool regular = open != nullptr;
  if (!regular) {
    regular = ProbePath(path, error);
    if (error) {
      return Opened::kUnusable;
    }
    regular = regular && RegularOf(path, error);
  }
  if (!error) {
    RecordProbe(program_.inputs_log, InputProbe::Kind::Regular, path, regular);
  }
  if (!regular) {
    return error ? Opened::kUnusable : Opened::kMissing;
  }
  const auto requested_path = path;
  // An open document need not exist on disk yet: it resolves lexically.
  path = open && !fs::exists(path, error) ? fs::weakly_canonical(path, error)
                                          : CanonicalOf(path, error);
  if (error) {
    return Opened::kUnusable;
  }
  RecordProbe(program_.inputs_log, InputProbe::Kind::Canonical, requested_path, ProbePathBytes(path));
  if (!WithinRoot(path, allowed_root)) {
    return Opened::kOutside;
  }
  // Overlay text gets the same size bound as a disk read.
  if (const auto* resolved = Overlay(path)) {
    open = resolved;
  }
  // P2 b3: a file the prefetch parsed is taken as is (the same read, validate,
  // lex and parse ran on a worker); anything else is read and parsed here.
  auto hit = open ? std::nullopt : TakePrefetched(path);
  const bool snapshot_allowed =
      snapshots_.enabled && snapshots_.CanRead(shipped_std, package_id);
  // Never hydrate a non-`shipped_std` import from `std.cxmod` or unconfigured
  // package.
  if (hit && hit->from_snapshot && !snapshot_allowed) {
    hit.reset();
  }
  // Phase 8A / L4.9: also check `std.cxmod` or `<pkg>.cxpkgmod` directly here
  // (covers `-j 1`).
  if (!hit && !open && snapshot_allowed) {
    std::unique_ptr<Source> snap_src;
    Module snap_mod;
    std::vector<Span> snap_inactive;
    ModuleLinks snap_fixups;
    FileStatMeta snap_stat{};
    bool snap_stale = false;
    if (snapshots_.Read(shipped_std, package_id, path,
                        {snap_src, snap_mod, snap_inactive, snap_fixups,
                         snap_stat, snap_stale})) {
      hit.emplace(Parsed{std::move(snap_src), std::move(snap_mod), snap_stat,
                         false, true, std::move(snap_inactive),
                         std::move(snap_fixups), true, package_id});
    } else if (snap_stale) {
      snapshots_.MarkStale();
    }
  }
  ModuleAstLookup cached;
  bool source_cached = false;
  StageTimer read_scope(observer_.Timings(), "load_modules.read");
  const auto before = !open && sources_ ? DiskStamp(path) : std::nullopt;
  BoundedRead read{BoundedRead::Status::Ok, {}};
  if (!hit) {
    if (open) {
      read = open->size() > SourceSizeLimit()
                 ? BoundedRead{BoundedRead::Status::TooLarge, {}}
                 : BoundedRead{BoundedRead::Status::Ok, *open};
    } else {
      source_cached = reuse_.lookup(path, SourceSizeLimit(), cached);
      if (source_cached || !cached.m_SourceText.empty()) {
        read = BoundedRead{BoundedRead::Status::Ok, std::move(cached.m_SourceText)};
      } else {
        read = ReadBounded(path, SourceSizeLimit());
      }
    }
  }
  const auto after = before ? DiskStamp(path) : std::nullopt;
  read_scope.Stop();
  if (read.m_Status == BoundedRead::Status::TooLarge) {
    return Opened::kTooLarge;
  }
  if (read.m_Status == BoundedRead::Status::NotRegular) {
    return Opened::kNotRegular;
  }
  if (read.m_Status != BoundedRead::Status::Ok) {
    return Opened::kUnreadable;
  }
  auto loaded = std::make_unique<Unit>();
  loaded->shipped_std = shipped_std;
  loaded->storage = hit ? std::move(hit->source)
                        : std::make_unique<Source>(
                              Source{path.string(), std::move(read.m_Text), {}});
  if (!hit && source_cached) {
    loaded->storage->m_LineStarts = std::move(cached.m_LineStarts);
    loaded->storage->m_IndexedSize = loaded->storage->m_Text.size();
  }
  loaded->source = loaded->storage.get();
  loaded->origin.m_ReadStat = hit ? hit->read_stat : cached.m_Stat;
  if (before && after && before->m_Size == after->m_Size &&
      before->m_Time == after->m_Time &&
      after->m_Size == loaded->source->m_Text.size()) {
    loaded->origin.m_DiskStamp = after;
  }
  dependency = program_.units.size();
  program_.units.push_back(std::move(loaded));
  auto& target = *program_.units[dependency];
  observer_.Advance(target.source->m_Path);
  if (hit) {
    target.module = std::move(hit->module);
    if (hit->from_snapshot && snapshot_allowed) {
      target.inactive_spans = std::move(hit->inactive_spans);
      target.snapshot_hydrated = true;
      snapshots_.Attach(dependency, std::move(hit->fixups));
      return Opened::kOk;
    }
    if (hit->target_selected && hit->selected_package == package_id) {
      target.inactive_spans = std::move(hit->inactive_spans);
      AdoptFailures(*target.source);
      if (hit->stopped || !target.source->m_Diagnostics.empty()) {
        return Opened::kStopped;
      }
      if (!TryRefuseStdOnly(target)) {
        return Opened::kStopped;
      }
      return Opened::kOk;
    }
    AdoptFailures(
        *target.source);  // numbered on the worker; renumber in walk order
    if (hit->stopped) {
      return Opened::kStopped;
    }
  } else {
    const bool ast_reused =
        !open &&
        reuse_.decode(body_skips_, path, cached, *target.source, target.module);
    if (!ast_reused) {
      if (!source_cached && !TryValidateSource(*target.source)) {
        return Opened::kStopped;
      }
      const bool decl_only = decl_only_std_ && shipped_std;
      std::vector<Span> used_skips;
      if (!LexAndParse(*target.source, target.module, &used_skips, decl_only)) {
        return Opened::kStopped;
      }
      if (!decl_only && !open && cached.m_Stat) {
        reuse_.store(path, *cached.m_Stat, *target.source, used_skips,
                     target.module);
      }
    }
  }
  if (!target.source->m_Diagnostics.empty()) {
    return Opened::kStopped;
  }
  if (!TryRefuseStdOnly(target)) {
    return Opened::kStopped;
  }
  std::optional<BuildConfig> package_build;
  if (!TrySelectTarget(*target.source, target.module,
                       program_.build.for_package(package_id, package_build),
                       target.inactive_spans)) {
    return Opened::kStopped;
  }
  return Opened::kOk;
}

bool ModuleLoader::LoadUnit(Unit& unit, const Import& import,
                            const Request& requested, size_t& dependency) {
  if (names_.contains(requested.key)) {
    dependency = names_.at(requested.key);
    return true;
  }
  auto path = requested.path;
  if (requested.package_entry && path.empty()) {
    FailAndStop(*unit.source, "E0901",
                "this dependency has no Agni entry module; prepare "
                "supported bindings explicitly",
                import.span);
    return false;
  }
  std::error_code error;
  dependency = 0;
  const auto opened =
      OpenUnit(path, requested.allowed_root, requested.shipped_std,
               requested.package_id, dependency, error);
  switch (opened) {
    case Opened::kOk:
      break;
    case Opened::kStopped:
      return false;
    case Opened::kMissing:
      FailAndStop(*unit.source, "E0110",
                  "cannot find module or symbol import '" +
                      ImportSpelling(import.path) + "' under " +
                      requested.module_root.string(),
                  import.span);
      return false;
    case Opened::kUnusable:
      RecordUnusable(unit, import, error);
      return false;
    case Opened::kOutside:
      FailAndStop(*unit.source, "E0114",
                  "module resolves outside the declared module root",
                  import.span);
      return false;
    case Opened::kTooLarge:
      FailAndStop(*unit.source, "E0002",
                  "imported module '" + ImportSpelling(import.path) +
                      "' exceeds " + SourceSizeLimitText(),
                  import.span);
      return false;
    case Opened::kNotRegular:
      FailAndStop(*unit.source, "E0110",
                  "module import '" + ImportSpelling(import.path) +
                      "' does not resolve to a regular file",
                  import.span);
      return false;
    case Opened::kUnreadable:
      FailAndStop(*unit.source, "E0002", "cannot read " + path.string(),
                  import.span);
      return false;
  }
  auto& target = *program_.units[dependency];
  const bool hydrated_pkg_unit =
      target.snapshot_hydrated && !target.shipped_std && source_plan_;
  if (!requested.package_entry) {
    const std::string expected_name =
        hydrated_pkg_unit
            ? (requested.package_id + '.' + requested.logical_name)
            : requested.logical_name;
    if (target.module.name != expected_name) {
      FailAndStop(*unit.source, "E0112",
                  "import '" + ImportSpelling(import.path) +
                      "' resolved to a file declaring module '" +
                      ImportSpelling(target.module.name) + "'",
                  import.span);
      return false;
    }
  }
  target.package_id = requested.package_id;
  if (source_plan_ && !target.shipped_std && !hydrated_pkg_unit) {
    // D782: shipped std keeps its own names (all under `std.`; a user package
    // `std` declaring the same path stops at E0112), so the std paths the
    // compiler names match in package builds too.
    target.module.name = requested.package_id + '.' + target.module.name;
  }
  if (names_.contains(target.module.name) &&
      names_.at(target.module.name) != dependency) {
    FailAndStop(*unit.source, "E0112",
                "two source files declare the same package/module identity",
                import.span);
    return false;
  }
  names_[requested.key] = dependency;
  names_[target.module.name] = dependency;
  if (source_plan_) {
    const auto& package = source_plan_->m_Packages.at(requested.package_id);
    if (!package.m_Entry.empty() && EntryFile(package.m_Entry) &&
        EquivalentFiles(path, package.m_Entry)) {
      names_[requested.package_id + "#entry"] = dependency;
    }
  }
  return true;
}

}  // namespace Agni::modules_internal
