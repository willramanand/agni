#include <stdio.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "agni_fmt.h"
#include "config.hpp"
#include "diagnostics/diagnostic.h"
#include "format/formatter.h"
#include "lint_policy.hpp"
#include "package/source_walk.h"
#include "platform/environment.h"
#include "platform/files.h"
#include "platform/input_limits.h"
#include "support/json_escape/JsonEscape.hpp"
#include "source/source_limits.h"
#include "support/generated_source_tree.h"
#include "support/tool_name.h"
#include "syntax/parser.h"
#include "utf8.h"
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>  // IWYU pragma: keep
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // IWYU pragma: keep
// Shell declarations require the types and macros from windows.h.
#include <shellapi.h>
#else
#include <csignal>
#endif

namespace crux {
namespace fs = std::filesystem;
namespace {
struct FileEdit {
  fs::path logical, target, config;
  std::string original, formatted;
  bool written = false;
  bool Changed() const { return original != formatted; }
};
// Converts a filesystem path to the active narrow encoding without throwing.
// On Windows, lone UTF-16 surrogates or characters unrepresentable in the ACP
// fail with FMT0002 instead of throwing std::system_error.
std::expected<std::string, FormatError> DisplayPath(const fs::path& path) {
#ifdef _WIN32
  const std::wstring& wide = path.native();
  if (wide.empty()) {
    return std::string();
  }
  for (size_t i = 0; i < wide.size(); ++i) {
    const wchar_t c = wide[i];
    if (c >= 0xd800 && c <= 0xdbff) {
      if (i + 1 >= wide.size() || wide[i + 1] < 0xdc00 ||
          wide[i + 1] > 0xdfff) {
        return std::unexpected(FormatError(
            "FMT0002",
            "No mapping for the Unicode character exists in the target "
            "multi-byte code page."));
      }
      ++i;
    } else if (c >= 0xdc00 && c <= 0xdfff) {
      return std::unexpected(FormatError(
          "FMT0002",
          "No mapping for the Unicode character exists in the target "
          "multi-byte code page."));
    }
  }
  const UINT codepage = AreFileApisANSI() ? CP_ACP : CP_OEMCP;
  BOOL unmapped = FALSE;
  const int size = WideCharToMultiByte(
      codepage, WC_NO_BEST_FIT_CHARS, wide.data(),
      static_cast<int>(wide.size()), nullptr, 0, nullptr, &unmapped);
  if (size <= 0 || unmapped) {
    return std::unexpected(FormatError(
        "FMT0002",
        "No mapping for the Unicode character exists in the target multi-byte "
        "code page."));
  }
  std::string out(static_cast<size_t>(size), '\0');
  const int written = WideCharToMultiByte(
      codepage, WC_NO_BEST_FIT_CHARS, wide.data(),
      static_cast<int>(wide.size()), out.data(), size, nullptr, &unmapped);
  if (written <= 0 || unmapped) {
    return std::unexpected(FormatError(
        "FMT0002",
        "No mapping for the Unicode character exists in the target multi-byte "
        "code page."));
  }
  return out;
#else
  return path.string();
#endif
}
// Source reads are bounded by the bytes read, not the stat size, which a
// growing file or a /proc-style file (size 0) understates.
std::expected<std::string, FormatError> SourceText(const FileEdit& edit) {
  auto source = ReadBounded(edit.target, source_size_limit());
  if (source.status == BoundedRead::kTooLarge) {
    return std::unexpected(
        FormatError("FMT0001", "source exceeds " + source_size_limit_text() +
                                   ": " + edit.logical.string()));
  }
  if (source.status != BoundedRead::kOk) {
    return std::unexpected(
        FormatError("FMT0002", "cannot read source: " + edit.logical.string()));
  }
  return std::move(source.text);
}
// The target still holds exactly the bytes that were formatted (no larger read
// than that).
bool Unchanged(const FileEdit& edit) {
  const auto current = ReadBounded(edit.target, edit.original.size());
  return current.status == BoundedRead::kOk && current.text == edit.original;
}
std::expected<void, FormatError> Replace(FileEdit& edit) {
  fs::path directory, temporary;
  std::random_device random;
  for (size_t attempt = 0; attempt < 16; ++attempt) {
    auto candidate =
        edit.target.parent_path() / (".agni-fmt-" + std::to_string(random()) +
                                     '-' + std::to_string(random()));
    std::error_code ec;
    if (fs::create_directory(candidate, ec) && !ec) {
      directory = std::move(candidate);
      temporary = directory / "source";
      break;
    }
  }
  if (directory.empty()) {
    return std::unexpected(
        FormatError("FMT0002", "cannot prepare an atomic source replacement: " +
                                   edit.logical.string()));
  }
  struct TempCleanup {
    fs::path temporary;
    fs::path directory;
    bool active = true;
    ~TempCleanup() {
      if (!active) {
        return;
      }
      std::error_code error;
      if (!temporary.empty()) {
        fs::remove(temporary, error);
      }
      fs::remove(directory, error);
    }
  } cleanup{temporary, directory};
  if (const auto written = TryWriteWholeFile(temporary, edit.formatted);
      !written) {
    return std::unexpected(
        FormatError("FMT0002", "cannot completely write formatted source: " +
                                   edit.logical.string()));
  }
  std::error_code ec;
  const auto status = fs::status(edit.target, ec);
  if (ec) {
    return std::unexpected(FormatError("FMT0002", ec.message()));
  }
  fs::permissions(temporary, status.permissions(), ec);
  if (ec) {
    return std::unexpected(FormatError("FMT0002", ec.message()));
  }
  if (!Unchanged(edit)) {
    return std::unexpected(
        FormatError("FMT0002", "source changed during formatting; retry: " +
                                   edit.logical.string()));
  }
  if (const auto published = TryPublishFile(temporary, edit.target);
      !published) {
    return std::unexpected(FormatError("FMT0002", published.error()));
  }
  edit.written = true;
  cleanup.active = false;
  std::error_code cleanup_error;
  fs::remove(directory, cleanup_error);
  return {};
}
// The executable owns the argument vector, stdin and engine selection.
// No pointer passed to Agni outlives this call. Windows OsString uses WTF-8,
// including unpaired UTF-16 surrogates. Narrow CRT argv would lose them.
#ifdef _WIN32
void AppendWindowsArg(std::string& packed, const wchar_t* arg) {
  for (; *arg; ++arg) {
    uint32_t c = *arg;
    if (c >= 0xd800 && c <= 0xdbff && arg[1] >= 0xdc00 && arg[1] <= 0xdfff) {
      c = 0x10000u + ((c - 0xd800u) << 10) + (arg[1] - 0xdc00u);
      ++arg;
    }
    if (c < 0x80) {
      packed.push_back(static_cast<char>(c));
      continue;
    }
    if (c < 0x800) {
      packed.push_back(static_cast<char>(0xc0u | (c >> 6)));
    } else {
      if (c < 0x10000) {
        packed.push_back(static_cast<char>(0xe0u | (c >> 12)));
      } else {
        packed.push_back(static_cast<char>(0xf0u | (c >> 18)));
        packed.push_back(static_cast<char>(0x80u | ((c >> 12) & 63)));
      }
      packed.push_back(static_cast<char>(0x80u | ((c >> 6) & 63)));
    }
    packed.push_back(static_cast<char>(0x80u | (c & 63)));
  }
  packed.push_back('\0');
}
#endif

std::expected<int, FormatError> RunAgniFormatter(
    int argc, char** argv, const std::string* standard_input) {
  std::string packed;
#ifdef _WIN32
  int count = 0;
  auto* args = CommandLineToArgvW(GetCommandLineW(), &count);
  auto free_args = [](wchar_t** p) { LocalFree(reinterpret_cast<HLOCAL>(p)); };
  std::unique_ptr<wchar_t*, decltype(free_args)> release(args, free_args);
  if (!args || count != argc + 1 || std::wstring_view(args[1]) != L"fmt") {
    return std::unexpected(
        FormatError("FMT0002", "cannot read native formatter arguments"));
  }
  for (int i = 1; i < count; ++i) {
    AppendWindowsArg(packed, args[i]);
  }
  (void)argv;
#else
  // The Agni library has no executable startup hook to turn SIGPIPE into EPIPE.
  if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
    return std::unexpected(
        FormatError("FMT0002", "cannot configure output stream"));
  }
  for (int i = 0; i < argc; ++i) {
    packed.append(argv[i]);
    packed.push_back('\0');
  }
#endif
  const auto* data =
      standard_input ? reinterpret_cast<const uint8_t*>(standard_input->c_str())
                     : nullptr;
  return agni_fmt_run(reinterpret_cast<const uint8_t*>(packed.data()),
                      packed.size(), data,
                      standard_input ? standard_input->size() : 0);
}

std::expected<std::string, FormatError> Input() {
  std::string text;
  std::array<char, 8192> buffer;
  while (std::cin) {
    std::cin.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    text.append(buffer.data(), static_cast<size_t>(std::cin.gcount()));
    if (text.size() > source_size_limit()) {
      return std::unexpected(FormatError(
          "FMT0001", "standard input exceeds " + source_size_limit_text()));
    }
  }
  if (std::cin.bad() || !std::cin.eof()) {
    return std::unexpected(
        FormatError("FMT0002", "cannot completely read standard input"));
  }
  return text;
}
// `@LIST` operands: one path per line (relative to the current directory), so
// any number of files fits regardless of the host's command-line length. A
// UTF-8 BOM, CR line endings and blank lines are ignored; lines are not trimmed
// or nested. The list is untrusted metadata, bounded like manifests
// (MetadataSizeLimit). Each path must be UTF-8 without NUL bytes (a NUL would
// silently cut the path at the OS boundary; invalid UTF-8 has no portable path
// spelling): such a line is refused as FMT0001 naming `@LIST:LINE`.
std::expected<std::vector<fs::path>, FormatError> ResponseFile(
    const std::string& name) {
  if (name.empty()) {
    return std::unexpected(
        FormatError("FMT0001", "@ must be followed by a path list file"));
  }
  const auto list = ReadBounded(name, MetadataSizeLimit());
  if (list.status == BoundedRead::kTooLarge) {
    return std::unexpected(FormatError(
        "FMT0001", "path list exceeds " + MetadataSizeLimitText() + ": " + name));
  }
  if (list.status != BoundedRead::kOk) {
    return std::unexpected(
        FormatError("FMT0002", "cannot read path list: @" + name));
  }
  std::string_view text = list.text;
  if (text.starts_with("\xEF\xBB\xBF")) {
    text.remove_prefix(3);
  }
  std::vector<fs::path> paths;
  for (size_t number = 1; !text.empty(); ++number) {
    const auto end = text.find('\n');
    auto line = text.substr(0, end);
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    if (line.ends_with('\r')) {
      line.remove_suffix(1);
    }
    if (line.empty()) {
      continue;
    }
    const auto where = "@" + name + ":" + std::to_string(number) + ": ";
    if (line.find('\0') != std::string_view::npos) {
      return std::unexpected(
          FormatError("FMT0001", where + "path contains a NUL byte"));
    }
    const auto* bytes = reinterpret_cast<const unsigned char*>(line.data());
    if (!crux_utf8_validate(bytes, line.size()).valid) {
      return std::unexpected(
          FormatError("FMT0001", where + "path is not valid UTF-8"));
    }
    paths.emplace_back(std::u8string(line.begin(), line.end()));
  }
  return paths;
}
void Report(int code, bool check, const std::vector<FileEdit>& files,
            const std::string& diagnostic = {}, const std::string& message = {},
            const std::vector<Diagnostic>& syntax_diagnostics = {},
            bool stdin_mode = false) {
  std::cout << "{\"schema_version\":\"1.0\",\"component\":"
            << Agni::Support::JsonString(std::string(tool_name))
            << ",\"tool_version\":"
               "\"" CRUX_COMPILER_VERSION "\",\"command\":\"fmt\",\"status\":"
            << Agni::Support::JsonString(code == 0   ? "success"
                          : code == 1 ? "needs_formatting"
                                      : "error")
            << ",\"exit_code\":" << code
            << ",\"check\":" << (check ? "true" : "false")
            << ",\"phases\":[],\"packages\":[],\"files\":[";
  for (size_t i = 0; i < files.size(); ++i) {
    const auto& file = files[i];
    std::cout << (i ? "," : "")
              << "{\"path\":" << Agni::Support::JsonString(file.logical.string())
              << ",\"changed\":" << (file.Changed() ? "true" : "false")
              << ",\"written\":" << (file.written ? "true" : "false")
              << ",\"config\":"
              << (file.config.empty() ? "null"
                                      : Agni::Support::JsonString(file.config.string()))
              << '}';
  }
  std::cout << ']';
  if (stdin_mode && !check && code == 0 && files.size() == 1) {
    std::cout << ",\"formatted_source\":" << Agni::Support::JsonString(files[0].formatted);
  }
  std::cout << ",\"diagnostics\":[";
  bool first = true;
  if (!diagnostic.empty()) {
    std::cout << "{\"code\":" << Agni::Support::JsonString(diagnostic)
              << ",\"message\":" << Agni::Support::JsonString(message) << '}';
    first = false;
  }
  for (const auto& item : syntax_diagnostics) {
    std::cout << (first ? "" : ",") << "{\"code\":" << Agni::Support::JsonString(item.code)
              << ",\"message\":" << Agni::Support::JsonString(item.message);
    if (item.location) {
      const auto& location = *item.location;
      std::cout << ",\"file\":" << Agni::Support::JsonString(location.file)
                << ",\"start_byte\":" << location.bytes.start
                << ",\"end_byte\":" << location.bytes.end
                << ",\"line\":" << location.start.first
                << ",\"column\":" << location.start.second;
    }
    std::cout << '}';
    first = false;
  }
  std::cout << "]}\n";
}
}  // namespace
// Called synchronously before any edit. Reuse the parser's locations on the
// exact rejected bytes. Do not reopen the file, re-read stdin or apply edits.
extern "C" void agni_fmt_refused(const uint8_t* name, size_t name_len,
                                 const uint8_t* data, size_t len,
                                 uint32_t reason) noexcept {
  std::cerr
      << "FMT0003: source cannot be formatted safely; no edits applied\n";
  const std::string path =
      name ? std::string(reinterpret_cast<const char*>(name), name_len)
           : std::string("<input>");
  if (reason == 5) {
    std::cerr
        << path
        << ":1:1: E0002: formatter interpolation nesting limit exceeded\n";
    return;
  }
  if (reason == 3) {
    std::cerr << path << ":1:1: F0001: formatter nesting limit exceeded\n";
    return;
  }
  if (reason == 7) {
    std::cerr << path << ":1:1: E0005: invalid formatter options\n";
    return;
  }
  if (reason == 1) {
    Source source{path,
                  data ? std::string(reinterpret_cast<const char*>(data), len)
                       : std::string(),
                  {}};
    Module unused;
    if (!TryValidateLexParse(source, nullptr, {}, unused) &&
        source.diagnostics.empty()) {
      // A parser stop should always leave a diagnostic on the source.
      std::cerr << path
                << ":1:1: F0001: parsing stopped; source unchanged\n";
      return;
    }
    for (const auto& diagnostic : source.diagnostics) {
      if (diagnostic.location) {
        const auto& loc = *diagnostic.location;
        std::cerr << loc.file << ':' << loc.start.first << ':'
                  << loc.start.second << ": " << diagnostic.code << ": "
                  << diagnostic.message << '\n';
      } else {
        std::cerr << path << ": " << diagnostic.code << ": "
                  << diagnostic.message << '\n';
      }
    }
    if (!source.diagnostics.empty()) {
      return;
    }
  }
  std::cerr << path
            << ":1:1: F0001: formatter cannot safely preserve this syntax; "
               "source unchanged\n";
}

int RunFormatter(int argc, char** argv) {
  bool json = false, check = false, stdin_mode = false;
  fs::path stdin_path, config;
  // Explicit lists remain operands even when they contain no paths.
  // Only an omitted operand selects the current package.
  bool has_operand = false;
  std::vector<fs::path> operands;
  std::vector<FileEdit> edits;
  std::vector<Diagnostic> diagnostics;
  for (int i = 1; i + 1 < argc; ++i) {
    if (std::string_view(argv[i]) == "--format" &&
        std::string_view(argv[i + 1]) == "json") {
      json = true;
    }
  }
  auto fail = [&](const FormatError& error) -> int {
    if (json) {
      Report(2, check, edits, error.code, error.message, diagnostics);
    } else {
      std::cerr << error.code << ": " << error.message << '\n';
      for (const auto& diagnostic : diagnostics) {
        if (diagnostic.location) {
          const auto& location = *diagnostic.location;
          std::cerr << location.file << ':' << location.start.first << ':'
                    << location.start.second << ": " << diagnostic.code << ": "
                    << diagnostic.message << '\n';
        }
      }
    }
    return 2;
  };
#ifdef _WIN32
  if (_setmode(_fileno(stdin), _O_BINARY) == -1 ||
      _setmode(_fileno(stdout), _O_BINARY) == -1) {
    return fail(
        FormatError("FMT0002", "cannot enable byte-preserving standard streams"));
  }
#endif
  for (int i = 1; i < argc; ++i) {
    const std::string argument = argv[i];
    auto value = [&]() -> std::expected<std::string, FormatError> {
      if (i + 1 == argc) {
        return std::unexpected(
            FormatError("FMT0001", "missing value after " + argument));
      }
      return std::string(argv[++i]);
    };
    if (argument == "--check") {
      check = true;
    } else if (argument == "--stdin" || argument == "-") {
      stdin_mode = true;
    } else if (argument == "--stdin-filepath") {
      const auto next = value();
      if (!next) {
        return fail(next.error());
      }
      stdin_path = *next;
    } else if (argument == "--config") {
      const auto next = value();
      if (!next) {
        return fail(next.error());
      }
      config = *next;
    } else if (argument == "--format") {
      const auto format = value();
      if (!format) {
        return fail(format.error());
      }
      if (*format != "human" && *format != "json") {
        return fail(FormatError("FMT0001", "format must be human or json"));
      }
      json = *format == "json";
    } else if (argument == "--help" || argument == "-h") {
      constexpr std::string_view kCli = "agni";
      std::cout
          << kCli
          << " fmt [FILE|DIR|@LIST]... [--check] [--config PATH] "
             "[--format human|json]\n"
          << kCli
          << " fmt --stdin --stdin-filepath PATH [--check] [--config PATH]\n"
             "No operand: every .agni source of the package around the "
             "current directory.\n"
             "DIR: every .agni file below it (links skipped). @LIST: one "
             "UTF-8 path per "
             "line, relative to the current directory.\n"
             "Files are replaced only after all inputs pass "
             "syntax/preservation checks.\n"
             "Exit: 0 success, 1 needs formatting in check mode, 2 error.\n"
             "Syntax/configuration errors apply no edits; replacements are "
             "atomic per "
             "file.\n";
      return 0;
    } else if (argument.starts_with('-')) {
      return fail(FormatError("FMT0001", "unknown formatter option: " + argument));
    } else if (argument.starts_with('@')) {
      has_operand = true;
      auto listed = ResponseFile(argument.substr(1));
      if (!listed) {
        return fail(listed.error());
      }
      for (auto& path : *listed) {
        operands.push_back(std::move(path));
      }
    } else {
      has_operand = true;
      operands.emplace_back(argument);
    }
  }
  if ((stdin_mode && (has_operand || stdin_path.empty())) ||
      (!stdin_mode && !stdin_path.empty())) {
    return fail(FormatError(
        "FMT0001", "provide files, directories or @FILE lists, or --stdin "
                   "--stdin-filepath PATH without file arguments"));
  }
  std::optional<std::string> standard_input;
  if (stdin_mode) {
    auto input = Input();
    if (!input) {
      return fail(input.error());
    }
    standard_input = std::move(*input);
  }
  // D-C261: the C++ engine owns JSON and no-operand package discovery.
  // An explicit differential oracle never changes the default route.
  const auto engine = AgniEnv("FMT_ENGINE").value_or("");
  if (!engine.empty() && engine != "agni" && engine != "cxx") {
    return fail(FormatError("FMT0001", "AGNI_FMT_ENGINE must be agni or cxx"));
  }
  if (!json && (stdin_mode || has_operand) && engine != "cxx") {
    const auto result = RunAgniFormatter(
        argc, argv, standard_input ? &*standard_input : nullptr);
    if (!result) {
      return fail(result.error());
    }
    return *result;
  }
  // Operands: a file is formatted as given (twice is an error); a directory,
  // or no operand at all (the current package), expands to its .agni sources,
  // which may overlap others.
  std::vector<std::pair<fs::path, bool>> paths;
  if (stdin_mode) {
    paths.emplace_back(stdin_path, true);
  } else if (!has_operand) {
    std::error_code ec;
    const auto cwd = fs::current_path(ec);
    if (ec) {
      return fail(FormatError("FMT0002", ec.message()));
    }
    auto sources = project::TryDiscoverPackageSources(cwd);
    if (!sources) {
      return fail(FormatError("FMT0001",
                              sources.error() +
                                  "; outside a package, name files, directories "
                                  "or @FILE lists"));
    }
    LintResolver policies({}, project::kGeneratedSourceTree);
    for (auto& source : *sources) {
      // An implicit package-wide write must preserve generated receipts.
      const auto policy = policies.try_resolve(source);
      if (!policy) {
        return fail(FormatError("FMT0002", policy.error()));
      }
      if (!(*policy)->generated) {
        paths.emplace_back(std::move(source), false);
      }
    }
  } else {
    for (const auto& operand : operands) {
      std::error_code ec;
      if (fs::is_directory(operand, ec) && !ec) {
        auto sources = project::TryDirectorySources(operand);
        if (!sources) {
          return fail(FormatError("FMT0002", sources.error()));
        }
        for (auto& source : *sources) {
          paths.emplace_back(std::move(source), false);
        }
      } else if (ec && ec != std::errc::no_such_file_or_directory &&
                 ec != std::errc::not_a_directory) {
        return fail(FormatError("FMT0002", ec.message()));
      } else {
        paths.emplace_back(operand, true);
      }
    }
  }
  std::map<fs::path, bool>
      targets;  // canonical target -> named as a file operand
  for (const auto& [path, explicit_file] : paths) {
    FileEdit edit;
    std::error_code ec;
    const auto abs = fs::absolute(path, ec);
    if (ec) {
      return fail(FormatError("FMT0002", ec.message()));
    }
    edit.logical = abs.lexically_normal();
    const auto logical_text = DisplayPath(edit.logical);
    if (!logical_text) {
      return fail(logical_text.error());
    }
    if (!stdin_mode) {
      if (!fs::is_regular_file(edit.logical, ec)) {
        return fail(
            FormatError("FMT0002", "source is not a file: " + *logical_text));
      }
      edit.target = fs::canonical(edit.logical, ec);
      if (ec) {
        return fail(FormatError("FMT0002", ec.message()));
      }
      const auto [seen, added] = targets.emplace(edit.target, explicit_file);
      if (!added) {
        if (explicit_file && seen->second) {
          return fail(FormatError("FMT0001", "duplicate formatter target: " +
                                                 edit.logical.string()));
        }
        seen->second = seen->second || explicit_file;
        continue;
      }
    }
    auto configuration = ReadFormatConfiguration(edit.logical, config);
    if (!configuration) {
      return fail(configuration.error());
    }
    edit.config = configuration->path;
    if (const auto config_text = DisplayPath(edit.config); !config_text) {
      return fail(config_text.error());
    }
    if (stdin_mode) {
      edit.original = *standard_input;
    } else {
      auto original = SourceText(edit);
      if (!original) {
        return fail(original.error());
      }
      edit.original = std::move(*original);
    }
    Source source{edit.logical.string(), edit.original, {}};
    auto formatted = FormatSource(source, configuration->options);
    if (!formatted) {
      if (formatted.error().code == "FMT0003") {
        diagnostics = std::move(source.diagnostics);
      }
      return fail(formatted.error());
    }
    edit.formatted = std::move(*formatted);
    edits.push_back(std::move(edit));
  }
  const bool changed =
      std::any_of(edits.begin(), edits.end(),
                  [](const auto& edit) { return edit.Changed(); });
  const int code = check && changed ? 1 : 0;
  if (!check && !stdin_mode) {
    for (const auto& edit : edits) {
      if (!Unchanged(edit)) {
        return fail(FormatError("FMT0002",
                                "source changed during formatting; retry: " +
                                    edit.logical.string()));
      }
    }
    for (auto& edit : edits) {
      if (edit.Changed()) {
        if (const auto replaced = Replace(edit); !replaced) {
          return fail(replaced.error());
        }
      }
    }
  }
  if (json) {
    Report(code, check, edits, {}, {}, {}, stdin_mode);
  } else if (stdin_mode && !check) {
    std::cout << edits[0].formatted;
  } else if (check && changed) {
    for (const auto& edit : edits) {
      if (edit.Changed()) {
        std::cerr << "needs formatting: " << edit.logical.string() << '\n';
      }
    }
  }
  return code;
}
}  // namespace crux
