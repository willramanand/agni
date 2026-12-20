#include "ffi/bind_c/Cache.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <system_error>

#include "base/Hash.hpp"
#include "ffi/bind_c/ClangFallback.hpp"
#include "ffi/bind_c/Libclang.hpp"
#include "ffi/CInteropConfig.hpp"
#include "native_tools.hpp"
#include "platform/Files.hpp"

namespace Agni::bind_c {
namespace {
std::optional<fs::path> ClangBuiltinIncludeFromBinary(
    const fs::path& bin_or_lib) {
  if (bin_or_lib.empty() || !bin_or_lib.is_absolute()) {
    return std::nullopt;
  }
  std::error_code error;
  std::vector<fs::path> found;
  for (const fs::path& base :
       {bin_or_lib.parent_path().parent_path() / "lib" / "clang",
        bin_or_lib.parent_path() / "clang"}) {
    if (!fs::is_directory(base, error)) {
      continue;
    }
    for (fs::directory_iterator it(base, error), end; !error && it != end;
         it.increment(error)) {
      if (fs::is_regular_file(it->path() / "include" / "stddef.h", error)) {
        found.push_back(it->path() / "include");
      }
    }
  }
  if (found.empty()) {
    return std::nullopt;
  }
  return *std::max_element(
      found.begin(), found.end(), [](const fs::path& a, const fs::path& b) {
        const auto version = [](const fs::path& p) {
          const std::string name = p.parent_path().filename().string();
          int number = 0;
          const auto parsed =
              std::from_chars(name.data(), name.data() + name.size(), number);
          return parsed.ec == std::errc() ? number : 0;
        };
        return version(a) < version(b);
      });
}

}  // namespace

// D795: `<dir>/../lib/clang/<v>/include` (Windows bin/libclang.dll) or
// `<dir>/clang/<v>/include` (lib/libclang.so) holding stddef.h; the highest
// version wins. Path arithmetic only.
std::optional<fs::path> ClangBuiltinInclude(
    bool allow_fallback_clang, std::string_view explicit_clang) {
  // Debian keeps Clang headers in the versioned LLVM prefix. Its libclang
  // symlink points outside that prefix into a multiarch library directory.
  // Only resource lookup uses the link name. Loading and hashing use its
  // target.
  const auto selected = native_tools::library(true, /*preserve_leaf=*/true);
  if (const auto from_prefix = ClangBuiltinIncludeFromBinary(selected)) {
    return from_prefix;
  }
  const auto resolved = LibclangPath();
  if (resolved != selected) {
    if (const auto from_lib = ClangBuiltinIncludeFromBinary(resolved)) {
      return from_lib;
    }
  }
  if (allow_fallback_clang) {
    const std::string clang_exe =
        fallback_detail::FindClangExecutable(explicit_clang);
    if (!clang_exe.empty()) {
      return ClangBuiltinIncludeFromBinary(
          CanonicalConfinedPath(fs::path(clang_exe)));
    }
  }
  return std::nullopt;
}

namespace {
// rf1-c nit: the libclang identity in the cache key = BLAKE3 of its bytes
// (streamed), so an upgrade to a same-size build is a miss; still no load.
// Unreadable -> "?" (the load then fails).
std::string HashLibclang(const fs::path& library) {
  std::ifstream file(library, std::ios::binary);
  if (!file) {
    return "?";
  }
  Hasher hasher;
  std::vector<char> chunk(size_t{1} << 20);
  while (file) {
    file.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    hasher.Update(chunk.data(), static_cast<size_t>(file.gcount()));
  }
  return file.bad() ? std::string("?") : hasher.GetHexDigest();
}

// Review fix (perf): the digest streams the whole library (84 MB for
// libclang.dll), and a no-op `agni build` over a c-import pays it on every run.
// Memoized per library path by (size, mtime) in a one-line file beside the
// per-user cache secret: "<size> <mtime> <digest>". A hint only (any read
// problem, mismatch or unwritable directory -> hash again); the stat is taken
// before the read so a change during the hash can only cause a later miss.
std::string StatStamp(const fs::path& library) {
  std::error_code error;
  const auto size = fs::file_size(library, error);
  if (error) {
    return {};
  }
  const auto time = fs::last_write_time(library, error);
  if (error) {
    return {};
  }
  return std::to_string(size) + " " +
         std::to_string(time.time_since_epoch().count());
}

std::optional<fs::path> ReadEnvPathNoThrow(const char* name) {
#ifdef _WIN32
  const std::wstring wide(name, name + std::strlen(name));
  wchar_t* value = nullptr;
  size_t size = 0;
  const auto status = _wdupenv_s(&value, &size, wide.c_str());
  std::unique_ptr<wchar_t, decltype(&std::free)> storage(value, &std::free);
  if (status || !value || !*value) {
    return std::nullopt;
  }
  return fs::path(value);
#else
  const char* value = std::getenv(name);
  if (!value || !*value) {
    return std::nullopt;
  }
  return fs::path(value);
#endif
}

fs::path LocateCacheSecretDir() {
  if (const auto file =
          ReadEnvPathNoThrow("AGNI_INTERNAL_CACHE_SECRET_FILE")) {
    if (!file->is_absolute() || !file->has_filename()) {
      return {};
    }
    return file->parent_path();
  }
#ifdef _WIN32
  const auto local = ReadEnvPathNoThrow("LOCALAPPDATA");
  if (!local || !local->is_absolute()) {
    return {};
  }
  return *local / "agni";
#else
  if (const auto xdg = ReadEnvPathNoThrow("XDG_CACHE_HOME");
      xdg && xdg->is_absolute()) {
    return *xdg / "agni";
  }
  const auto home = ReadEnvPathNoThrow("HOME");
  if (!home || !home->is_absolute()) {
    return {};
  }
  return *home / ".cache" / "agni";
#endif
}

fs::path LibclangMemoFile(const fs::path& library) {
  const fs::path dir = LocateCacheSecretDir();
  if (dir.empty()) {
    return {};  // no locatable cache directory: no memo
  }
  return dir / ("libclang-" + HashHex(library.generic_string()).substr(0, 16));
}

}  // namespace

std::string LibclangDigest() {
  static std::string
      memo_path;  // per process: the key is computed twice on a miss
  static std::string memo_digest;
  const fs::path library = LibclangPath();
  if (library.string() == memo_path) {
    return memo_digest;
  }
  const std::string stamp = StatStamp(library);
  const fs::path file = stamp.empty() ? fs::path() : LibclangMemoFile(library);
  std::string digest;
  if (!file.empty()) {
    std::ifstream memo(file, std::ios::binary);
    std::string line;
    // "<size> <mtime> <64 hex>": bounded read, never trusted beyond a matching
    // stamp.
    if (memo && std::getline(memo, line) &&
        line.size() == stamp.size() + 1 + 64 &&
        line.compare(0, stamp.size() + 1, stamp + " ") == 0 &&
        HexDigest(std::string_view(line).substr(stamp.size() + 1))) {
      digest = line.substr(stamp.size() + 1);
    }
  }
  if (digest.empty()) {
    digest = HashLibclang(library);
    if (!file.empty() && digest.size() == 64) {
      std::error_code error;
      fs::create_directories(file.parent_path(), error);
      const fs::path temporary = file.string() + ".tmp";
      {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        out << stamp << " " << digest << "\n";
      }
      fs::rename(temporary, file, error);
      if (error) {
        fs::remove(temporary, error);
      }
    }
  }
  memo_path = library.string();
  memo_digest = digest;
  return digest;
}

// R6a.9c cache key: generator version, target, module, header name, root count,
// defines, libclang content digest (a toolchain change is a miss without
// loading it) and every opened header's root index, relative path and digest.
// Length-prefixed fields, so no two option lists hash alike. RF1.k (Rhift
// F-019, D-C372): content only, no absolute root path or libclang path / mtime
// (libclang by content digest), so the same headers bound from another (temp)
// directory or machine give the same key.
std::string CacheKey(const Options& options, const std::vector<fs::path>& roots,
                     const std::vector<ManifestInput>& inputs) {
  Hasher hasher;
  const auto field = [&](std::string_view value) {
    hasher.Update(std::to_string(value.size()));
    hasher.Update(":");
    hasher.Update(value);
  };
  field("crux-bind-c");
  field(std::to_string(kGeneratorVersion));
  field(options.target);
  field(options.module);
  field(options.header.filename().generic_string());
  field(options.sysroot ? "sysroot" : "no-sysroot");
  field(std::to_string(options.system_includes.size()));
  field(std::to_string(roots.size()));
  field(std::to_string(options.defines.size()));
  for (const std::string& define : options.defines) {
    field(define);
  }
  field(options.overlay_digest);
  if (options.com) {
    field("com");  // absent otherwise: non-COM cache keys stay as before
    if (!options.com_implement.empty()) {
      field("com-implement");
      field(std::to_string(options.com_implement.size()));
      for (const std::string& name : options.com_implement) {
        field(name);
      }
    }
  }
  if (!options.strip_prefix.empty()) {
    field("strip-prefix");
    field(options.strip_prefix);
  }
  if (!options.dylib_table.empty()) {
    field(
        "dylib-table");  // absent otherwise: existing cache keys stay as before
    field(options.dylib_table);
  }
  field(LibclangDigest());
  field(std::to_string(inputs.size()));
  for (const ManifestInput& input : inputs) {
    field(std::to_string(input.root));
    field(input.path);
    field(input.digest);
  }
  return hasher.GetHexDigest();
}

// CI.1 (D-CI1-2): the options alone (no libclang, no header bytes), so a
// vendored table can be checked against its current `[c-import]` config without
// libclang. Paths are spelled relative to the first --confine directory holding
// them (the package root under `build`, then each env root), so the digest is
// the same on every checkout; a path outside all of them counts by its filename
// (header) or as `outside` (roots). Header bytes outside the package are not
// part of any check (SDK / system headers differ per machine).
// Written to the manifest as `options`; generator version excluded (a vendored
// output is frozen across Agni upgrades on purpose).
std::string OptionsDigest(const Options& options) {
  Hasher hasher;
  const auto field = [&](std::string_view value) {
    hasher.Update(std::to_string(value.size()));
    hasher.Update(":");
    hasher.Update(value);
  };
  // A path under a later --confine root (an env-rooted `${NAME}/sub` entry: the
  // canonical
  // ${NAME} value, D793) is spelled `confine<i>/sub`: the same on every
  // machine, and a `sub` edit in the toml changes the digest.
  const auto spell = [&](const fs::path& path, bool header) {
    const fs::path normal = path.lexically_normal();
    for (size_t i = 0; i < options.confine.size(); ++i) {
      const fs::path relative =
          normal.lexically_relative(options.confine[i].lexically_normal());
      if (!relative.empty() && *relative.begin() != "..") {
        return i == 0 ? relative.generic_string()
                      : "confine" + std::to_string(i) + "/" +
                            relative.generic_string();
      }
    }
    return header ? "outside/" + path.filename().generic_string()
                  : std::string("outside");
  };
  field("crux-bind-c-options");
  field(options.target);
  field(options.module);
  field(spell(options.header, true));
  field(std::to_string(options.includes.size()));
  for (const fs::path& include : options.includes) {
    field(spell(include, false));
  }
  field(std::to_string(options.system_includes.size()));
  for (const fs::path& include : options.system_includes) {
    field(spell(include, false));
  }
  field(options.sysroot ? "sysroot" : "no-sysroot");
  field(options.clang_builtins ? "clang-builtins" : "no-clang-builtins");
  field(std::to_string(options.defines.size()));
  for (const std::string& define : options.defines) {
    field(define);
  }
  field(options.overlay_digest);
  field(options.com ? "com" : "no-com");
  field(std::to_string(options.com_implement.size()));
  for (const std::string& name : options.com_implement) {
    field(name);
  }
  field(options.strip_prefix);
  if (!options.dylib_table.empty()) {
    field("dylib-table");  // absent otherwise: vendored digests stay as before
    field(options.dylib_table);
  }
  if (options.string_macros) {
    field("string-macros");
  }
  for (const std::string& spec : options.pkg_configs) {
    field("pkg-config");
    field(spec);
  }
  return hasher.GetHexDigest();
}

// Whether `old` (an untrusted manifest) still describes `out`: every input
// re-read from the current roots (confined to its root), the key recomputed,
// the output bytes unchanged.
bool UpToDate(const Manifest& old, const Options& options,
              const std::vector<fs::path>& roots, const fs::path& out) {
  if (old.generator != kGeneratorVersion || old.target != options.target ||
      old.module != options.module || old.options != OptionsDigest(options)) {
    return false;  // an older manifest without `options` regenerates once
  }
  std::vector<ManifestInput> current;
  current.reserve(old.inputs.size());
  for (const ManifestInput& input : old.inputs) {
    if (input.root >= roots.size()) {
      return false;
    }
    const fs::path file = roots[input.root] / fs::path(input.path);
    // A link inside the root pointing out of it is not followed into the key.
    if (!Under(CanonicalOrEmpty(file), roots[input.root])) {
      return false;
    }
    const BoundedRead bytes = ReadBounded(file, kHeaderMaxBytes);
    if (bytes.m_Status != BoundedRead::Status::Ok) {
      return false;
    }
    current.push_back({input.root, input.path, TextDigest(bytes.m_Text)});
  }
  if (CacheKey(options, roots, current) != old.key) {
    return false;
  }
  const BoundedRead output = ReadBounded(out, kHeaderMaxBytes);
  return output.m_Status == BoundedRead::Status::Ok &&
         TextDigest(output.m_Text) == old.output;
}

// The skip report: every declaration not bound, with its reason (E0606 for
// macros).
void ReportSkips(const std::vector<ManifestSkip>& skips) {
  for (const ManifestSkip& skip : skips) {
    std::cerr << "warning: bind-c: not bound: " << skip.kind << " " << skip.name
              << ": " << skip.reason << "\n";
  }
}

}  // namespace Agni::bind_c
