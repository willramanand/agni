#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "analysis/ModuleAdmission.hpp"
#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "base/StringHash.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "modules/InputLog.hpp"
#include "modules/Loader.hpp"
#include "modules/PathScope.hpp"
#include "modules/SnapshotProvider.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "source/BodySkips.hpp"
#include "source/ExportRoute.hpp"
#include "source/FilesystemProbe.hpp"
#include "source/InputProbe.hpp"
#include "source/ModuleLookup.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "target.hpp"

namespace Agni::modules_internal {

const ModuleLoader::ExportSummary* ModuleLoader::PeekExportSummary(
    const Request& req) {
  if (req.package_entry || req.path.empty()) {
    return nullptr;
  }
  const std::string cache_key =
      req.key + "|" + req.package_id + "|" + req.path.string();
  if (const auto it = export_summary_cache_.find(cache_key);
      it != export_summary_cache_.end()) {
    return &it->second;
  }
  ExportSummary summary;
  summary.package_id = req.package_id;

  fs::path path = req.path;
  const auto* open = Overlay(path);
  bool regular = open != nullptr;
  std::error_code error;
  if (!regular) {
    regular = ProbePath(path, error);
    if (!error) {
      regular = regular && RegularOf(path, error);
    }
  }
  if (!error) {
    RecordProbe(program_.inputs_log, InputProbe::Kind::Regular, path, regular);
  }
  if (error || !regular) {
    return &export_summary_cache_.emplace(cache_key, std::move(summary))
                .first->second;
  }
  const auto requested_path = path;
  path = open && !fs::exists(path, error) ? fs::weakly_canonical(path, error)
                                          : CanonicalOf(path, error);
  if (error) {
    return &export_summary_cache_.emplace(cache_key, std::move(summary))
                .first->second;
  }
  RecordProbe(program_.inputs_log, InputProbe::Kind::Canonical, requested_path, ProbePathBytes(path));
  if (!WithinRoot(path, req.allowed_root)) {
    return &export_summary_cache_.emplace(cache_key, std::move(summary))
                .first->second;
  }
  if (const auto* resolved = Overlay(path)) {
    open = resolved;
  }
  summary.canonical_path = path;

  const Module* mod_ptr = nullptr;
  const Source* src_ptr = nullptr;
  std::optional<FileStatMeta> stat_meta;
  bool from_overlay = (open != nullptr);
  std::unique_ptr<Source> overlay_src;
  Module overlay_mod;

  if (open) {
    if (open->size() > SourceSizeLimit()) {
      return &export_summary_cache_.emplace(cache_key, std::move(summary))
                  .first->second;
    }
    const bool decl_only = decl_only_std_ && req.shipped_std;
    overlay_src = std::make_unique<Source>(Source{path.string(), *open, {}});
    std::vector<Span> used_skips;
    if (!TryValidateSource(*overlay_src) ||
        !LexAndParse(*overlay_src, overlay_mod, &used_skips, decl_only)) {
      return &export_summary_cache_.emplace(cache_key, std::move(summary))
                  .first->second;
    }
    if (!overlay_src->m_Diagnostics.empty()) {
      return &export_summary_cache_.emplace(cache_key, std::move(summary))
                  .first->second;
    }
    std::optional<BuildConfig> package_build;
    std::vector<Span> inactive;
    if (!TrySelectTarget(
            *overlay_src, overlay_mod,
            program_.build.for_package(req.package_id, package_build),
            inactive)) {
      return &export_summary_cache_.emplace(cache_key, std::move(summary))
                  .first->second;
    }
    src_ptr = overlay_src.get();
    mod_ptr = &overlay_mod;
  } else {
    const std::string pkey = path.string();
    auto p_it = prefetched_.find(pkey);
    if (p_it == prefetched_.end()) {
      std::optional<Parsed> fresh;
      if (snapshots_.enabled &&
          snapshots_.CanRead(req.shipped_std, req.package_id)) {
        std::unique_ptr<Source> snap_src;
        Module snap_mod;
        std::vector<Span> snap_inactive;
        ModuleLinks snap_fixups;
        FileStatMeta snap_stat{};
        bool snap_stale = false;
        if (snapshots_.Read(req.shipped_std, req.package_id, path,
                            {snap_src, snap_mod, snap_inactive, snap_fixups,
                             snap_stat, snap_stale})) {
          fresh.emplace(Parsed{std::move(snap_src), std::move(snap_mod),
                               snap_stat, false, true, std::move(snap_inactive),
                               std::move(snap_fixups), true, req.package_id});
        } else if (snap_stale) {
          snapshots_.MarkStale();
        }
      }
      if (!fresh) {
        ModuleAstLookup cached;
        const bool source_cached =
            reuse_.lookup(path, SourceSizeLimit(), cached);
        BoundedRead read{BoundedRead::Status::Ok, {}};
        if (source_cached || !cached.m_SourceText.empty()) {
          read = BoundedRead{BoundedRead::Status::Ok, std::move(cached.m_SourceText)};
        } else {
          read = ReadBounded(path, SourceSizeLimit());
        }
        if (read.m_Status != BoundedRead::Status::Ok) {
          return &export_summary_cache_.emplace(cache_key, std::move(summary))
                      .first->second;
        }
        auto src = std::make_unique<Source>(
            Source{path.string(), std::move(read.m_Text), {}});
        if (source_cached) {
          src->m_LineStarts = std::move(cached.m_LineStarts);
          src->m_IndexedSize = src->m_Text.size();
        }
        Module mod;
        bool stopped = false;
        const bool decl_only = decl_only_std_ && req.shipped_std;
        if (!reuse_.decode(body_skips_, path, cached, *src, mod)) {
          if (!source_cached && !TryValidateSource(*src)) {
            stopped = true;
          } else {
            std::vector<Span> used_skips;
            if (!LexAndParse(*src, mod, &used_skips, decl_only)) {
              stopped = true;
            } else if (!decl_only && cached.m_Stat) {
              reuse_.store(path, *cached.m_Stat, *src, used_skips, mod);
            }
          }
        }
        fresh.emplace(Parsed{std::move(src),
                             std::move(mod),
                             cached.m_Stat,
                             stopped,
                             false,
                             {},
                             {},
                             false,
                             {}});
      }
      p_it = prefetched_.emplace(pkey, std::move(*fresh)).first;
    }
    auto& parsed = p_it->second;
    if (parsed.stopped || !parsed.source->m_Diagnostics.empty()) {
      return &export_summary_cache_.emplace(cache_key, std::move(summary))
                  .first->second;
    }
    if (!parsed.target_selected || parsed.selected_package != req.package_id) {
      std::optional<BuildConfig> package_build;
      parsed.inactive_spans.clear();
      if (!TrySelectTarget(
              *parsed.source, parsed.module,
              program_.build.for_package(req.package_id, package_build),
              parsed.inactive_spans)) {
        parsed.stopped = true;
        return &export_summary_cache_.emplace(cache_key, std::move(summary))
                    .first->second;
      }
      parsed.target_selected = true;
      parsed.selected_package = req.package_id;
    }
    src_ptr = parsed.source.get();
    mod_ptr = &parsed.module;
    stat_meta = parsed.read_stat;
  }

  const Module& mod = *mod_ptr;
  if (!req.shipped_std &&
      (mod.declared_std_root.m_End != 0 || !mod.std_only.empty())) {
    return &export_summary_cache_.emplace(cache_key, std::move(summary))
                .first->second;
  }
  const bool pkg_snap_prefixed =
      !req.shipped_std && snapshots_.NamesPackage(req.package_id) &&
      mod.name == req.package_id + '.' + req.logical_name;
  if (mod.name != req.logical_name && !pkg_snap_prefixed) {
    return &export_summary_cache_.emplace(cache_key, std::move(summary))
                .first->second;
  }
  summary.module_name = pkg_snap_prefixed ? req.logical_name : mod.name;
  summary.hop_source_bytes = src_ptr->m_Text;
  auto add_decls = [&](const auto& decls) {
    for (const auto& d : decls) {
      summary.own_decls.insert(d.name);
      if (mod.is_pkg_only(d.name)) {
        summary.pkg_only_decls.insert(d.name);
      }
    }
  };
  add_decls(mod.structures);
  add_decls(mod.enumerations);
  add_decls(mod.functions);
  add_decls(mod.constants);
  add_decls(mod.aliases);
  add_decls(mod.interfaces);
  for (const auto& g : mod.globals) {
    if (g.is_static) {
      summary.own_decls.insert(g.name);
    }
  }
  for (const auto& imp : mod.imports) {
    if (imp.public_symbol) {
      if (!summary.pub_reexports.emplace(imp.alias, imp.path).second) {
        return &export_summary_cache_.emplace(cache_key, std::move(summary))
                    .first->second;
      }
    } else {
      summary.non_pub_imports.insert(imp.alias);
    }
  }
  for (const auto& conf : mod.conformances) {
    summary.pub_reexports.erase(conf.target.name.str());
  }
  if (req.shipped_std && !from_overlay && !StdRoot().empty() &&
      WithinRoot(path, StdRoot())) {
    const fs::path rel = path.lexically_relative(StdRoot());
    if (!rel.empty() && *rel.begin() != "..") {
      FileStatMeta st{};
      if (stat_meta) {
        st = *stat_meta;
      } else if (auto q = QueryFileStat(path)) {
        st = *q;
      }
      if (st.m_Size == src_ptr->m_Text.size() &&
          src_ptr->m_Text.size() <= std::numeric_limits<uint32_t>::max()) {
        Hasher sh;
        sh.Update(src_ptr->m_Text);
        summary.hop_meta = ModuleExportHop{
            mod.name,
            rel.generic_string(),
            sh.GetDigest(),
            st,
            static_cast<uint32_t>(src_ptr->m_Text.size()),
            snapshots_.NowNs(),
        };
        summary.has_hop_meta = true;
      }
    }
  }
  summary.usable = true;
  return &export_summary_cache_.emplace(cache_key, std::move(summary))
              .first->second;
}

void ModuleLoader::RecordBypassedHop(Unit& importer, const fs::path& canon_path,
                                     std::string source_bytes) const {
  const std::string pstr = canon_path.string();
  for (const auto& existing : importer.embedded) {
    if (existing.path == pstr) {
      return;
    }
  }
  importer.embedded.push_back({pstr, std::move(source_bytes)});
}

bool ModuleLoader::ResolveExportRoute(Unit& importer, const Request& start_req,
                                      const std::string& start_sym,
                                      Request& out_req, std::string& out_sym) {
  if (importer.shipped_std || start_req.package_entry ||
      names_.contains(start_req.key)) {
    return false;
  }
  if (start_req.shipped_std && snapshots_.has_std && !sources_ &&
      !StdRoot().empty()) {
    if (const auto* route =
            snapshots_.FindRoute(start_req.logical_name, start_sym)) {
      const int64_t now_ns = snapshots_.NowNs();
      bool hops_fresh = !route->m_Hops.empty();
      std::vector<std::pair<fs::path, std::string>> hop_files;
      for (const auto& hop : route->m_Hops) {
        const fs::path hop_path = StdRoot() / fs::path(hop.m_RelPath);
        if (Overlay(hop_path)) {
          hops_fresh = false;
          break;
        }
        if (!snapshots_.HopFresh(hop, hop_path, now_ns)) {
          hops_fresh = false;
          break;
        }
        std::error_code ec;
        const fs::path canon = CanonicalOf(hop_path, ec);
        if (ec || !WithinRoot(canon, StdRoot())) {
          hops_fresh = false;
          break;
        }
        const auto read = ReadBounded(canon, SourceSizeLimit());
        if (read.m_Status != BoundedRead::Status::Ok) {
          hops_fresh = false;
          break;
        }
        RecordProbe(program_.inputs_log, InputProbe::Kind::Regular, hop_path, true);
        RecordProbe(program_.inputs_log, InputProbe::Kind::Canonical, hop_path, ProbePathBytes(canon));
        hop_files.emplace_back(canon, read.m_Text);
      }
      if (hops_fresh) {
        Request target_req;
        if (BuildRequestIfValid(importer.package_id, route->m_TargetModule,
                                target_req) &&
            target_req.shipped_std) {
          for (auto& [canon, bytes] : hop_files) {
            RecordBypassedHop(importer, canon, std::move(bytes));
          }
          out_req = std::move(target_req);
          out_sym = route->m_TargetSymbol;
          discovered_export_routes_.insert_or_assign(
              {route->m_FromModule, route->m_SymbolName}, *route);
          return true;
        }
      } else {
        snapshots_.MarkStale();
      }
    }
  }

  struct HopStep {
    std::string from_module;
    std::string sym_name;
    fs::path canon_path;
    std::string hop_source_bytes;
    ModuleExportHop hop_meta;
    bool has_hop_meta = false;
  };
  std::vector<HopStep> trace;
  std::unordered_set<std::string> visited;
  Request cur_req = start_req;
  std::string cur_sym = start_sym;
  for (size_t depth = 0; depth < k_ModuleExportHopLimit; ++depth) {
    const std::string visit_key = cur_req.key + '\x1f' + cur_sym;
    if (!visited.insert(visit_key).second) {
      return false;
    }
    if (depth > 0 && names_.contains(cur_req.key)) {
      const size_t loaded_dep = names_.at(cur_req.key);
      if (active_.contains(loaded_dep)) {
        return false;
      }
      const Unit& loaded_unit = *program_.units[loaded_dep];
      if (loaded_unit.module.is_pkg_only(cur_sym)) {
        return false;
      }
      auto has_decl = [&](const auto& decls) {
        return std::ranges::any_of(
            decls, [&](const auto& d) { return d.name == cur_sym; });
      };
      const auto& m = loaded_unit.module;
      const bool declared = has_decl(m.structures) ||
                            has_decl(m.enumerations) || has_decl(m.functions) ||
                            has_decl(m.constants) || has_decl(m.aliases) ||
                            has_decl(m.interfaces) ||
                            std::ranges::any_of(m.globals, [&](const auto& g) {
                              return g.is_static && g.name == cur_sym;
                            });
      if (!declared) {
        return false;
      }
      for (const auto& step : trace) {
        RecordBypassedHop(importer, step.canon_path, step.hop_source_bytes);
      }
      out_req = std::move(cur_req);
      out_sym = std::move(cur_sym);
      return true;
    }
    const ExportSummary* sum = PeekExportSummary(cur_req);
    if (!sum || !sum->usable) {
      return false;
    }
    if (sum->own_decls.contains(cur_sym)) {
      if (depth == 0 || sum->pkg_only_decls.contains(cur_sym)) {
        return false;
      }
      if (cur_req.shipped_std && !trace.empty() &&
          std::ranges::all_of(
              trace, [](const HopStep& s) { return s.has_hop_meta; })) {
        for (size_t i = 0; i < trace.size(); ++i) {
          ModuleExportRoute route;
          route.m_FromModule = trace[i].from_module;
          route.m_SymbolName = trace[i].sym_name;
          route.m_TargetModule = sum->module_name;
          route.m_TargetSymbol = cur_sym;
          for (size_t j = i; j < trace.size(); ++j) {
            route.m_Hops.push_back(trace[j].hop_meta);
          }
          discovered_export_routes_.insert_or_assign(
              {route.m_FromModule, route.m_SymbolName}, std::move(route));
        }
      }
      for (const auto& step : trace) {
        RecordBypassedHop(importer, step.canon_path, step.hop_source_bytes);
      }
      out_req = std::move(cur_req);
      out_sym = std::move(cur_sym);
      return true;
    }
    if (sum->non_pub_imports.contains(cur_sym)) {
      return false;
    }
    const auto re_it = sum->pub_reexports.find(cur_sym);
    if (re_it == sum->pub_reexports.end()) {
      return false;
    }
    const std::string& next_import_path = re_it->second;
    if (next_import_path == Type::string_view_path ||
        next_import_path == Type::cstr_path ||
        next_import_path == Type::wstr_path) {
      return false;
    }
    Request whole_mod_check;
    if (!BuildRequestIfValid(sum->package_id, next_import_path,
                             whole_mod_check)) {
      return false;
    }
    std::error_code ec;
    if (names_.contains(whole_mod_check.key) ||
        (!whole_mod_check.path.empty() &&
         ProbePath(whole_mod_check.path, ec)) ||
        ec) {
      // `pub import whole_module;` is invalid (E0110 module_reexport): fall
      // back so the normal loader emits that diagnostic from `cur_req`.
      return false;
    }
    const size_t dot = next_import_path.find_last_of('.');
    if (dot == std::string::npos) {
      return false;
    }
    Request next_req;
    if (!BuildRequestIfValid(sum->package_id, next_import_path.substr(0, dot),
                             next_req)) {
      return false;
    }
    trace.push_back({sum->module_name, cur_sym, sum->canonical_path,
                     sum->hop_source_bytes, sum->hop_meta, sum->has_hop_meta});
    cur_req = std::move(next_req);
    cur_sym = next_import_path.substr(dot + 1);
  }
  return false;
}

}  // namespace Agni::modules_internal
