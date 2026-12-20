#include "ffi/bind_c/manifest.h"
#ifdef _WIN32
#include <stdlib.h>
#endif

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/hash.h"
#include "ffi/bind_c/c_import_cache.h"
#include "ffi/c_interop_config.h"
#include "platform/environment.h"
#include "platform/files.h"
#include "platform/subprocess.h"
#include "support/tool_name.h"
#ifndef TOML_EXCEPTIONS
#define TOML_EXCEPTIONS 0
#endif
// Keep bind-c's TOML_EXCEPTIONS=0 instantiation in its own namespace so
// toml++'s utf8_reader_interface vtable (outside impl_ex/impl_noex) cannot
// COMDAT-collide with TOML_EXCEPTIONS=1 translation units.
#define toml crux_bind_c_toml
#include "toml_include.hpp"
#undef toml
namespace toml = crux_bind_c_toml;

namespace crux::bind_c {
namespace fs = std::filesystem;
namespace {
bool Printable(std::string_view text) {
  for (char c : text) {
    if (static_cast<unsigned char>(c) < 0x20 ||
        static_cast<unsigned char>(c) > 0x7e) {
      return false;
    }
  }
  return true;
}

// A bounded, non-empty, printable string field (no terminal escapes reach a
// replayed report).
std::optional<std::string> StringField(const toml::table& table,
                                       std::string_view key, std::string& error,
                                       std::string_view where) {
  auto value = table[key].value_exact<std::string>();
  if (!value || value->empty() || value->size() > kManifestMaxString ||
      !Printable(*value)) {
    error = std::string(where);
    error += ": ";
    error += key;
    error += " must be a non-empty printable string of at most 4096 bytes";
    return std::nullopt;
  }
  return value;
}

const toml::array* TableArray(const toml::table& doc, std::string_view key,
                              bool required, std::string& error) {
  const toml::node* node = doc.get(key);
  if (!node) {
    if (required) {
      error = "missing [[";
      error += key;
      error += "]]";
    }
    return nullptr;
  }
  const toml::array* array = node->as_array();
  if (!array || !array->is_array_of_tables()) {
    error = std::string(key);
    error += " must be an array of tables";
    return nullptr;
  }
  if (array->size() > kManifestMaxEntries) {
    error = "too many [[";
    error += key;
    error += "]] entries";
    return nullptr;
  }
  return array;
}
}  // namespace

fs::path ManifestPath(const fs::path& out) {
  fs::path result = out;
  result.replace_extension(".bind-c.toml");
  return result;
}

std::string TomlQuote(std::string_view text) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string result = "\"";
  for (char c : text) {
    const auto byte = static_cast<unsigned char>(c);
    if (c == '"' || c == '\\') {
      result += '\\';
      result += c;
    } else if (byte < 0x20 || byte == 0x7f) {
      result += "\\u00";
      result += kDigits[byte >> 4];
      result += kDigits[byte & 0xf];
    } else {
      result += c;
    }
  }
  result += '"';
  return result;
}

std::string TextDigest(std::string_view bytes) {
  if (bytes.find("\r\n") == std::string_view::npos) {
    return HashHex(bytes);
  }
  std::string folded;
  folded.reserve(bytes.size());
  for (size_t i = 0; i < bytes.size(); ++i) {
    if (bytes[i] == '\r' && i + 1 < bytes.size() && bytes[i + 1] == '\n') {
      continue;
    }
    folded += bytes[i];
  }
  return HashHex(folded);
}

bool HexDigest(std::string_view text) {
  if (text.size() != 64) {
    return false;
  }
  for (char c : text) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      return false;
    }
  }
  return true;
}

bool SafeRelativePath(std::string_view path) {
  if (path.empty() || path.size() > kManifestMaxString || !Printable(path) ||
      path.front() == '/' || path.find('\\') != std::string_view::npos ||
      path.find(':') != std::string_view::npos) {
    return false;
  }
  size_t start = 0;
  while (true) {
    const size_t end = path.find('/', start);
    const std::string_view part = path.substr(
        start,
        end == std::string_view::npos ? std::string_view::npos : end - start);
    if (part.empty() || part == "." || part == "..") {
      return false;
    }
    if (end == std::string_view::npos) {
      return true;
    }
    start = end + 1;
  }
}

std::optional<Manifest> ParseManifest(std::string_view text,
                                      std::string& error) {
  if (text.size() > kManifestMaxBytes) {
    error = "manifest exceeds 16 MiB";
    return std::nullopt;
  }
  toml::parse_result parsed = toml::parse(text);
  if (!parsed) {
    error = "invalid TOML at line ";
    error += std::to_string(parsed.error().source().begin.line);
    return std::nullopt;
  }
  toml::table doc = std::move(parsed).table();
  const auto version = doc["schema_version"].value_exact<int64_t>();
  if (!version) {
    error = "schema_version missing or not an integer";
    return std::nullopt;
  }
  if (*version != kManifestSchemaVersion) {
    error = "unsupported schema_version ";
    error += std::to_string(*version);
    error += " (this ";
    error += tool_name;
    error += " reads 1)";
    return std::nullopt;
  }
  Manifest manifest;
  // Informational for the reader, but a cache check refuses a manifest from
  // another generator (absent = 0, never current): the same input may now
  // generate different text.
  if (doc.contains("generator")) {
    const auto generator = doc["generator"].value_exact<int64_t>();
    if (!generator) {
      error = "generator is not an integer";
      return std::nullopt;
    }
    manifest.generator = *generator;
  }
  for (auto [key, slot] :
       {std::pair{"target", &manifest.target},
        std::pair{"module", &manifest.module}, std::pair{"key", &manifest.key},
        std::pair{"output", &manifest.output}}) {
    auto value = StringField(doc, key, error, "manifest");
    if (!value) {
      return std::nullopt;
    }
    *slot = std::move(*value);
  }
  if (!HexDigest(manifest.key) || !HexDigest(manifest.output)) {
    error = "key and output must be 64 lower-case hex digits";
    return std::nullopt;
  }
  if (doc.contains("options")) {
    auto options = StringField(doc, "options", error, "manifest");
    if (!options) {
      return std::nullopt;
    }
    if (!HexDigest(*options)) {
      error = "options must be 64 lower-case hex digits";
      return std::nullopt;
    }
    manifest.options = std::move(*options);
  }
  const toml::array* inputs = TableArray(doc, "input", true, error);
  if (!inputs) {
    return std::nullopt;
  }
  for (const toml::node& node : *inputs) {
    const toml::table& table = *node.as_table();
    const auto root = table["root"].value_exact<int64_t>();
    if (!root || *root < 0 || *root > kManifestMaxRoot) {
      error = "input: root must be an integer in 0..65535";
      return std::nullopt;
    }
    auto path = StringField(table, "path", error, "input");
    auto digest =
        path ? StringField(table, "digest", error, "input") : std::nullopt;
    if (!path || !digest) {
      return std::nullopt;
    }
    if (!SafeRelativePath(*path)) {
      error =
          "input: path must be relative inside its root (no .., no absolute "
          "path)";
      return std::nullopt;
    }
    if (!HexDigest(*digest)) {
      error = "input: digest must be 64 lower-case hex digits";
      return std::nullopt;
    }
    manifest.inputs.push_back(
        {static_cast<size_t>(*root), std::move(*path), std::move(*digest)});
  }
  const toml::array* skipped = TableArray(doc, "skipped", false, error);
  if (!error.empty()) {
    return std::nullopt;
  }
  if (skipped) {
    for (const toml::node& node : *skipped) {
      const toml::table& table = *node.as_table();
      ManifestSkip skip;
      for (auto [key, slot] :
           {std::pair{"kind", &skip.kind}, std::pair{"name", &skip.name},
            std::pair{"reason", &skip.reason}}) {
        auto value = StringField(table, key, error, "skipped");
        if (!value) {
          return std::nullopt;
        }
        *slot = std::move(*value);
      }
      manifest.skipped.push_back(std::move(skip));
    }
  }
  return manifest;
}

std::optional<Manifest> ReadManifest(const fs::path& path, std::string& error) {
  const BoundedRead input = ReadBounded(path, kManifestMaxBytes);
  if (input.status == BoundedRead::kTooLarge) {
    error = "manifest exceeds 16 MiB";
    return std::nullopt;
  }
  if (input.status != BoundedRead::kOk) {
    error = "cannot read manifest";
    return std::nullopt;
  }
  return ParseManifest(input.text, error);
}

namespace {
std::optional<std::string> LookupEnvVar(const char* name) {
#ifdef _WIN32
  char* raw = nullptr;
  size_t len = 0;
  if (_dupenv_s(&raw, &len, name) != 0 || !raw) {
    return std::nullopt;
  }
  std::string val(raw);
  std::free(raw);
  return val;
#else
  const char* raw = std::getenv(name);
  return raw ? std::optional<std::string>(raw) : std::nullopt;
#endif
}

bool ValidCMacroEntry(std::string_view entry) {
  if (entry.empty() || entry.size() > 1024 || !Printable(entry)) {
    return false;
  }
  const size_t eq = entry.find('=');
  const std::string_view macro = entry.substr(0, eq);
  if (macro.empty() || (macro[0] >= '0' && macro[0] <= '9')) {
    return false;
  }
  for (char c : macro) {
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '_')) {
      return false;
    }
  }
  return true;
}

bool HasParentSegment(std::string_view raw) {
  size_t start = 0;
  while (start <= raw.size()) {
    const size_t slash = raw.find_first_of("/\\", start);
    const std::string_view seg = slash == std::string_view::npos
                                     ? raw.substr(start)
                                     : raw.substr(start, slash - start);
    if (seg == "..") {
      return true;
    }
    if (slash == std::string_view::npos) {
      break;
    }
    start = slash + 1;
  }
  return false;
}

bool ValidPkgConfigDir(std::string_view dir) {
  return !dir.empty() && dir.size() <= kManifestMaxString && Printable(dir) &&
         dir.front() != '-' && dir.front() != '@' && !HasParentSegment(dir);
}

bool TokenizeFlags(std::string_view text, std::vector<std::string>& out,
                   std::string& error) {
  std::string cur;
  bool in_token = false;
  bool in_single = false;
  bool in_double = false;
  for (size_t i = 0; i < text.size(); ++i) {
    const char ch = text[i];
    if (in_single) {
      if (ch == '\'') {
        in_single = false;
      } else {
        cur.push_back(ch);
      }
      continue;
    }
    if (in_double) {
      if (ch == '"') {
        in_double = false;
      } else if (ch == '\\' && i + 1 < text.size() &&
                 (text[i + 1] == '"'
#ifndef _WIN32
                  || text[i + 1] == '\\'
#endif
                  )) {
        cur.push_back(text[++i]);
      } else {
        cur.push_back(ch);
      }
      continue;
    }
    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
      if (in_token) {
        out.push_back(std::move(cur));
        cur.clear();
        in_token = false;
      }
      continue;
    }
    in_token = true;
    if (ch == '\'') {
      in_single = true;
    } else if (ch == '"') {
      in_double = true;
#ifndef _WIN32
    } else if (ch == '\\' && i + 1 < text.size()) {
      cur.push_back(text[++i]);
#endif
    } else {
      cur.push_back(ch);
    }
  }
  if (in_single || in_double) {
    error = "pkg-config output contains an unterminated quoted argument";
    return false;
  }
  if (in_token) {
    out.push_back(std::move(cur));
  }
  return true;
}
}  // namespace

std::optional<ValidatedHeaderSpec> ValidateHeaderSpec(std::string_view raw_spec,
                                                      std::string& error) {
  if (raw_spec.empty() || raw_spec.size() > kManifestMaxString ||
      !Printable(raw_spec)) {
    error = "header specifier must be a non-empty printable ASCII path";
    return std::nullopt;
  }
  ValidatedHeaderSpec result;
  std::string_view inner = raw_spec;
  const bool starts_angle = raw_spec.front() == '<';
  const bool ends_angle = raw_spec.back() == '>';
  if (starts_angle || ends_angle) {
    if (!starts_angle || !ends_angle || raw_spec.size() < 3) {
      error = "malformed angled system header specifier";
      return std::nullopt;
    }
    inner = raw_spec.substr(1, raw_spec.size() - 2);
    result.is_angled_system = true;
  }
  if (inner.find('<') != std::string_view::npos ||
      inner.find('>') != std::string_view::npos) {
    error = "header specifier contains invalid '<' or '>' character";
    return std::nullopt;
  }
  if (!SafeRelativePath(inner)) {
    error =
        "header specifier must be a relative '/'-separated path (no '..', "
        "leading '/', "
        "'\\', drive letter, or UNC prefix)";
    return std::nullopt;
  }
  result.inner_path = std::string(inner);
  return result;
}

fs::path CanonicalConfinedPath(const fs::path& path) {
  std::error_code ec;
  const fs::path abs_path = fs::absolute(path, ec);
  if (ec) {
    return {};
  }
  const fs::path canon = fs::weakly_canonical(abs_path, ec);
  return ec ? fs::path{} : canon;
}

bool PathWithinRoot(const fs::path& candidate, const fs::path& root) {
  if (candidate.empty() || root.empty()) {
    return false;
  }
  if (candidate == root) {
    return true;
  }
  const fs::path rel = candidate.lexically_relative(root);
  return !rel.empty() && *rel.begin() != ".." && !rel.is_absolute();
}

bool PathWithinAnyRoot(const fs::path& candidate,
                       const std::vector<fs::path>& allowed_roots) {
  for (const fs::path& root : allowed_roots) {
    if (PathWithinRoot(candidate, root)) {
      return true;
    }
  }
  return false;
}

std::optional<fs::path> ResolveInteropPath(const fs::path& package_root,
                                           std::string_view entry,
                                           bool is_root_package,
                                           std::string& error,
                                           fs::path* out_env_root) {
  if (entry.empty() || entry.size() > kManifestMaxString || !Printable(entry)) {
    error = "interop path must be a non-empty printable ASCII string";
    return std::nullopt;
  }
  if (entry.starts_with("${")) {
    if (!is_root_package) {
      error = "PKG0001: ${ENV} path roots are restricted to the root package";
      return std::nullopt;
    }
    const size_t close = entry.find('}');
    if (close == std::string_view::npos || close == 2) {
      error = "PKG0001: malformed ${ENV} path syntax";
      return std::nullopt;
    }
    const std::string env_name(entry.substr(2, close - 2));
    for (size_t i = 0; i < env_name.size(); ++i) {
      const char c = env_name[i];
      const bool alpha =
          (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
      const bool digit = c >= '0' && c <= '9';
      if (!alpha && (i == 0 || !digit)) {
        error = "PKG0001: invalid environment variable name in ${ENV}";
        return std::nullopt;
      }
    }
    const std::optional<std::string> raw_env = LookupEnvVar(env_name.c_str());
    if (!raw_env || raw_env->empty()) {
      error =
          "PKG0001: environment variable '" + env_name + "' is unset or empty";
      return std::nullopt;
    }
    const fs::path env_path(*raw_env);
    if (!env_path.is_absolute()) {
      error = "PKG0001: environment variable '" + env_name +
              "' must hold an absolute path";
      return std::nullopt;
    }
    const fs::path env_canon = CanonicalConfinedPath(env_path);
    if (env_canon.empty()) {
      error = "PKG0001: failed to canonicalize environment variable '" +
              env_name + "'";
      return std::nullopt;
    }
    const std::string_view rest = entry.substr(close + 1);
    fs::path target = env_canon;
    if (!rest.empty()) {
      if (rest.front() != '/') {
        error = "PKG0001: ${ENV} sub-path must use '/' separator";
        return std::nullopt;
      }
      const std::string_view sub = rest.substr(1);
      if (!sub.empty()) {
        if (!SafeRelativePath(sub)) {
          error =
              "PKG0001: ${ENV} sub-path contains forbidden segment or "
              "character";
          return std::nullopt;
        }
        target = CanonicalConfinedPath(env_canon / fs::path(sub));
        if (!PathWithinRoot(target, env_canon)) {
          error = "PKG0001: ${ENV} sub-path escapes environment root";
          return std::nullopt;
        }
      }
    }
    if (out_env_root) {
      *out_env_root = env_canon;
    }
    return target;
  }

  if (!SafeRelativePath(entry)) {
    error =
        "PKG0001: interop path must stay package-relative (no '..', leading "
        "'/', '\\', "
        "or drive colon)";
    return std::nullopt;
  }
  const fs::path root_canon = CanonicalConfinedPath(package_root);
  fs::path resolved = CanonicalConfinedPath(root_canon / fs::path(entry));
  if (!PathWithinRoot(resolved, root_canon)) {
    error = "PKG0001: interop path escapes package root";
    return std::nullopt;
  }
  return resolved;
}

bool ValidLinkLibName(std::string_view name) {
  if (name.empty() || name.size() > 256 || !Printable(name)) {
    return false;
  }
  if (name.front() == '-' || name.front() == ':') {
    return false;
  }
  for (char c : name) {
    if (c == ' ' || c == '\t' || c == '/' || c == '\\' || c == '@') {
      return false;
    }
  }
  return true;
}

std::optional<ResolvedPkgConfig> ParsePkgConfigFlags(
    std::string_view stdout_text, std::string& error) {
  std::vector<std::string> tokens;
  if (!TokenizeFlags(stdout_text, tokens, error)) {
    return std::nullopt;
  }
  ResolvedPkgConfig cfg;
  for (size_t i = 0; i < tokens.size(); ++i) {
    const std::string& tok = tokens[i];
    auto need_next =
        [&](std::string_view flag_name) -> std::optional<std::string> {
      if (i + 1 >= tokens.size() || tokens[i + 1].empty()) {
        error = "PKG0001: pkg-config flag '" + std::string(flag_name) +
                "' missing value";
        return std::nullopt;
      }
      return tokens[++i];
    };

    if (tok == "-I" || tok.starts_with("-I")) {
      std::optional<std::string> val =
          tok.size() == 2 ? need_next("-I")
                          : std::optional<std::string>(tok.substr(2));
      if (!val || !ValidPkgConfigDir(*val)) {
        if (error.empty()) {
          error =
              "PKG0001: pkg-config -I directory invalid or disallowed prefix";
        }
        return std::nullopt;
      }
      cfg.include_dirs.push_back(std::move(*val));
    } else if (tok == "-isystem" || tok.starts_with("-isystem")) {
      std::optional<std::string> val =
          tok.size() == 8 ? need_next("-isystem")
                          : std::optional<std::string>(tok.substr(8));
      if (!val || !ValidPkgConfigDir(*val)) {
        if (error.empty()) {
          error =
              "PKG0001: pkg-config -isystem directory invalid or disallowed "
              "prefix";
        }
        return std::nullopt;
      }
      cfg.system_includes.push_back(std::move(*val));
    } else if (tok == "-D" || tok.starts_with("-D")) {
      std::optional<std::string> val =
          tok.size() == 2 ? need_next("-D")
                          : std::optional<std::string>(tok.substr(2));
      if (!val || !ValidCMacroEntry(*val)) {
        if (error.empty()) {
          error = "PKG0001: pkg-config -D macro is invalid";
        }
        return std::nullopt;
      }
      cfg.defines.push_back(std::move(*val));
    } else if (tok == "-L" || tok.starts_with("-L")) {
      std::optional<std::string> val =
          tok.size() == 2 ? need_next("-L")
                          : std::optional<std::string>(tok.substr(2));
      if (!val || !ValidPkgConfigDir(*val)) {
        if (error.empty()) {
          error =
              "PKG0001: pkg-config -L directory invalid or disallowed prefix";
        }
        return std::nullopt;
      }
      cfg.library_dirs.push_back(std::move(*val));
    } else if (tok == "-l" || tok.starts_with("-l")) {
      std::optional<std::string> val =
          tok.size() == 2 ? need_next("-l")
                          : std::optional<std::string>(tok.substr(2));
      if (!val || !ValidLinkLibName(*val)) {
        if (error.empty()) {
          error =
              "PKG0001: pkg-config -l library rejected (disallowed "
              "prefix/chars)";
        }
        return std::nullopt;
      }
      cfg.libs.push_back(std::move(*val));
    } else {
      error = "PKG0001: pkg-config emitted disallowed flag '" + tok + "'";
      return std::nullopt;
    }
  }
  return cfg;
}

std::optional<ResolvedPkgConfig> ResolvePkgConfig(
    const std::vector<std::string>& specs, bool is_root_package,
    std::string_view pkg_config_bin, unsigned timeout_ms, std::string& error) {
  if (specs.empty()) {
    return ResolvedPkgConfig{};
  }
  if (!is_root_package) {
    error = "PKG0001: pkg_config is restricted to the root package";
    return std::nullopt;
  }
  std::vector<std::string> args;
  if (!pkg_config_bin.empty()) {
    args.emplace_back(pkg_config_bin);
  } else if (const auto env_bin = TryAgniEnv("PKG_CONFIG");
             env_bin && *env_bin && !(*env_bin)->empty()) {
    args.push_back(**env_bin);
  } else {
    args.emplace_back("pkg-config");
  }
  args.emplace_back("--cflags");
  args.emplace_back("--libs");
  args.emplace_back("--");
  for (const std::string& spec : specs) {
    if (spec.empty() || spec.size() > 256 || !Printable(spec) ||
        spec.front() == '-') {
      error = "PKG0001: invalid pkg_config spec '" + spec +
              "' (must be non-empty printable ASCII without leading '-')";
      return std::nullopt;
    }
    args.push_back(spec);
  }
  auto proc = TryCaptureProcess(args, size_t{1024} * 1024, false, timeout_ms);
  if (!proc) {
    error = "pkg-config invocation failed: " + proc.error();
    return std::nullopt;
  }
  if (proc->exit_code != 0) {
    error = "pkg-config failed (exit " + std::to_string(proc->exit_code) +
            "): " + proc->err;
    return std::nullopt;
  }
  return ParsePkgConfigFlags(proc->out, error);
}

std::string ComputeCImportRequestKey(const CImportRequestKeyInput& input) {
  Hasher hasher;
  const auto field = [&](std::string_view value) {
    hasher.Update(std::to_string(value.size()));
    hasher.Update(":");
    hasher.Update(value);
  };
  field("agni-cimport-req-1");
  field(std::to_string(kGeneratorVersion));
  field(input.target_triple);
  field(input.header_spec);
  field(input.caller_dir);
  field(input.options_digest);
  field(input.roots_digest);
  field(input.overlay_digest);
  field(input.toolchain_digest);
  return hasher.GetHexDigest();
}

CImportCachePaths BuildCImportCachePaths(const fs::path& cache_dir,
                                    std::string_view target_profile,
                                    const CImportRequestKeyInput& input) {
  const std::string req_hash = ComputeCImportRequestKey(input);
  std::string safe_target;
  safe_target.reserve(target_profile.size());
  for (char c : target_profile) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '-' || c == '_';
    safe_target.push_back(ok ? c : '_');
  }
  if (safe_target.empty()) {
    safe_target = "host";
  }
  const std::string stem = safe_target + "-" + req_hash;
  return {
      req_hash,
      cache_dir / (stem + ".agni"),
      cache_dir / (stem + ".manifest.toml"),
  };
}

std::optional<CImportCacheHit> ProbeCImportCache(
    const CImportCachePaths& paths, const CImportRequestKeyInput& input,
    std::string_view target_profile, std::string_view expected_module,
    const std::vector<fs::path>& roots) {
  std::error_code ec;
  if (!fs::is_regular_file(paths.cx_path, ec) ||
      !fs::is_regular_file(paths.manifest_path, ec)) {
    return std::nullopt;
  }
  std::string why;
  const auto manifest = ReadManifest(paths.manifest_path, why);
  if (!manifest) {
    return std::nullopt;
  }
  const std::string expected_key = ComputeCImportRequestKey(input);
  if (manifest->generator != kGeneratorVersion ||
      manifest->target != target_profile ||
      manifest->module != expected_module || manifest->key != expected_key ||
      manifest->options != input.options_digest) {
    return std::nullopt;
  }
  for (const ManifestInput& entry : manifest->inputs) {
    if (entry.root >= roots.size()) {
      return std::nullopt;
    }
    const fs::path& root = roots[entry.root];
    const fs::path file = root / fs::path(entry.path);
    if (!PathWithinRoot(CanonicalConfinedPath(file), root)) {
      return std::nullopt;
    }
    const BoundedRead header_bytes = ReadBounded(file, kHeaderMaxBytes);
    if (header_bytes.status != BoundedRead::kOk ||
        TextDigest(header_bytes.text) != entry.digest) {
      return std::nullopt;
    }
  }
  const BoundedRead cx_bytes = ReadBounded(paths.cx_path, kHeaderMaxBytes);
  if (cx_bytes.status != BoundedRead::kOk ||
      TextDigest(cx_bytes.text) != manifest->output) {
    return std::nullopt;
  }
  return CImportCacheHit{paths, *manifest, cx_bytes.text};
}
}  // namespace crux::bind_c
