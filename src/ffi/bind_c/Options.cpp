#include "ffi/bind_c/Options.hpp"

#include <algorithm>
#include <charconv>
#include <ostream>
#include <system_error>

#include "model/type.h"
#include "support/tool_name.h"
#include "syntax/identifier.h"

namespace crux::bind_c {

bool AsciiCIdentifier(std::string_view name) {
  if (name.empty()) {
    return false;
  }
  auto head = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
  };
  if (!head(name.front())) {
    return false;
  }
  for (char c : name) {
    if (!head(c) && !(c >= '0' && c <= '9')) {
      return false;
    }
  }
  return true;
}

// The names the checker reserves for built-in types (E0101 "duplicate or
// reserved declaration name"): scalars (`u8`, `c_int`, `bool`, ..) and the
// std-less generics.
bool ReservedTypeName(const std::string& name) {
  return Type{name}.bits() || name == "void" || name == "Result" ||
         name == "Slice" || name == "SliceMut";
}


// D985: a C name that is an Agni reserved word or built-in type name gets a
// trailing `_`
// (`type` -> `type_`, `u8` -> `u8_`).
std::string AgniName(const std::string& c_name) {
  return ReservedWord(c_name) || ReservedTypeName(c_name) ? c_name + "_"
                                                          : c_name;
}

bool ModulePathOk(std::string_view path) {
  size_t start = 0;
  while (true) {
    const size_t end = path.find("::", start);
    const std::string_view part = path.substr(
        start,
        end == std::string_view::npos ? std::string_view::npos : end - start);
    if (!ValidIdentifier(part)) {
      return false;
    }
    if (end == std::string_view::npos) {
      return true;
    }
    start = end + 2;
  }
}

fs::path CanonicalOrEmpty(const fs::path& path) {
  std::error_code error;
  fs::path result = fs::weakly_canonical(fs::absolute(path, error), error);
  return error ? fs::path() : result;
}

bool Under(const fs::path& file, const fs::path& root) {
  const fs::path relative = file.lexically_relative(root);
  return !relative.empty() && *relative.begin() != ".." &&
         !relative.is_absolute();
}

// Parses `bind-c` arguments: `--opt value` or `--opt=value`.
Options ParseOptions(int argc, char** argv) {
  Options options;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    std::string value;
    bool has_value = false;
    if (const size_t eq = arg.find('=');
        arg.starts_with("--") && eq != std::string::npos) {
      value = arg.substr(eq + 1);
      arg.resize(eq);
      has_value = true;
    }
    auto take = [&]() -> std::string {
      if (has_value) {
        return value;
      }
      if (i + 1 >= argc) {
        throw Failure("missing value after " + arg);
      }
      return argv[++i];
    };
    if (arg == "--header") {
      options.raw_header = take();
      options.header = options.raw_header;
    } else if (arg == "--module") {
      options.module = take();
    } else if (arg == "--target") {
      options.target = take();
    } else if (arg == "--include") {
      options.includes.emplace_back(take());
    } else if (arg == "--define") {
      options.defines.push_back(take());
    } else if (arg == "--sysroot") {
      options.sysroot = fs::path(take());
    } else if (arg == "--system-include") {
      options.system_includes.emplace_back(take());
    } else if (arg == "--confine") {
      if (options.confine.size() >= 256) {
        throw Failure("--confine is given at most 256 times");
      }
      options.confine.emplace_back(take());
    } else if (arg == "--overlay") {
      if (options.overlay) {
        throw Failure("--overlay is given at most once");
      }
      options.overlay = fs::path(take());
    } else if (arg == "--com" && !has_value) {
      options.com = true;
    } else if (arg == "--com-implement") {
      if (options.com_implement.size() >= 4096) {
        throw Failure("--com-implement is given at most 4096 times");
      }
      const std::string spec = take();
      const size_t colon = spec.find(':');
      const std::string name = spec.substr(0, colon);
      bool valid = AsciiCIdentifier(name);
      if (colon != std::string::npos) {
        const std::string bases = spec.substr(colon + 1);
        for (size_t at = 0; valid && at <= bases.size();) {
          const size_t comma = std::min(bases.find(',', at), bases.size());
          valid = AsciiCIdentifier(bases.substr(at, comma - at));
          at = comma + 1;
        }
      }
      if (!valid) {
        throw Failure(
            "--com-implement takes a C interface name, optionally "
            "`:Base1,Base2`");
      }
      const auto at = std::ranges::lower_bound(options.com_implement, spec);
      if (at == options.com_implement.end() || *at != spec) {
        for (const std::string& other : options.com_implement) {
          if (other.substr(0, other.find(':')) == name) {
            throw Failure("--com-implement names " + name + " twice");
          }
        }
        options.com_implement.insert(at, spec);
      }
    } else if (arg == "--clang-builtins" && !has_value) {
      options.clang_builtins = true;
    } else if (arg == "--strip-prefix") {
      if (!options.strip_prefix.empty()) {
        throw Failure("--strip-prefix is given at most once");
      }
      const std::string prefix = take();
      if (!AsciiCIdentifier(prefix)) {
        throw Failure(
            "--strip-prefix takes a non-empty ASCII C identifier prefix");
      }
      options.strip_prefix = prefix;
    } else if (arg == "--dylib-table") {
      if (!options.dylib_table.empty()) {
        throw Failure("--dylib-table is given at most once");
      }
      const std::string name = take();
      if (!AsciiCIdentifier(name) || name.size() > kDylibTableMaxName ||
          AgniName(name) != name) {
        throw Failure(
            "--dylib-table takes an ASCII identifier of at most 255 bytes that "
            "is not an Agni reserved word or built-in type name");
      }
      options.dylib_table = name;
    } else if (arg == "--out") {
      options.out = take();
    } else if (arg == "--timeout") {
      const std::string seconds = take();
      unsigned parsed = 0;
      const auto [end, error] = std::from_chars(
          seconds.data(), seconds.data() + seconds.size(), parsed);
      if (error != std::errc() || end != seconds.data() + seconds.size() ||
          parsed == 0 || parsed > 86400) {
        throw Failure("--timeout takes whole seconds from 1 to 86400");
      }
      options.timeout_seconds = parsed;
    } else if (arg == "--cimport" && !has_value) {
      options.cimport_mode = true;
      options.string_macros = true;
      options.clang_fallback = true;
    } else if (arg == "--string-macros" && !has_value) {
      options.string_macros = true;
    } else if (arg == "--dependency" && !has_value) {
      options.dependency_mode = true;
    } else if (arg == "--clang-fallback" && !has_value) {
      options.clang_fallback = true;
    } else if (arg == "--force-clang-fallback" && !has_value) {
      options.clang_fallback = true;
      options.force_clang_fallback = true;
    } else if (arg == "--caller-dir") {
      options.caller_dir = fs::path(take());
    } else if (arg == "--cache-dir") {
      options.cache_dir = fs::path(take());
    } else if (arg == "--clang-bin") {
      options.clang_bin = take();
    } else if (arg == "--pkg-config") {
      options.pkg_configs.push_back(take());
    } else if (arg == "--pkg-config-bin") {
      options.pkg_config_bin = take();
    } else if (arg == "--env-include") {
      options.env_includes.push_back(take());
    } else if (arg == "--env-system-include") {
      options.env_system_includes.push_back(take());
    } else {
      throw Failure("unknown bind-c option (see " + std::string(tool_name) +
                    " bind-c --help)");
    }
  }
  if (options.header.empty() || options.module.empty() ||
      options.target.empty() ||
      (options.out.empty() && options.cache_dir.empty())) {
    throw Failure(
        "--header, --module, --target and --out (or --cache-dir) are required");
  }
  if (!ModulePathOk(options.module)) {
    throw Failure(
        "--module must be an Agni module path (identifiers joined by ::)");
  }
  for (const std::string& define : options.defines) {
    const size_t eq = define.find('=');
    if (!AsciiCIdentifier(std::string_view(define).substr(0, eq))) {
      throw Failure(
          "--define takes NAME or NAME=VALUE with an ASCII C identifier NAME");
    }
  }
  return options;
}

void Usage(std::ostream& out) {
  out << "usage: " << tool_name
      << " bind-c --header FILE.h --module PATH --target PROFILE --out "
         "FILE.agni\n"
         "                   [--include DIR].. [--define NAME[=VALUE]].. "
         "[--sysroot DIR]\n"
         "                   [--system-include DIR].. [--clang-builtins] "
         "[--timeout SECONDS]\n"
         "                   [--confine DIR].. [--overlay FILE.toml] [--com]\n"
         "                   [--com-implement INTERFACE[:BASE,..]]..\n"
         "                   [--strip-prefix PREFIX] [--dylib-table NAME]\n"
         "  Every file the header opens must lie under the header's directory, "
         "an --include\n"
         "  directory, a --system-include directory or the sysroot (no default "
         "system include\n"
         "  paths). Declarations under the sysroot or a --system-include are "
         "not bound.\n"
         "  --clang-builtins adds libclang's lib/clang/<version>/include as a "
         "system root.\n"
         "  --timeout bounds the libclang work (default 600 s); past it bind-c "
         "exits 1 and\n"
         "  writes nothing.\n"
         "  --confine: the header and every --include / --system-include must "
         "resolve (links\n"
         "  followed, at bind-c time) under one of these directories.\n"
         "  --overlay: pointer contracts (SAL / vk.xml / hand) and COM config; "
         "a contract the\n"
         "  header's SAL contradicts is E0803. See the manual, chapter 25, "
         "Binding overlays.\n"
         "  --com (windows targets): CINTERFACE `X` / `XVtbl` pairs bind as "
         "std::os::windows::com\n"
         "  interfaces (DEFINE_GUID IID, member-form record returns, wrapper "
         "methods on X).\n"
         "  --com-implement X[:Base,..] (repeatable): also `XImpl` + "
         "`X.implement(value)`, a\n"
         "  Agni object COM callers reach through X's vtable (opt-in: each one "
         "costs compile\n"
         "  time); QueryInterface also answers each listed base (a vtable "
         "prefix of X).\n"
         "  --strip-prefix PREFIX: strip a vendored-C symbol prefix from bound "
         "function\n"
         "  names while emitting `@link::name` to keep linking against the "
         "prefixed symbols.\n"
         "  --dylib-table NAME: also emit `pub reflect c struct NAME`, one "
         "extern fn-pointer\n"
         "  field per bound function, for std::dylib `load_table` / "
         "`resolve_table`.\n";
}

}  // namespace crux::bind_c
