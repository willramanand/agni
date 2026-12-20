#include "ffi/bind_c/BindC.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "ffi/bind_c/Options.hpp"
#include "ffi/bind_c/Generator.hpp"
#include "ffi/bind_c/Cache.hpp"
#include "ffi/bind_c/Watchdog.hpp"
#include "ffi/bind_c/CImportCache.hpp"
#include "ffi/bind_c/ClangFallback.hpp"
#include "ffi/bind_c/Libclang.hpp"
#include "ffi/bind_c/Manifest.hpp"
#include "ffi/bind_c/Overlay.hpp"
#include "ffi/CInteropConfig.hpp"
#include "model/Type.hpp"
#include "native_tools.hpp"
#include "platform/CacheLocation.hpp"
#include "platform/Files.hpp"
#include "support/ToolName.hpp"
#include "syntax/Identifier.hpp"
#include "target.hpp"

namespace Agni::bind_c {
namespace fs = std::filesystem;
namespace {


struct PreparedRequest {
  const TargetDescription* target = nullptr;
  fs::path base_caller_dir;
  std::string raw_header_spec;
  fs::path header;
  std::vector<fs::path> roots;
  std::vector<fs::path> bound;
  std::vector<fs::path> system_roots;
  std::vector<std::string> arguments;
  std::string opt_dig;
  CImportRequestKeyInput key_input;
  CImportCachePaths cache_paths;
};

std::expected<PreparedRequest, std::string> PrepareRequest(Options& options) {
  const TargetDescription* target = find_target(options.target);
  if (!target) {
    return std::unexpected("unknown target profile (" + std::string(k_ToolName) +
                           " capabilities lists them)");
  }
  if (options.com && std::string_view(target->os) != "windows") {
    // COM is Windows-only (H9.3b): the Linux leg binds the same headers without
    // --com.
    return std::unexpected(
        "--com binds Windows COM interfaces: use a windows target profile");
  }
  if (!options.com_implement.empty() && !options.com) {
    return std::unexpected("--com-implement needs --com");
  }
  std::error_code error;
  const fs::path base_caller_dir =
      CanonicalConfinedPath(options.caller_dir.empty() ? fs::current_path(error)
                                                       : options.caller_dir);
  for (const std::string& entry : options.env_includes) {
    std::string env_err;
    const auto resolved = ResolveInteropPath(base_caller_dir, entry,
                                             !options.dependency_mode, env_err);
    if (!resolved) {
      return std::unexpected(env_err);
    }
    options.includes.push_back(*resolved);
    if (!options.confine.empty()) {
      options.confine.push_back(*resolved);
    }
  }
  for (const std::string& entry : options.env_system_includes) {
    std::string env_err;
    const auto resolved = ResolveInteropPath(base_caller_dir, entry,
                                             !options.dependency_mode, env_err);
    if (!resolved) {
      return std::unexpected(env_err);
    }
    options.system_includes.push_back(*resolved);
    if (!options.confine.empty()) {
      options.confine.push_back(*resolved);
    }
  }
  if (!options.pkg_configs.empty()) {
    std::string pkg_err;
    const auto pkg_cfg =
        ResolvePkgConfig(options.pkg_configs, !options.dependency_mode,
                         options.pkg_config_bin, 30000, pkg_err);
    if (!pkg_cfg) {
      return std::unexpected(pkg_err);
    }
    for (const std::string& inc : pkg_cfg->include_dirs) {
      options.includes.emplace_back(inc);
      if (!options.confine.empty()) {
        options.confine.emplace_back(inc);
      }
    }
    for (const std::string& sys_inc : pkg_cfg->system_includes) {
      options.system_includes.emplace_back(sys_inc);
      if (!options.confine.empty()) {
        options.confine.emplace_back(sys_inc);
      }
    }
    for (const std::string& def : pkg_cfg->defines) {
      options.defines.push_back(def);
    }
  }

  const std::string raw_header_spec = options.raw_header.empty()
                                          ? options.header.generic_string()
                                          : options.raw_header;
  if (options.cimport_mode) {
    std::string h_err;
    const auto spec = ValidateHeaderSpec(raw_header_spec, h_err);
    if (!spec) {
      return std::unexpected(h_err);
    }
    std::vector<fs::path> search_roots;
    if (spec->is_angled_system) {
      for (const fs::path& dir : options.system_includes) {
        search_roots.push_back(dir);
      }
      for (const fs::path& dir : options.includes) {
        search_roots.push_back(dir);
      }
    } else {
      search_roots.push_back(base_caller_dir);
      for (const fs::path& dir : options.includes) {
        search_roots.push_back(dir);
      }
    }
    bool found_hdr = false;
    for (const fs::path& root : search_roots) {
      const fs::path cand =
          CanonicalConfinedPath(root / fs::path(spec->inner_path));
      if (PathWithinRoot(cand, CanonicalConfinedPath(root)) &&
          fs::is_regular_file(cand, error)) {
        options.header = cand;
        found_hdr = true;
        break;
      }
    }
    if (!found_hdr) {
      return std::unexpected("--header not found inside declared roots: " +
                             raw_header_spec);
    }
  }
  if (!fs::is_regular_file(options.header, error)) {
    return std::unexpected("--header is not a readable file: " +
                           options.header.string());
  }
  const fs::path header = CanonicalOrEmpty(options.header);
  std::vector<fs::path> roots{header.parent_path()};
  std::vector<fs::path> bound{header.parent_path()};
  std::vector<fs::path> system_roots;
  std::vector<std::string> arguments{
      "-x", "c", "-std=c11", "-target", target->llvm_triple, "-nostdinc"};
  for (const fs::path& include : options.includes) {
    if (!fs::is_directory(include, error)) {
      return std::unexpected("--include is not a directory: " +
                             include.string());
    }
    const fs::path root = CanonicalOrEmpty(include);
    roots.push_back(root);
    bound.push_back(root);
    arguments.push_back("-I" + root.string());
  }
  if (options.sysroot) {
    if (!fs::is_directory(*options.sysroot, error)) {
      return std::unexpected("--sysroot is not a directory: " +
                             options.sysroot->string());
    }
    const fs::path root = CanonicalOrEmpty(*options.sysroot);
    roots.push_back(root);
    arguments.push_back("--sysroot=" + root.string());
    arguments.push_back("-isystem");
    arguments.push_back((root / "usr" / "include").string());
  }
  for (const fs::path& include : options.system_includes) {
    if (!fs::is_directory(include, error)) {
      return std::unexpected("--system-include is not a directory: " +
                             include.string());
    }
    const fs::path root = CanonicalOrEmpty(include);
    roots.push_back(root);
    system_roots.push_back(root);
    arguments.push_back("-isystem");
    arguments.push_back(root.string());
  }
  if (options.clang_builtins) {
    const auto builtins = ClangBuiltinInclude(
        options.clang_fallback || options.force_clang_fallback,
        options.clang_bin);
    if (!builtins) {
      return std::unexpected(
          "--clang-builtins: no lib/clang/<version>/include with stddef.h "
          "beside "
          "the configured libclang");
    }
    const fs::path root = CanonicalOrEmpty(*builtins);
    roots.push_back(root);
    arguments.push_back("-isystem");
    arguments.push_back(root.string());
  }
  if (!options.confine.empty()) {
    std::vector<fs::path> confine;
    confine.reserve(options.confine.size());
    for (const fs::path& directory : options.confine) {
      confine.push_back(CanonicalOrEmpty(directory));
    }
    const auto confined = [&](const fs::path& path) {
      return !path.empty() &&
             std::any_of(
                 confine.begin(), confine.end(), [&](const fs::path& dir) {
                   return !dir.empty() && (path == dir || Under(path, dir));
                 });
    };
    // The resolved roots clang gets (`bound` = header dir + includes): the
    // inclusion check after the parse holds every opened file to them. Sysroot
    // / builtins: toolchain.
    if (!confined(header)) {
      return std::unexpected(
          "--header resolves outside the --confine directories (a link "
          "swapped in after the manifest check?)");
    }
    for (const fs::path& root : bound) {
      if (!confined(root)) {
        return std::unexpected(
            "an --include resolves outside the --confine directories");
      }
    }
    for (const fs::path& root : system_roots) {
      if (!confined(root)) {
        return std::unexpected(
            "a --system-include resolves outside the --confine directories");
      }
    }
  }
  for (const std::string& define : options.defines) {
    arguments.push_back("-D" + define);
  }
  PreparedRequest req{
      target,
      base_caller_dir,
      raw_header_spec,
      header,
      std::move(roots),
      std::move(bound),
      std::move(system_roots),
      std::move(arguments),
      OptionsDigest(options),
      {},
      {},
  };
  if (!options.cache_dir.empty()) {
    const fs::path libclang_file = LibclangPath();
    const bool use_libclang = !options.force_clang_fallback &&
                              !libclang_file.empty() &&
                              fs::is_regular_file(libclang_file, error);
    std::string tool_dig;
    if (use_libclang) {
      tool_dig = LibclangDigest();
    } else if (options.clang_fallback || options.force_clang_fallback) {
      tool_dig = fallback_detail::DigestToolFile(
          fs::path(fallback_detail::FindClangExecutable(options.clang_bin)));
    } else {
      tool_dig = "?";
    }
    Hasher roots_hasher;
    for (const fs::path& r : req.roots) {
      const std::string rs = r.generic_string();
      roots_hasher.Update(std::to_string(rs.size()));
      roots_hasher.Update(":");
      roots_hasher.Update(rs);
    }
    req.key_input = CImportRequestKeyInput{
        target->llvm_triple,
        raw_header_spec,
        base_caller_dir.generic_string(),
        req.opt_dig,
        roots_hasher.GetHexDigest(),
        options.overlay_digest,
        tool_dig,
    };
    req.cache_paths =
        BuildCImportCachePaths(options.cache_dir, options.target, req.key_input);
  }
  return req;
}

std::expected<int, std::string> Generate(Options options,
                                          const Overlay* overlay) {
  auto req_opt = PrepareRequest(options);
  if (!req_opt) {
    return std::unexpected(std::move(req_opt.error()));
  }
  PreparedRequest& req = *req_opt;
  const TargetDescription* target = req.target;
  const fs::path& header = req.header;
  const std::vector<fs::path>& roots = req.roots;
  const std::vector<fs::path>& bound = req.bound;
  const std::vector<std::string>& arguments = req.arguments;
  const std::string& opt_dig = req.opt_dig;
  std::error_code error;
  fs::path out;
  fs::path manifest_file;
  std::string request_key_override;
  if (!options.cache_dir.empty()) {
    if (const auto hit =
            ProbeCImportCache(req.cache_paths, req.key_input, options.target,
                              options.module, roots)) {
      ReportSkips(hit->manifest.skipped);
      std::cout << "bind-c: " << req.cache_paths.cx_path.filename().string()
                << " is up to date\n";
      return 0;
    }
    fs::create_directories(options.cache_dir, error);
    if (error) {
      return std::unexpected("cannot create --cache-dir " +
                             options.cache_dir.string());
    }
    out = CanonicalConfinedPath(req.cache_paths.cx_path);
    manifest_file = CanonicalConfinedPath(req.cache_paths.manifest_path);
    request_key_override = req.cache_paths.request_key;
  } else {
    out = fs::absolute(options.out, error);
    if (error || CanonicalOrEmpty(out) == header ||
        fs::is_directory(out, error)) {
      return std::unexpected(
          "--out must name a new or existing file other than the header");
    }
    manifest_file = ManifestPath(out);
    // R6a.9c cache: the manifest beside an existing output names every header
    // the last run opened; same bytes + same options + same libclang -> nothing
    // to do, libclang not loaded.
    if (fs::exists(out, error) && fs::exists(manifest_file, error)) {
      std::string why;
      if (const auto old = ReadManifest(manifest_file, why)) {
        if (UpToDate(*old, options, roots, out)) {
          ReportSkips(old->skipped);
          std::cout << "bind-c: " << out.filename().string()
                    << " is up to date\n";
          return 0;
        }
      } else {
        std::cerr << "warning: bind-c: ignoring "
                  << manifest_file.filename().string() << ": " << why << "\n";
      }
    }
  }

  std::string load_error;
  const LibClang* clang =
      options.force_clang_fallback ? nullptr : Libclang(load_error);
  if (!clang) {
    if (options.clang_fallback || options.force_clang_fallback) {
      fallback_detail::FallbackOptions fb;
      fb.header = header;
      fb.header_label = options.header.filename().string();
      fb.module = options.module;
      fb.target_profile = options.target;
      fb.bound_roots = bound;
      fb.all_roots = roots;
      for (const fs::path& dir : options.includes) {
        fb.include_dirs.push_back(CanonicalOrEmpty(dir));
      }
      for (const fs::path& dir : options.system_includes) {
        fb.system_includes.push_back(CanonicalOrEmpty(dir));
      }
      if (options.clang_builtins) {
        if (const auto builtins =
                ClangBuiltinInclude(true, options.clang_bin)) {
          fb.system_includes.push_back(CanonicalOrEmpty(*builtins));
        }
      }
      fb.sysroot = options.sysroot;
      fb.defines = options.defines;
      fb.strip_prefix = options.strip_prefix;
      fb.dylib_table = options.dylib_table;
      fb.string_macros = options.string_macros;
      fb.timeout_seconds = options.timeout_seconds;
      fb.explicit_clang_bin = options.clang_bin;
      fb.request_key_override = request_key_override;
      fb.options_digest = opt_dig;
      fb.cache_mode = !options.cache_dir.empty();
      fb.explicit_confine = !options.confine.empty();
      fb.use_clang_builtins = options.clang_builtins;

      fallback_detail::FallbackTranslator translator(fb, *target);
      auto fb_res = translator.Run();
      if (!fb_res) {
        return std::unexpected(std::move(fb_res.error()));
      }
      std::ofstream cx_out(out, std::ios::binary | std::ios::trunc);
      cx_out << fb_res->cx_text;
      cx_out.close();
      if (!cx_out) {
        return std::unexpected("cannot write " + out.string());
      }
      std::ofstream man_out(manifest_file, std::ios::binary | std::ios::trunc);
      man_out << fb_res->manifest_text;
      man_out.close();
      if (!man_out) {
        return std::unexpected("cannot write " + manifest_file.string());
      }
      ReportSkips(fb_res->skips);
      return 0;
    }
    return std::unexpected(load_error);
  }
  std::vector<const char*> argv;
  argv.reserve(arguments.size());
  for (const std::string& argument : arguments) {
    argv.push_back(argument.c_str());
  }
  const std::string header_text = header.string();
  std::optional<Watchdog> watchdog(std::in_place, options.timeout_seconds);
  CXIndex index = clang->clang_createIndex(0, 0);
  CXTranslationUnit unit = nullptr;
  const int code = clang->clang_parseTranslationUnit2(
      index, header_text.c_str(), argv.data(), static_cast<int>(argv.size()),
      nullptr, 0,
      kCxTranslationUnitSkipFunctionBodies |
          kCxTranslationUnitDetailedPreprocessingRecord |
          kCxTranslationUnitIncludeAttributedTypes,
      &unit);
  struct Cleanup {
    const LibClang* clang;
    CXIndex index;
    CXTranslationUnit unit;
    ~Cleanup() {
      if (unit) {
        clang->clang_disposeTranslationUnit(unit);
      }
      clang->clang_disposeIndex(index);
    }
  } cleanup{clang, index, unit};
  if (code != 0 || !unit) {
    return std::unexpected("libclang could not parse " + header_text);
  }

  // D985: every file the header opened must lie under a declared root.
  struct Inclusions {
    const LibClang* clang;
    const std::vector<fs::path>* roots;
    std::vector<std::string> outside;
    std::set<std::pair<size_t, std::string>>
        inside;  // (root index, relative path)
  } inclusions{clang, &roots, {}, {}};
  clang->clang_getInclusions(
      unit,
      [](CXFile file, CXSourceLocation*, unsigned, CXClientData data) {
        auto& state = *static_cast<Inclusions*>(data);
        const std::string name =
            Text(*state.clang, state.clang->clang_getFileName(file));
        const fs::path path = CanonicalOrEmpty(name);
        for (size_t i = 0; i < state.roots->size(); ++i) {
          const fs::path& root = (*state.roots)[i];
          if (!path.empty() && Under(path, root)) {
            state.inside.emplace(
                i, path.lexically_relative(root).generic_string());
            return;
          }
        }
        state.outside.push_back(name);
      },
      &inclusions);
  if (!inclusions.outside.empty()) {
    std::string message =
        "header opens a file outside the declared include roots: ";
    message += inclusions.outside.front();
    return std::unexpected(std::move(message));
  }

  std::vector<std::string> errors;
  const unsigned diagnostics = clang->clang_getNumDiagnostics(unit);
  for (unsigned i = 0; i < diagnostics; ++i) {
    CXDiagnostic diagnostic = clang->clang_getDiagnostic(unit, i);
    if (clang->clang_getDiagnosticSeverity(diagnostic) >= kCxDiagnosticError) {
      errors.push_back(
          Text(*clang, clang->clang_formatDiagnostic(diagnostic, 0x3)));
    }
    clang->clang_disposeDiagnostic(diagnostic);
  }
  if (!errors.empty()) {
    for (const std::string& line : errors) {
      std::cerr << line << "\n";
    }
    return std::unexpected("the header has C errors; nothing written");
  }

  std::map<std::string, std::vector<std::string>> implement;
  for (const std::string& spec : options.com_implement) {
    const size_t colon = spec.find(':');
    std::vector<std::string>& bases = implement[spec.substr(0, colon)];
    for (size_t at = colon; at != std::string::npos && at < spec.size();) {
      const size_t comma = std::min(spec.find(',', at + 1), spec.size());
      bases.push_back(spec.substr(at + 1, comma - at - 1));
      at = comma;
    }
  }
  Generator generator(*clang, *target, bound, overlay, options.com,
                      std::move(implement), options.strip_prefix,
                      options.dylib_table);
  if (options.com) {
    for (const auto& [root, relative] : inclusions.inside) {
      const BoundedRead bytes =
          ReadBounded(roots[root] / relative, kHeaderMaxBytes);
      if (bytes.m_Status == BoundedRead::Status::Ok) {
        generator.ScanMidlText(bytes.m_Text);
      }
    }
  }
  generator.Collect(unit);
  if (!generator.Error().empty()) {
    return std::unexpected(generator.Error());
  }
  EvaluateMacros(*clang, index, header, arguments, generator,
                 options.string_macros);
  if (!generator.Conflicts().empty()) {
    for (const std::string& line : generator.Conflicts()) {
      std::cerr << line << "\n";
    }
    return std::unexpected(
        "the overlay contradicts the header's annotations; nothing written");
  }
  if (!generator.Collisions().empty()) {
    for (const std::string& line : generator.Collisions()) {
      std::cerr << line << "\n";
    }
    return std::unexpected("Agni name collisions; nothing written");
  }
  const std::string output =
      generator.Render(options.module, options.header.filename().string());
  watchdog.reset();
  // The include closure with digests (cache inputs); a path the manifest cannot
  // carry safely (non-ASCII, `:`) only disables caching for this output.
  std::vector<ManifestInput> inputs;
  bool cacheable = true;
  for (const auto& [root, relative] : inclusions.inside) {
    const BoundedRead bytes =
        ReadBounded(roots[root] / relative, kHeaderMaxBytes);
    if (bytes.m_Status != BoundedRead::Status::Ok || !SafeRelativePath(relative)) {
      cacheable = false;
      continue;
    }
    inputs.push_back({root, relative, TextDigest(bytes.m_Text)});
  }
  std::ofstream file(out, std::ios::binary | std::ios::trunc);
  file << output;
  file.close();
  if (!file) {
    return std::unexpected("cannot write " + out.string());
  }
  std::ostringstream manifest;
  manifest << "# Generated by " << k_ToolName << " bind-c. Do not edit.\n"
           << "schema_version = " << kManifestSchemaVersion << "\n"
           << "generator = " << kGeneratorVersion << "\n"
           << "target = " << TomlQuote(options.target) << "\n"
           << "triple = " << TomlQuote(target->llvm_triple) << "\n"
           << "module = " << TomlQuote(options.module) << "\n"
           << "clang = "
           << TomlQuote(Text(*clang, clang->clang_getClangVersion())) << "\n"
           << "key = "
           << TomlQuote(!cacheable ? std::string(64, '0')
                                   : (!request_key_override.empty()
                                          ? request_key_override
                                          : CacheKey(options, roots, inputs)))
           << "\n"
           << "options = " << TomlQuote(OptionsDigest(options)) << "\n"
           << "output = " << TomlQuote(TextDigest(output)) << "\n";
  for (const ManifestInput& input : inputs) {
    manifest << "\n[[input]]\nroot = " << input.root
             << "\npath = " << TomlQuote(input.path)
             << "\ndigest = " << TomlQuote(input.digest) << "\n";
  }
  for (const std::string& item : generator.ManifestItems()) {
    manifest << item;
  }
  for (const ManifestSkip& skip : generator.Skips()) {
    manifest << "\n[[skipped]]\nkind = " << TomlQuote(skip.kind)
             << "\nname = " << TomlQuote(skip.name)
             << "\nreason = " << TomlQuote(skip.reason) << "\n";
  }
  std::ofstream manifest_out(manifest_file, std::ios::binary | std::ios::trunc);
  manifest_out << manifest.str();
  manifest_out.close();
  if (!manifest_out) {
    return std::unexpected("cannot write " + manifest_file.string());
  }
  ReportSkips(generator.Skips());
  return 0;
}
}  // namespace

std::optional<std::string> OptionsDigest(
    const std::vector<std::string>& arguments, std::string& error) {
  std::vector<char*> argv;
  std::vector<std::string> copy = arguments;
  argv.reserve(copy.size());
  for (std::string& argument : copy) {
    argv.push_back(argument.data());
  }
  auto options = ParseOptions(static_cast<int>(argv.size()), argv.data());
  if (!options) {
    error = std::move(options.error());
    return std::nullopt;
  }
  if (options->overlay) {
    const BoundedRead bytes = ReadBounded(*options->overlay, kOverlayMaxBytes);
    if (bytes.m_Status != BoundedRead::Status::Ok) {
      error = "--overlay is unreadable or too large";
      return std::nullopt;
    }
    options->overlay_digest = TextDigest(bytes.m_Text);
  }
  return OptionsDigest(*options);
}

std::optional<CImportResolvedRequest> ResolveCImportRequest(
    const std::vector<std::string>& arguments, std::string& error) {
  std::vector<char*> argv;
  std::vector<std::string> copy = arguments;
  argv.reserve(copy.size());
  for (std::string& argument : copy) {
    argv.push_back(argument.data());
  }
  auto options = ParseOptions(static_cast<int>(argv.size()), argv.data());
  if (!options) {
    error = std::move(options.error());
    return std::nullopt;
  }
  if (options->overlay) {
    const BoundedRead bytes = ReadBounded(*options->overlay, kOverlayMaxBytes);
    if (bytes.m_Status != BoundedRead::Status::Ok) {
      error = "--overlay is unreadable or too large";
      return std::nullopt;
    }
    options->overlay_digest = TextDigest(bytes.m_Text);
  }
  auto req = PrepareRequest(*options);
  if (!req) {
    error = std::move(req.error());
    return std::nullopt;
  }
  if (options->cache_dir.empty()) {
    error = "--cache-dir is required for resolve_c_import_request";
    return std::nullopt;
  }
  return CImportResolvedRequest{
      std::move(req->cache_paths),
      std::move(req->key_input),
      std::move(req->roots),
      options->target,
      options->module,
  };
}

int RunBindC(int argc, char** argv) {
  if (argc == 2 && (std::string_view(argv[1]) == "--help" ||
                    std::string_view(argv[1]) == "-h")) {
    Usage(std::cout);
    return 0;
  }
  auto options = ParseOptions(argc, argv);
  if (!options) {
    std::cerr << "error: bind-c: " << options.error() << "\n";
    Usage(std::cerr);
    return 2;
  }
  std::optional<Overlay> overlay;
  if (options->overlay) {
    std::string error;
    overlay = ReadOverlay(*options->overlay, error);
    if (!overlay) {
      std::cerr << "error: bind-c: --overlay: " << error << "\n";
      return 1;
    }
    options->overlay_digest =
        TextDigest(ReadBounded(*options->overlay, kOverlayMaxBytes).m_Text);
  }
  auto result = Generate(std::move(*options), overlay ? &*overlay : nullptr);
  if (!result) {
    std::cerr << "error: bind-c: " << result.error() << "\n";
    return 1;
  }
  return *result;
}
}  // namespace Agni::bind_c
