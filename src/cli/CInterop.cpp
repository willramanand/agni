#include "cli/CInterop.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "cli/CompilerInputs.hpp"
#include "cli/ManifestBindings.hpp"
#include "ffi/bind_c/BindC.hpp"
#include "ffi/bind_c/CImportCache.hpp"
#include "ffi/bind_c/Manifest.hpp"
#include "ffi/CInteropConfig.hpp"
#include "model/Module.hpp"
#include "package/CImports.hpp"
#include "package/CInputs.hpp"
#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "package/SourceWalk.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "support/ToolName.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "syntax/Token.hpp"
#include "target.hpp"

namespace Agni::cli {
namespace {
namespace cp = Agni::Project;
namespace fs = std::filesystem;

// G0.3 Phase 2A: [c-interop], vendor-stage auto-discovery, source pre-scan
// (`import c` /
// `@import_c`),
// `.agni/cimport/` caching, and linker flags.
struct ScannedCImportSite {
  std::string header_spec;
  std::string alias;
  fs::path caller_dir;
};

bool ValidIdentifierChar(char c, bool first) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
         (!first && c >= '0' && c <= '9');
}

// G0.3 Phase 2B: scan `.agni` sources via compiler lexer + decl-only parser +
// `SelectTarget` so comments, escapes, multiline syntax, reserved-keyword
// checks, and
// `@target`/`@build` conditions match the compiler without staging/rewriting
// files on disk.
void ScanCImports(const fs::path& cx_file, std::string_view text,
                  const Agni::BuildConfig& build_cfg,
                  std::vector<ScannedCImportSite>& out_sites) {
  if (text.find("import") == std::string_view::npos &&
      text.find("@import_c") == std::string_view::npos) {
    return;
  }
  Agni::Source src{cx_file.generic_string(), std::string(text), {}};
  std::vector<Agni::Token> tokens;
  Agni::Module mod;
  std::vector<Agni::Span> inactive;
  if (!Agni::TryLex(src, tokens) || !Agni::TryParseDeclOnly(src, tokens, mod) ||
      !Agni::TrySelectTarget(src, mod, build_cfg, inactive)) {
    return;
  }
  const fs::path caller_dir = cx_file.parent_path();
  for (const auto& imp : mod.m_Imports) {
    if (!imp.m_CHeader.empty()) {
      out_sites.push_back({imp.m_CHeader, imp.m_Alias, caller_dir});
    }
  }
}

std::vector<fs::path> DiscoverVendorStageIncludes(const fs::path& pkg_root,
                                                  const fs::path& exe_dir) {
  std::vector<fs::path> stage_roots;
  std::error_code ec;
  auto push_stage = [&](const fs::path& p) {
    if (p.empty() || fs::is_symlink(p, ec) || !fs::is_directory(p, ec)) {
      return;
    }
    const fs::path canon = Agni::BindC::CanonicalConfinedPath(p);
    if (!canon.empty() && std::find(stage_roots.begin(), stage_roots.end(),
                                    canon) == stage_roots.end()) {
      stage_roots.push_back(canon);
    }
  };
  push_stage(pkg_root / "vendor-stage");
  if (!exe_dir.empty()) {
    push_stage(exe_dir / "vendor-stage");
    push_stage(exe_dir.parent_path() / "lib" / "agni" / "vendor");
  }
  if (const auto env_stage = Agni::TryAgniEnv("VENDOR_STAGE");
      env_stage && *env_stage && !(*env_stage)->empty()) {
    push_stage(fs::path(**env_stage));
  }
  std::vector<fs::path> result;
  for (const fs::path& stage : stage_roots) {
    std::vector<fs::path> lib_dirs;
    for (fs::directory_iterator it(stage, ec), end; !ec && it != end;
         it.increment(ec)) {
      if (it->is_symlink(ec) || !it->is_directory(ec)) {
        continue;
      }
      const fs::path inc = it->path() / "include";
      if (fs::is_symlink(inc, ec) || !fs::is_directory(inc, ec)) {
        continue;
      }
      const fs::path canon_inc = Agni::BindC::CanonicalConfinedPath(inc);
      if (!canon_inc.empty() &&
          Agni::BindC::PathWithinRoot(canon_inc, stage)) {
        lib_dirs.push_back(canon_inc);
      }
    }
    std::sort(lib_dirs.begin(), lib_dirs.end());
    for (fs::path& inc : lib_dirs) {
      if (std::find(result.begin(), result.end(), inc) == result.end()) {
        result.push_back(std::move(inc));
      }
    }
  }
  return result;
}

std::expected<std::vector<fs::path>, cp::Error> CollectPkgCSourceIncludeDirs(
    const cp::Package& pkg) {
  std::vector<fs::path> out;
  std::error_code ec;
  const fs::path canon_pkg = Agni::BindC::CanonicalConfinedPath(pkg.m_Root);
  auto push_unique = [&](const fs::path& dir) {
    const fs::path canon = Agni::BindC::CanonicalConfinedPath(dir);
    if (!canon.empty() && fs::is_directory(canon, ec) &&
        std::find(out.begin(), out.end(), canon) == out.end()) {
      out.push_back(canon);
    }
  };
  for (const auto& [unused_name, cs] : pkg.m_CSources) {
    (void)unused_name;
    if (!cs.m_Path.empty()) {
      if (const auto ok =
              Agni::TryRequireNoLinks(pkg.m_Root, cs.m_Path, "c-source path");
          !ok) {
        return std::unexpected(cp::Error("PKG0002", ok.error()));
      }
    }
    const fs::path base = cs.m_Path.empty() ? pkg.m_Root : (pkg.m_Root / cs.m_Path);
    const fs::path canon_base = Agni::BindC::CanonicalConfinedPath(base);
    if (!Agni::BindC::PathWithinRoot(canon_base, canon_pkg)) {
      continue;
    }
    for (const auto& inc : cs.m_Includes) {
      if (const auto ok =
              Agni::TryRequireNoLinks(canon_base, inc, "c-source include");
          !ok) {
        return std::unexpected(cp::Error("PKG0002", ok.error()));
      }
      const fs::path cand =
          Agni::BindC::CanonicalConfinedPath(canon_base / inc);
      if (Agni::BindC::PathWithinRoot(cand, canon_base)) {
        push_unique(cand);
      }
    }
    for (const auto& hdr : cs.m_Headers) {
      if (const auto ok =
              Agni::TryRequireNoLinks(canon_base, hdr, "c-source header");
          !ok) {
        return std::unexpected(cp::Error("PKG0002", ok.error()));
      }
      const fs::path cand =
          Agni::BindC::CanonicalConfinedPath(canon_base / hdr);
      if (Agni::BindC::PathWithinRoot(cand, canon_base) &&
          fs::is_regular_file(cand, ec)) {
        push_unique(cand.parent_path());
      }
    }
  }
  return out;
}

cp::CInteropConfig MergeCInteropConfig(const cp::CInteropConfig& base,
                                       const cp::CInteropConfig* over,
                                       bool override_lists) {
  cp::CInteropConfig out = base;
  if (!over) {
    return out;
  }
  auto append_unique = [](std::vector<std::string>& dst,
                          const std::vector<std::string>& src) {
    for (const auto& item : src) {
      if (std::find(dst.begin(), dst.end(), item) == dst.end()) {
        dst.push_back(item);
      }
    }
  };
  append_unique(out.m_IncludeDirs, over->m_IncludeDirs);
  append_unique(out.m_SystemIncludes, over->m_SystemIncludes);
  append_unique(out.m_Defines, over->m_Defines);
  append_unique(out.m_LibraryDirs, over->m_LibraryDirs);
  if (!over->m_Libs.empty()) {
    if (override_lists) {
      out.m_Libs = over->m_Libs;
    } else {
      append_unique(out.m_Libs, over->m_Libs);
    }
  }
  if (!over->m_PkgConfig.empty()) {
    if (override_lists) {
      out.m_PkgConfig = over->m_PkgConfig;
    } else {
      append_unique(out.m_PkgConfig, over->m_PkgConfig);
    }
  }
  for (const auto& [ak, hv] : over->m_Headers) {
    out.m_Headers[ak] = hv;
  }
  if (!over->m_Header.empty()) {
    out.m_Header = over->m_Header;
  }
  if (!over->m_Module.empty()) {
    out.m_Module = over->m_Module;
  }
  if (!over->m_Overlay.empty()) {
    out.m_Overlay = over->m_Overlay;
  }
  if (over->m_ClangBuiltins.has_value()) {
    out.m_ClangBuiltins = over->m_ClangBuiltins;
  }
  if (!over->m_StripPrefix.empty()) {
    out.m_StripPrefix = over->m_StripPrefix;
  }
  if (!over->m_DylibTable.empty()) {
    out.m_DylibTable = over->m_DylibTable;
  }
  return out;
}

std::expected<cp::CImportLock, cp::Error> CInteropLockRow(
    const std::string& lock_name, const fs::path& pkg_root,
    const Agni::TargetDescription& target, const std::vector<fs::path>& roots,
    const Agni::BindC::Manifest& manifest, const fs::path& cx_path) {
  std::string recorded;
  std::set<std::string> seen;
  const auto append = [](std::string& into, const std::string& spelled,
                         std::string_view digest) {
    into += std::to_string(spelled.size());
    into += ':';
    into += spelled;
    into += '=';
    into += digest;
    into += '\n';
  };
  for (const auto& input : manifest.m_Inputs) {
    if (input.m_Root >= roots.size()) {
      continue;
    }
    const fs::path file = roots[input.m_Root] / input.m_Path;
    const fs::path relative = file.lexically_relative(pkg_root);
    if (relative.empty() || *relative.begin() == "..") {
      continue;
    }
    const std::string spelled = relative.generic_string();
    if (!seen.insert(spelled).second) {
      continue;
    }
    append(recorded, spelled, input.m_Digest);
  }
  const auto bytes =
      Agni::ReadBounded(cx_path, Agni::BindC::k_ManifestMaxBytes);
  if (bytes.m_Status != Agni::BoundedRead::Status::Ok) {
    return std::unexpected(
        cp::Error("PKG0001",
                  "[c-interop] cached module unreadable or too large: " +
                      cx_path.string()));
  }
  return cp::CImportLock{
      lock_name,
      target.name,
      Agni::HashHex(recorded),
      Agni::BindC::TextDigest(bytes.m_Text),
      manifest.m_Generator,
      "",
  };
}

std::string SanitizePkgIdForDir(std::string_view id) {
  std::string out;
  out.reserve(id.size());
  for (char c : id) {
    out.push_back(ValidIdentifierChar(c, false) || c == '-' ? c : '_');
  }
  return out;
}

// Moving CInteropConfig allocates on MSVC.
// NOLINTNEXTLINE(bugprone-exception-escape)
struct BindingJob {
  std::string alias;
  std::string module;
  std::string header_spec;
  fs::path caller_dir;
  fs::path resolved_header;
  cp::CInteropConfig cfg;
  std::vector<fs::path> inc_dirs;
  std::vector<fs::path> sys_dirs;
  std::vector<fs::path> inc_confine;
  std::optional<fs::path> overlay;
  std::string lock_name;
};

struct BindingPaths {
  std::vector<fs::path> confined, includes, system, libraries;
  std::optional<fs::path> overlay;
};

struct PackageBindings {
  const CInteropRequest& request;
  const std::string& pkg_id;
  const cp::Package& pkg;
  bool is_root;
  const std::vector<fs::path>& vendor_stage_dirs;
  const std::string& state_dir;
  const fs::path& cache_dir;
  CInteropPrepared& out;

  std::expected<void, cp::Error> Prepare(
      const std::vector<fs::path>& root_cs_include_dirs) const;
  std::expected<std::vector<ScannedCImportSite>, cp::Error> Scan() const;
  std::expected<BindingPaths, cp::Error> ResolvePaths(
      const cp::CInteropConfig& cfg) const;
  std::expected<void, cp::Error> ResolveLinks(
      const cp::CInteropConfig& cfg,
      const std::vector<fs::path>& resolved_lib_dirs) const;
  std::vector<std::string> Arguments(
      const BindingJob& job, const cp::CImport& synth,
      const std::vector<fs::path>& pkg_cs_include_dirs) const;
  std::expected<void, cp::Error> Bind(
      const BindingJob& job,
      const std::vector<fs::path>& pkg_cs_include_dirs) const;
};

std::expected<std::vector<ScannedCImportSite>, cp::Error>
PackageBindings::Scan() const {
  const auto& target = request.target;
  const auto& profile_chain = request.profile_chain;
  const auto& feature_sets = request.feature_sets;
  // Scan `.agni` sources of this package (plus pkg.entry if outside source_root
  // and tests/*.agni on root) using Lex, ParseDeclOnly and SelectTarget.
  Agni::BuildConfig pkg_build_cfg;
  pkg_build_cfg.target = &target;
  pkg_build_cfg.profiles =
      profile_chain.empty() ? std::vector<std::string>{"dev"} : profile_chain;
  pkg_build_cfg.features_declared = true;
  pkg_build_cfg.test_build = is_root && request.test_command;
  for (const auto& [fname, unused_deps] : pkg.m_Features) {
    (void)unused_deps;
    pkg_build_cfg.declared_features.push_back(fname);
  }
  if (const auto fit = feature_sets.find(pkg_id); fit != feature_sets.end()) {
    pkg_build_cfg.features.assign(fit->second.begin(), fit->second.end());
  }

  std::vector<ScannedCImportSite> scanned_sites;
  std::set<fs::path> scanned_paths;
  auto scan_file = [&](const fs::path& cx_file, const Agni::BuildConfig& cfg) {
    std::error_code cec;
    const fs::path norm = fs::weakly_canonical(cx_file, cec);
    const fs::path& key = norm.empty() ? cx_file : norm;
    if (!scanned_paths.insert(key).second) {
      return;
    }
    const auto read = Agni::ReadBounded(cx_file, size_t{16} * 1024 * 1024);
    if (read.m_Status != Agni::BoundedRead::Status::Ok) {
      return;
    }
    ScanCImports(cx_file, read.m_Text, cfg, scanned_sites);
  };
  std::error_code dir_ec;
  if (!pkg.m_SourceRoot.empty() && fs::is_directory(pkg.m_SourceRoot, dir_ec)) {
    const auto sources = cp::TryModuleSources(pkg);
    if (!sources) {
      return std::unexpected(sources.error());
    }
    for (const auto& src_file : *sources) {
      scan_file(src_file, pkg_build_cfg);
    }
  }
  if (!pkg.m_Entry.empty() && fs::is_regular_file(pkg.m_Entry, dir_ec)) {
    scan_file(pkg.m_Entry, pkg_build_cfg);
  }
  if (is_root) {
    Agni::BuildConfig test_cfg = pkg_build_cfg;
    test_cfg.test_build = true;
    for (const auto& tf : request.test_files) {
      scan_file(tf, test_cfg);
    }
  }

  return scanned_sites;
}

std::vector<std::string> PackageBindings::Arguments(
    const BindingJob& job, const cp::CImport& synth,
    const std::vector<fs::path>& pkg_cs_include_dirs) const {
  // Construct bind-c argument list for request resolution and execution.
  std::vector<std::string> args{
      "bind-c",       "--cimport",
      "--header",     job.header_spec,
      "--module",     cp::CImportModuleDeclaration(synth),
      "--target",     request.target.name,
      "--caller-dir", job.caller_dir.string(),
      "--cache-dir",  cache_dir.string(),
  };
  if (!is_root) {
    args.emplace_back("--dependency");
  }
  args.insert(args.end(), {"--confine", pkg.m_Root.string()});
  for (const auto& sub_dir : job.inc_confine) {
    args.insert(args.end(), {"--confine", sub_dir.string()});
  }
  for (const auto& d : pkg_cs_include_dirs) {
    args.insert(args.end(), {"--confine", d.string()});
  }
  if (is_root) {
    for (const auto& d : vendor_stage_dirs) {
      args.insert(args.end(), {"--confine", d.string()});
    }
  }
  for (const auto& inc : job.inc_dirs) {
    args.insert(args.end(), {"--include", inc.string()});
  }
  for (const auto& sinc : job.sys_dirs) {
    args.insert(args.end(), {"--system-include", sinc.string()});
  }
  if (synth.m_ClangBuiltins) {
    args.emplace_back("--clang-builtins");
  }
  for (const auto& def : job.cfg.m_Defines) {
    args.insert(args.end(), {"--define", def});
  }
  if (job.overlay) {
    args.insert(args.end(), {"--overlay", job.overlay->string()});
  }
  if (!job.cfg.m_StripPrefix.empty()) {
    args.insert(args.end(), {"--strip-prefix", job.cfg.m_StripPrefix});
  }
  if (!job.cfg.m_DylibTable.empty()) {
    args.insert(args.end(), {"--dylib-table", job.cfg.m_DylibTable});
  }
  for (const auto& pc : job.cfg.m_PkgConfig) {
    args.insert(args.end(), {"--pkg-config", pc});
  }

  return args;
}

std::expected<void, cp::Error> PackageBindings::Bind(
    const BindingJob& job,
    const std::vector<fs::path>& pkg_cs_include_dirs) const {
  const auto& target = request.target;
  const auto& root = request.root;
  const auto entry_it = request.graph.m_Packages.find(request.graph.m_Entry);
  if (entry_it == request.graph.m_Packages.end()) {
    return std::unexpected(
        cp::Error("PKG0002", "[c-interop] entry package missing from graph"));
  }
  const auto& entry_pkg = entry_it->second;
  cp::CImport synth;
  synth.m_Name = job.lock_name;
  synth.m_Module = job.module;
  synth.m_ClangBuiltins = job.cfg.m_ClangBuiltins.value_or(true);
  synth.m_Defines = job.cfg.m_Defines;
  synth.m_DylibTable = job.cfg.m_DylibTable;

  auto args = Arguments(job, synth, pkg_cs_include_dirs);
  std::string req_err;
  const auto req = Agni::BindC::ResolveCImportRequest(args, req_err);
  if (!req) {
    return std::unexpected(
        cp::Error("PKG0001", "package " + pkg.m_Name + " [c-interop] '" +
                                 job.header_spec + "': " + req_err));
  }

  // Ensure `.agni/cimport/` has no planted symlinks before probing/writing.
  if (const auto ok =
          Agni::TryRequireNoLinks(root, fs::path(state_dir), "state directory");
      !ok) {
    return std::unexpected(cp::Error("PKG0002", ok.error()));
  }
  std::error_code ec;
  if (fs::exists(cache_dir, ec)) {
    if (const auto ok = Agni::TryRequireNoLinks(
            root, fs::path(state_dir) / "cimport", "cimport cache directory");
        !ok) {
      return std::unexpected(cp::Error("PKG0002", ok.error()));
    }
  }

  const bool vendored_root = is_root && cp::CImportIsVendored(root, synth);
  std::optional<Agni::BindC::CImportCacheHit> hit;
  if (vendored_root) {
    const auto vend_cx = cp::CImportVendored(root, synth);
    const auto vend_man = Agni::BindC::ManifestPath(vend_cx);
    std::string mwhy;
    const auto man = Agni::BindC::ReadManifest(vend_man, mwhy);
    const auto cxb = Agni::ReadBounded(vend_cx, Agni::BindC::k_HeaderMaxBytes);
    if (!man || cxb.m_Status != Agni::BoundedRead::Status::Ok) {
      return std::unexpected(
          cp::Error("PKG0002", "vendored [c-interop] module '" + job.module +
                                   "' is missing or unreadable"));
    }
    if (request.vendor) {
      // --vendor falls through to regenerate/update vendored output below.
    } else {
      auto row = CInteropLockRow(job.lock_name, pkg.m_Root, target, req->m_Roots,
                                 *man, vend_cx);
      if (!row) {
        return std::unexpected(row.error());
      }
      out.lock_rows.push_back(std::move(*row));
      out.lock_names.insert(job.lock_name);
      if (is_root) {
        out.entry_c_imports.push_back(std::move(synth));
      } else {
        out.per_pkg_c_imports[pkg_id].push_back(std::move(synth));
      }
      return {};
    }
  }

  if (request.locked && !request.allow_generate) {
    hit = Agni::BindC::ProbeCImportCache(req->m_Paths, req->m_KeyInput,
                                          req->m_TargetProfile, req->m_Module,
                                          req->m_Roots);
    if (!hit) {
      return std::unexpected(cp::Error(
          "PKG0007",
          "[c-interop] binding for '" + job.header_spec +
              "' is missing or drifted from cached headers/lock; run " +
              std::string(Agni::k_ToolName) + " build without --locked"));
    }
  } else {
    fs::create_directories(cache_dir, ec);
    if (ec) {
      return std::unexpected(
          cp::Error("PKG0002", "cannot create cimport cache directory: " +
                                   ec.message()));
    }
    const int code = Agni::cli::RunProjectBinding(args);
    if (code != 0) {
      return std::unexpected(
          cp::Error("PKG0001", "package " + pkg.m_Name + " [c-interop] '" +
                                   job.header_spec + "' bind-c failed"));
    }
    hit = Agni::BindC::ProbeCImportCache(req->m_Paths, req->m_KeyInput,
                                          req->m_TargetProfile, req->m_Module,
                                          req->m_Roots);
    if (!hit) {
      return std::unexpected(
          cp::Error("PKG0002", "package " + pkg.m_Name +
                                   " [c-interop] cache output "
                                   "missing after generation"));
    }
  }

  // Sync generated module into attach_c_imports layout ONLY when bytes change
  // so compiler incremental cache keeps warm timestamps.
  fs::path mod_cx;
  if (is_root) {
    mod_cx = cp::CImportOutput(entry_pkg.m_Root, synth);
  } else {
    mod_cx = entry_pkg.m_Root / state_dir / "c-import" / "deps" /
             SanitizePkgIdForDir(pkg_id);
    std::vector<std::string> segs;
    size_t seg_pos = 0;
    while (true) {
      const size_t sep = synth.m_Module.find("::", seg_pos);
      segs.push_back(synth.m_Module.substr(seg_pos, sep == std::string::npos
                                                      ? std::string::npos
                                                      : sep - seg_pos));
      if (sep == std::string::npos) {
        break;
      }
      seg_pos = sep + 2;
    }
    for (const auto& seg : segs) {
      mod_cx /= seg;
    }
    if (segs.size() == 1) {
      mod_cx /= "lib";
    }
    mod_cx += ".agni";
  }
  if (const auto ok = Agni::TryRequireNoLinks(
          root, mod_cx.lexically_relative(root), "c-import module file");
      !ok) {
    return std::unexpected(cp::Error("PKG0002", ok.error()));
  }
  if (const auto ok = Agni::cli::WriteGeneratedFileIfChanged(mod_cx, hit->m_CxText);
      !ok) {
    return std::unexpected(ok.error());
  }

  if (is_root && request.vendor) {
    const auto vend_cx = cp::CImportVendored(root, synth);
    if (const auto ok =
            Agni::cli::WriteGeneratedFileIfChanged(vend_cx, hit->m_CxText);
        !ok) {
      return std::unexpected(ok.error());
    }
    const auto man_bytes = Agni::ReadBounded(hit->m_Paths.m_ManifestPath,
                                             Agni::BindC::k_ManifestMaxBytes);
    if (man_bytes.m_Status == Agni::BoundedRead::Status::Ok) {
      if (const auto ok = Agni::cli::WriteGeneratedFileIfChanged(
              Agni::BindC::ManifestPath(vend_cx), man_bytes.m_Text);
          !ok) {
        return std::unexpected(ok.error());
      }
    }
  }

  auto row = CInteropLockRow(job.lock_name, pkg.m_Root, target, req->m_Roots,
                             hit->m_Manifest, hit->m_Paths.m_CxPath);
  if (!row) {
    return std::unexpected(row.error());
  }
  out.lock_rows.push_back(std::move(*row));
  out.lock_names.insert(job.lock_name);
  if (is_root) {
    out.entry_c_imports.push_back(std::move(synth));
  } else {
    out.per_pkg_c_imports[pkg_id].push_back(std::move(synth));
  }
  return {};
}

std::expected<BindingPaths, cp::Error> PackageBindings::ResolvePaths(
    const cp::CInteropConfig& cfg) const {
  BindingPaths paths;
  // Confine binding to the resolved include subpaths. Library directories,
  // overlays and entire environment roots must stay outside this list.
  const auto resolve = [&](const std::string& raw,
                           bool confine) -> std::expected<fs::path, cp::Error> {
    std::string reason;
    auto resolved = Agni::BindC::ResolveInteropPath(pkg.m_Root, raw, is_root,
                                                     reason, nullptr);
    if (!resolved) {
      return std::unexpected(
          cp::Error("PKG0001",
                    "package " + pkg.m_Name + " [c-interop]: " + reason));
    }
    if (confine) {
      const fs::path canon = Agni::BindC::CanonicalConfinedPath(*resolved);
      if (!canon.empty() &&
          std::find(paths.confined.begin(), paths.confined.end(), canon) ==
              paths.confined.end()) {
        paths.confined.push_back(canon);
      }
    }
    return std::move(*resolved);
  };
  for (const auto& raw : cfg.m_IncludeDirs) {
    auto resolved = resolve(raw, true);
    if (!resolved) {
      return std::unexpected(resolved.error());
    }
    paths.includes.push_back(std::move(*resolved));
  }
  for (const auto& raw : cfg.m_SystemIncludes) {
    auto resolved = resolve(raw, true);
    if (!resolved) {
      return std::unexpected(resolved.error());
    }
    paths.system.push_back(std::move(*resolved));
  }
  for (const auto& raw : cfg.m_LibraryDirs) {
    auto resolved = resolve(raw, false);
    if (!resolved) {
      return std::unexpected(resolved.error());
    }
    paths.libraries.push_back(std::move(*resolved));
  }
  if (!cfg.m_Overlay.empty()) {
    auto resolved = resolve(cfg.m_Overlay, false);
    if (!resolved) {
      return std::unexpected(resolved.error());
    }
    paths.overlay = std::move(*resolved);
  }
  return paths;
}

std::expected<void, cp::Error> PackageBindings::ResolveLinks(
    const cp::CInteropConfig& cfg,
    const std::vector<fs::path>& resolved_lib_dirs) const {
  auto push_link_lib =
      [&](const std::string& lib) -> std::expected<void, cp::Error> {
    if (!Agni::BindC::ValidLinkLibName(lib)) {
      return std::unexpected(
          cp::Error("PKG0001", "[c-interop] invalid library name"));
    }
    if (std::find(out.link_libraries.begin(), out.link_libraries.end(), lib) ==
        out.link_libraries.end()) {
      out.link_libraries.push_back(lib);
    }
    return {};
  };
  auto push_link_archive = [&](const fs::path& arch) {
    if (std::find(out.link_archives.begin(), out.link_archives.end(), arch) ==
        out.link_archives.end()) {
      out.link_archives.push_back(arch);
    }
  };

  const bool windows = std::string_view(request.target.os) == "windows";
  if (!is_root && !cfg.m_PkgConfig.empty()) {
    return std::unexpected(
        cp::Error("PKG0001",
                  "package " + pkg.m_Name +
                      " [c-interop]: pkg_config is restricted to root "
                      "package"));
  }
  std::vector<std::string> eff_libs = cfg.m_Libs;
  std::vector<fs::path> eff_lib_dirs = resolved_lib_dirs;
  if (!cfg.m_PkgConfig.empty()) {
    std::string perr;
    const auto pkg_cfg = Agni::BindC::ResolvePkgConfig(cfg.m_PkgConfig, is_root,
                                                        "", 30000, perr);
    if (!pkg_cfg) {
      return std::unexpected(
          cp::Error("PKG0001",
                    "package " + pkg.m_Name + " [c-interop]: " + perr));
    }
    for (const auto& ld : pkg_cfg->m_LibraryDirs) {
      eff_lib_dirs.emplace_back(ld);
    }
    for (const auto& lb : pkg_cfg->m_Libs) {
      if (std::find(eff_libs.begin(), eff_libs.end(), lb) == eff_libs.end()) {
        eff_libs.push_back(lb);
      }
    }
  }
  for (const auto& lib_name : eff_libs) {
    if (!Agni::valid_link_library(lib_name) ||
        lib_name.find("..") != std::string::npos) {
      return std::unexpected(
          cp::Error("PKG0001",
                    "package " + pkg.m_Name + " [c-interop] invalid lib"));
    }
    std::optional<fs::path> static_arch;
    std::error_code ec;
    for (const auto& ldir : eff_lib_dirs) {
      const fs::path canon_ldir = Agni::BindC::CanonicalConfinedPath(ldir);
      const fs::path cand =
          ldir / (windows ? (lib_name + ".lib") : ("lib" + lib_name + ".a"));
      if (fs::is_symlink(cand, ec)) {
        return std::unexpected(
            cp::Error("PKG0001",
                      "package " + pkg.m_Name +
                          " [c-interop] symlinked library disallowed"));
      }
      if (fs::is_regular_file(cand, ec)) {
        const fs::path canon_cand = Agni::BindC::CanonicalConfinedPath(cand);
        if (!Agni::BindC::PathWithinRoot(canon_cand, canon_ldir)) {
          return std::unexpected(
              cp::Error("PKG0001",
                        "package " + pkg.m_Name +
                            " [c-interop] library escapes library_dirs"));
        }
        static_arch = canon_cand;
        break;
      }
    }
    if (static_arch) {
      push_link_archive(*static_arch);
    } else if (const auto ok = push_link_lib(lib_name); !ok) {
      return ok;
    }
  }
  return {};
}

std::expected<void, cp::Error> PackageBindings::Prepare(
    const std::vector<fs::path>& root_cs_include_dirs) const {
  const auto& target = request.target;
  const cp::CInteropConfig* target_over = nullptr;
  if (const auto tit = pkg.m_CInterop.m_Targets.find(target.name);
      tit != pkg.m_CInterop.m_Targets.end()) {
    target_over = &tit->second;
  }
  const cp::CInteropConfig eff =
      MergeCInteropConfig(pkg.m_CInterop.m_Base, target_over, true);

  // Enforce root-only pkg_config even if declared via target override.
  if (!is_root && !eff.m_PkgConfig.empty()) {
    return std::unexpected(
        cp::Error("PKG0001",
                  "package " + pkg.m_Name +
                      " [c-interop]: pkg_config is restricted to root package"));
  }

  if (pkg.m_CInterop.m_Present) {
    const auto paths = ResolvePaths(eff);
    if (!paths) {
      return std::unexpected(paths.error());
    }
    if (const auto ok = ResolveLinks(eff, paths->libraries); !ok) {
      return ok;
    }
  }

  const auto scanned_sites = Scan();
  if (!scanned_sites) {
    return std::unexpected(scanned_sites.error());
  }
  // Collect all C header bindings required by this package:
  // 1) [c-interop] headers = ...
  // 2) [c-interop.<subname>] sub-tables
  // 3) Scanned source `import c` / `@import_c` declarations
  std::vector<fs::path> pkg_cs_include_dirs;
  if (is_root) {
    pkg_cs_include_dirs = root_cs_include_dirs;
  } else {
    auto dirs = CollectPkgCSourceIncludeDirs(pkg);
    if (!dirs) {
      return std::unexpected(dirs.error());
    }
    pkg_cs_include_dirs = std::move(*dirs);
  }
  std::vector<BindingJob> jobs;
  std::map<std::string, size_t> by_module;

  auto add_job = [&](BindingJob job) -> std::expected<void, cp::Error> {
    const std::string key = job.module;
    if (const auto found = by_module.find(key); found != by_module.end()) {
      const auto& prev = jobs[found->second];
      const bool same_resolved =
          !prev.resolved_header.empty() && !job.resolved_header.empty()
              ? (prev.resolved_header == job.resolved_header)
              : (prev.header_spec == job.header_spec &&
                 prev.caller_dir == job.caller_dir);
      if (!same_resolved || prev.cfg.m_Defines != job.cfg.m_Defines ||
          prev.cfg.m_StripPrefix != job.cfg.m_StripPrefix ||
          prev.cfg.m_DylibTable != job.cfg.m_DylibTable ||
          prev.overlay != job.overlay) {
        return std::unexpected(
            cp::Error("PKG0001",
                      "conflicting C import bindings for module '" + key +
                          "' in package " + pkg.m_Name));
      }
      return {};
    }
    if (is_root && pkg.m_CImports.contains(job.alias)) {
      return std::unexpected(
          cp::Error("PKG0001", "[c-interop] module '" + job.module +
                                   "' duplicates existing [c-import." +
                                   job.alias + "]"));
    }
    by_module.emplace(key, jobs.size());
    jobs.push_back(std::move(job));
    return {};
  };

  auto make_job = [&](const std::string& alias, const std::string& module_path,
                      const std::string& header_spec,
                      const fs::path& caller_dir,
                      const cp::CInteropConfig& cfg)
      -> std::expected<BindingJob, cp::Error> {
    BindingJob job;
    job.alias = alias;
    job.module = module_path;
    job.header_spec = header_spec;
    job.caller_dir = Agni::BindC::CanonicalConfinedPath(caller_dir);
    job.cfg = cfg;
    auto paths = ResolvePaths(cfg);
    if (!paths) {
      return std::unexpected(paths.error());
    }
    job.inc_confine = std::move(paths->confined);
    job.inc_dirs = std::move(paths->includes);
    job.sys_dirs = std::move(paths->system);
    job.overlay = std::move(paths->overlay);
    // Append package `[c-source]` include dirs, and root
    // `vendor-stage/<lib>/include`.
    for (const auto& d : pkg_cs_include_dirs) {
      if (std::find(job.inc_dirs.begin(), job.inc_dirs.end(), d) ==
          job.inc_dirs.end()) {
        job.inc_dirs.push_back(d);
      }
    }
    if (is_root) {
      for (const auto& d : vendor_stage_dirs) {
        if (std::find(job.inc_dirs.begin(), job.inc_dirs.end(), d) ==
            job.inc_dirs.end()) {
          job.inc_dirs.push_back(d);
        }
      }
    }
    // Resolve canonical header path so identical imports from different
    // subdirs/tests deduplicate cleanly.
    {
      std::string herr;
      if (const auto spec =
              Agni::BindC::ValidateHeaderSpec(header_spec, herr)) {
        std::vector<fs::path> search_roots;
        if (spec->m_IsAngledSystem) {
          search_roots.insert(search_roots.end(), job.sys_dirs.begin(),
                              job.sys_dirs.end());
          search_roots.insert(search_roots.end(), job.inc_dirs.begin(),
                              job.inc_dirs.end());
        } else {
          search_roots.push_back(job.caller_dir);
          search_roots.insert(search_roots.end(), job.inc_dirs.begin(),
                              job.inc_dirs.end());
        }
        std::error_code rec;
        for (const auto& sr : search_roots) {
          const fs::path csr = Agni::BindC::CanonicalConfinedPath(sr);
          const fs::path cand = Agni::BindC::CanonicalConfinedPath(
              csr / fs::path(spec->m_InnerPath));
          if (Agni::BindC::PathWithinRoot(cand, csr) &&
              fs::is_regular_file(cand, rec)) {
            job.resolved_header = cand;
            break;
          }
        }
      }
    }
    job.lock_name =
        (is_root ? std::string("cinterop_")
                 : ("cinterop_" + SanitizePkgIdForDir(pkg_id) + "_")) +
        alias;
    return job;
  };

  for (const auto& [alias, spec] : eff.m_Headers) {
    auto job = make_job(alias, "c::" + alias, spec, pkg.m_Root, eff);
    if (!job) {
      return std::unexpected(job.error());
    }
    if (const auto ok = add_job(std::move(*job)); !ok) {
      return ok;
    }
  }
  for (const auto& [subname, subcfg] : pkg.m_CInterop.m_Named) {
    const cp::CInteropConfig* sub_t = nullptr;
    if (const auto nt = pkg.m_CInterop.m_NamedTargets.find(subname);
        nt != pkg.m_CInterop.m_NamedTargets.end()) {
      if (const auto tit = nt->second.find(target.name);
          tit != nt->second.end()) {
        sub_t = &tit->second;
      }
    }
    const cp::CInteropConfig merged_sub = MergeCInteropConfig(
        MergeCInteropConfig(eff, &subcfg, true), sub_t, true);
    if (!is_root && !merged_sub.m_PkgConfig.empty()) {
      return std::unexpected(
          cp::Error("PKG0001", "package " + pkg.m_Name + " [c-interop." +
                                   subname +
                                   "]: pkg_config is restricted to root "
                                   "package"));
    }
    // Resolve and push links declared inside `[c-interop.<subname>]` / its
    // target override.
    {
      const auto paths = ResolvePaths(merged_sub);
      if (!paths) {
        return std::unexpected(paths.error());
      }
      cp::CInteropConfig sub_link_only;
      sub_link_only.m_Libs =
          sub_t && !sub_t->m_Libs.empty() ? sub_t->m_Libs : subcfg.m_Libs;
      sub_link_only.m_PkgConfig = sub_t && !sub_t->m_PkgConfig.empty()
                                     ? sub_t->m_PkgConfig
                                     : subcfg.m_PkgConfig;
      if (!sub_link_only.m_Libs.empty() || !sub_link_only.m_PkgConfig.empty()) {
        if (const auto ok = ResolveLinks(sub_link_only, paths->libraries);
            !ok) {
          return ok;
        }
      }
    }
    if (!merged_sub.m_Header.empty()) {
      const std::string mod =
          merged_sub.m_Module.empty() ? ("c::" + subname) : merged_sub.m_Module;
      auto job = make_job(subname, mod, merged_sub.m_Header, pkg.m_Root, merged_sub);
      if (!job) {
        return std::unexpected(job.error());
      }
      if (const auto ok = add_job(std::move(*job)); !ok) {
        return ok;
      }
    }
    std::map<std::string, std::string> sub_headers = subcfg.m_Headers;
    if (sub_t) {
      for (const auto& [ak, hv] : sub_t->m_Headers) {
        sub_headers[ak] = hv;
      }
    }
    for (const auto& [alias, spec] : sub_headers) {
      auto job = make_job(alias, "c::" + alias, spec, pkg.m_Root, merged_sub);
      if (!job) {
        return std::unexpected(job.error());
      }
      if (const auto ok = add_job(std::move(*job)); !ok) {
        return ok;
      }
    }
  }
  for (const auto& site : *scanned_sites) {
    auto job = make_job(site.alias, "c::" + site.alias, site.header_spec,
                        site.caller_dir, eff);
    if (!job) {
      return std::unexpected(job.error());
    }
    if (const auto ok = add_job(std::move(*job)); !ok) {
      return ok;
    }
  }

  for (const auto& job : jobs) {
    if (const auto ok = Bind(job, pkg_cs_include_dirs); !ok) {
      return ok;
    }
  }
  return {};
}
}  // namespace

std::expected<CInteropPrepared, cp::Error> CInteropRequest::Prepare() const {
  CInteropPrepared out;
  const auto entry_it = graph.m_Packages.find(graph.m_Entry);
  if (entry_it == graph.m_Packages.end()) {
    return std::unexpected(
        cp::Error("PKG0002", "[c-interop] entry package missing from graph"));
  }
  const auto& entry_pkg = entry_it->second;
  const std::string state_dir = std::string(".agni");
  const fs::path cache_dir = root / state_dir / "cimport";
  // Verify state_dir & `.agni/cimport` hold no planted links BEFORE any write.
  if (const auto ok =
          Agni::TryRequireNoLinks(root, fs::path(state_dir), "state directory");
      !ok) {
    return std::unexpected(cp::Error("PKG0002", ok.error()));
  }
  std::error_code ec;
  if (fs::exists(cache_dir, ec)) {
    if (const auto ok = Agni::TryRequireNoLinks(
            root, fs::path(state_dir) / "cimport", "cimport cache directory");
        !ok) {
      return std::unexpected(cp::Error("PKG0002", ok.error()));
    }
  }
  // Only root package gets vendor-stage and root [c-source] include
  // auto-discovery.
  const auto root_cs_include_dirs = CollectPkgCSourceIncludeDirs(entry_pkg);
  if (!root_cs_include_dirs) {
    return std::unexpected(root_cs_include_dirs.error());
  }
  const auto vendor_stage_dirs = DiscoverVendorStageIncludes(root, exe_dir);

  // Order root package first, then dependencies deterministically by id.
  std::vector<std::string> pkg_ids{graph.m_Entry};
  for (const auto& [id, unused_pkg] : graph.m_Packages) {
    (void)unused_pkg;
    if (id != graph.m_Entry) {
      pkg_ids.push_back(id);
    }
  }

  for (const std::string& pkg_id : pkg_ids) {
    const PackageBindings package{*this,
                                  pkg_id,
                                  graph.m_Packages.at(pkg_id),
                                  pkg_id == graph.m_Entry,
                                  vendor_stage_dirs,
                                  state_dir,
                                  cache_dir,
                                  out};
    if (const auto ok = package.Prepare(*root_cs_include_dirs); !ok) {
      return std::unexpected(ok.error());
    }
  }
  return out;
}
}  // namespace Agni::cli
