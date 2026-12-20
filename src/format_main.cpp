#include "agni_fmt.h"
#include "config.hpp"
#include "diagnostics/stop.h"
#include "formatter.hpp"
#include "lint_policy.hpp"
#include "platform/environment.h"
#include "platform/files.h"
#include "package/discovery.h"
#include "package/error.h"
#include "package/source_walk.h"
#include "support/generated_source_tree.h"
#include "protocol/json_string.h"
#include "platform/input_limits.h"
#include "source/source_limits.h"
#include "support/tool_name.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "utf8.h"

#include <array>
#include <cstdio>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string_view>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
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
    bool changed() const {
        return original != formatted;
    }
};
// Source reads are bounded by the bytes read, not the stat size, which a growing file or a
// /proc-style file (size 0) understates.
std::string source_text(const FileEdit& edit) {
    auto source = ReadBounded(edit.target, source_size_limit());
    if (source.status == BoundedRead::kTooLarge) {
        throw FormatError("FMT0001", "source exceeds " + source_size_limit_text() + ": " +
                                         edit.logical.string());
    }
    if (source.status != BoundedRead::kOk) {
        throw FormatError("FMT0002", "cannot read source: " + edit.logical.string());
    }
    return std::move(source.text);
}
// The target still holds exactly the bytes that were formatted (no larger read than that).
bool unchanged(const FileEdit& edit) {
    const auto current = ReadBounded(edit.target, edit.original.size());
    return current.status == BoundedRead::kOk && current.text == edit.original;
}
void replace(FileEdit& edit) {
    fs::path directory, temporary;
    std::random_device random;
    for (size_t attempt = 0; attempt < 16; ++attempt) {
        auto candidate = edit.target.parent_path() /
                         (".agni-fmt-" + std::to_string(random()) + '-' + std::to_string(random()));
        if (fs::create_directory(candidate)) {
            directory = std::move(candidate);
            temporary = directory / "source";
            break;
        }
    }
    if (directory.empty()) {
        throw FormatError("FMT0002",
                          "cannot prepare an atomic source replacement: " + edit.logical.string());
    }
    try {
        std::ofstream pending(temporary, std::ios::binary);
        pending.write(edit.formatted.data(), static_cast<std::streamsize>(edit.formatted.size()));
        pending.close();
        if (!pending) {
            throw FormatError("FMT0002",
                              "cannot completely write formatted source: " + edit.logical.string());
        }
        fs::permissions(temporary, fs::status(edit.target).permissions());
        if (!unchanged(edit)) {
            throw FormatError("FMT0002",
                              "source changed during formatting; retry: " + edit.logical.string());
        }
        fs::rename(temporary, edit.target);
        edit.written = true;
        std::error_code cleanup_error;
        fs::remove(directory, cleanup_error);
    } catch (...) {
        std::error_code error;
        fs::remove(temporary, error);
        fs::remove(directory, error);
        throw;
    }
}
// The executable owns the argument vector, stdin and engine selection.
// No pointer passed to Agni outlives this call. Windows OsString uses WTF-8,
// including unpaired UTF-16 surrogates. Narrow CRT argv would lose them.
#ifdef _WIN32
void append_windows_arg(std::string& packed, const wchar_t* arg) {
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

int run_agni_formatter(int argc, char** argv, const std::string* standard_input) {
    std::string packed;
#ifdef _WIN32
    int count = 0;
    auto* args = CommandLineToArgvW(GetCommandLineW(), &count);
    auto free_args = [](wchar_t** p) { LocalFree(reinterpret_cast<HLOCAL>(p)); };
    std::unique_ptr<wchar_t*, decltype(free_args)> release(args, free_args);
    if (!args || count != argc + 1 || std::wstring_view(args[1]) != L"fmt") {
        throw FormatError("FMT0002", "cannot read native formatter arguments");
    }
    for (int i = 1; i < count; ++i) {
        append_windows_arg(packed, args[i]);
    }
    (void)argv;
#else
    // The Agni library has no executable startup hook to turn SIGPIPE into EPIPE.
    if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        throw FormatError("FMT0002", "cannot configure output stream");
    }
    for (int i = 0; i < argc; ++i) {
        packed.append(argv[i]);
        packed.push_back('\0');
    }
#endif
    const auto* data =
        standard_input ? reinterpret_cast<const uint8_t*>(standard_input->c_str()) : nullptr;
    return agni_fmt_run(reinterpret_cast<const uint8_t*>(packed.data()), packed.size(), data,
                        standard_input ? standard_input->size() : 0);
}

std::string input() {
    std::string text;
    std::array<char, 8192> buffer;
    while (std::cin) {
        std::cin.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        text.append(buffer.data(), static_cast<size_t>(std::cin.gcount()));
        if (text.size() > source_size_limit()) {
            throw FormatError("FMT0001", "standard input exceeds " + source_size_limit_text());
        }
    }
    if (std::cin.bad() || !std::cin.eof()) {
        throw FormatError("FMT0002", "cannot completely read standard input");
    }
    return text;
}
// `@LIST` operands: one path per line (relative to the current directory), so any number of
// files fits regardless of the host's command-line length. A UTF-8 BOM, CR line endings and
// blank lines are ignored; lines are not trimmed or nested. The list is untrusted metadata,
// bounded like manifests (MetadataSizeLimit). Each path must be UTF-8 without NUL bytes (a NUL
// would silently cut the path at the OS boundary; invalid UTF-8 has no portable path spelling):
// such a line is refused as FMT0001 naming `@LIST:LINE`.
std::vector<fs::path> response_file(const std::string& name) {
    if (name.empty()) {
        throw FormatError("FMT0001", "@ must be followed by a path list file");
    }
    const auto list = ReadBounded(name, MetadataSizeLimit());
    if (list.status == BoundedRead::kTooLarge) {
        throw FormatError("FMT0001",
                          "path list exceeds " + MetadataSizeLimitText() + ": " + name);
    }
    if (list.status != BoundedRead::kOk) {
        throw FormatError("FMT0002", "cannot read path list: @" + name);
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
            throw FormatError("FMT0001", where + "path contains a NUL byte");
        }
        const auto* bytes = reinterpret_cast<const unsigned char*>(line.data());
        if (!crux_utf8_validate(bytes, line.size()).valid) {
            throw FormatError("FMT0001", where + "path is not valid UTF-8");
        }
        paths.emplace_back(std::u8string(line.begin(), line.end()));
    }
    return paths;
}
void report(int code, bool check, const std::vector<FileEdit>& files,
            const std::string& diagnostic = {}, const std::string& message = {},
            const std::vector<Diagnostic>& syntax_diagnostics = {}, bool stdin_mode = false) {
    std::cout << "{\"schema_version\":\"1.0\",\"component\":" << json_string(std::string(tool_name))
              << ",\"tool_version\":"
                 "\"" CRUX_COMPILER_VERSION "\",\"command\":\"fmt\",\"status\":"
              << json_string(code == 0   ? "success"
                             : code == 1 ? "needs_formatting"
                                         : "error")
              << ",\"exit_code\":" << code << ",\"check\":" << (check ? "true" : "false")
              << ",\"phases\":[],\"packages\":[],\"files\":[";
    for (size_t i = 0; i < files.size(); ++i) {
        const auto& file = files[i];
        std::cout << (i ? "," : "") << "{\"path\":" << json_string(file.logical.string())
                  << ",\"changed\":" << (file.changed() ? "true" : "false")
                  << ",\"written\":" << (file.written ? "true" : "false") << ",\"config\":"
                  << (file.config.empty() ? "null" : json_string(file.config.string())) << '}';
    }
    std::cout << ']';
    if (stdin_mode && !check && code == 0 && files.size() == 1) {
        std::cout << ",\"formatted_source\":" << json_string(files[0].formatted);
    }
    std::cout << ",\"diagnostics\":[";
    bool first = true;
    if (!diagnostic.empty()) {
        std::cout << "{\"code\":" << json_string(diagnostic)
                  << ",\"message\":" << json_string(message) << '}';
        first = false;
    }
    for (const auto& item : syntax_diagnostics) {
        std::cout << (first ? "" : ",") << "{\"code\":" << json_string(item.code)
                  << ",\"message\":" << json_string(item.message);
        if (item.location) {
            const auto& location = *item.location;
            std::cout << ",\"file\":" << json_string(location.file)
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
} // namespace
// Called synchronously before any edit. Reuse the parser's locations on the
// exact rejected bytes. Do not reopen the file, re-read stdin or apply edits.
extern "C" void agni_fmt_refused(const uint8_t* name, size_t name_len, const uint8_t* data,
                                 size_t len, uint32_t reason) noexcept {
    try {
        std::cerr << "FMT0003: source cannot be formatted safely; no edits applied\n";
        const std::string path = name ? std::string(reinterpret_cast<const char*>(name), name_len)
                                      : std::string("<input>");
        if (reason == 5) {
            std::cerr << path << ":1:1: E0002: formatter interpolation nesting limit exceeded\n";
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
            try {
                source.validate();
                const auto tokens = Lex(source);
                (void)Parse(source, tokens);
            } catch (const Stop&) {
                // A parser stop should always leave a diagnostic on the source.
                if (source.diagnostics.empty()) {
                    std::cerr << path << ":1:1: F0001: parsing stopped; source unchanged\n";
                    return;
                }
            }
            for (const auto& diagnostic : source.diagnostics) {
                if (diagnostic.location) {
                    const auto& loc = *diagnostic.location;
                    std::cerr << loc.file << ':' << loc.start.first << ':' << loc.start.second
                              << ": " << diagnostic.code << ": " << diagnostic.message << '\n';
                } else {
                    std::cerr << path << ": " << diagnostic.code << ": " << diagnostic.message
                              << '\n';
                }
            }
            if (!source.diagnostics.empty()) {
                return;
            }
        }
        std::cerr
            << path
            << ":1:1: F0001: formatter cannot safely preserve this syntax; source unchanged\n";
    } catch (...) {
        // No C++ exception may unwind through the Agni call.
        std::fputs("FMT0003: cannot report formatter diagnostic\n", stderr);
    }
}

int run_formatter(int argc, char** argv) {
    bool json = false, check = false, stdin_mode = false;
    fs::path stdin_path, config;
    // Explicit lists remain operands even when they contain no paths.
    // Only an omitted operand selects the current package.
    bool has_operand = false;
    std::vector<fs::path> operands;
    std::vector<FileEdit> edits;
    std::vector<Diagnostic> diagnostics;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string_view(argv[i]) == "--format" && std::string_view(argv[i + 1]) == "json") {
            json = true;
        }
    }
    try {
#ifdef _WIN32
        if (_setmode(_fileno(stdin), _O_BINARY) == -1 ||
            _setmode(_fileno(stdout), _O_BINARY) == -1) {
            throw FormatError("FMT0002", "cannot enable byte-preserving standard streams");
        }
#endif
        for (int i = 1; i < argc; ++i) {
            const std::string argument = argv[i];
            auto value = [&]() -> std::string {
                if (i + 1 == argc) {
                    throw FormatError("FMT0001", "missing value after " + argument);
                }
                return argv[++i];
            };
            if (argument == "--check") {
                check = true;
            } else if (argument == "--stdin" || argument == "-") {
                stdin_mode = true;
            } else if (argument == "--stdin-filepath") {
                stdin_path = value();
            } else if (argument == "--config") {
                config = value();
            } else if (argument == "--format") {
                const auto format = value();
                if (format != "human" && format != "json") {
                    throw FormatError("FMT0001", "format must be human or json");
                }
                json = format == "json";
            } else if (argument == "--help" || argument == "-h") {
                constexpr std::string_view cli = "agni";
                std::cout
                    << cli
                    << " fmt [FILE|DIR|@LIST]... [--check] [--config PATH] "
                       "[--format human|json]\n"
                    << cli
                    << " fmt --stdin --stdin-filepath PATH [--check] [--config PATH]\n"
                       "No operand: every .agni source of the package around the "
                       "current directory.\n"
                       "DIR: every .agni file below it (links skipped). @LIST: one "
                       "UTF-8 path per "
                       "line, relative to the current directory.\n"
                       "Files are replaced only after all inputs pass syntax/preservation checks.\n"
                       "Exit: 0 success, 1 needs formatting in check mode, 2 error.\n"
                       "Syntax/configuration errors apply no edits; replacements are atomic per "
                       "file.\n";
                return 0;
            } else if (argument.starts_with('-')) {
                throw FormatError("FMT0001", "unknown formatter option: " + argument);
            } else if (argument.starts_with('@')) {
                has_operand = true;
                for (auto& listed : response_file(argument.substr(1))) {
                    operands.push_back(std::move(listed));
                }
            } else {
                has_operand = true;
                operands.emplace_back(argument);
            }
        }
        if ((stdin_mode && (has_operand || stdin_path.empty())) ||
            (!stdin_mode && !stdin_path.empty())) {
            throw FormatError("FMT0001", "provide files, directories or @FILE lists, or --stdin "
                                         "--stdin-filepath PATH without file arguments");
        }
        std::optional<std::string> standard_input;
        if (stdin_mode) {
            standard_input = input();
        }
        // D-C261: the C++ engine owns JSON and no-operand package discovery.
        // An explicit differential oracle never changes the default route.
        const auto engine = AgniEnv("FMT_ENGINE").value_or("");
        if (!engine.empty() && engine != "agni" && engine != "cxx") {
            throw FormatError("FMT0001", "AGNI_FMT_ENGINE must be agni or cxx");
        }
        if (!json && (stdin_mode || has_operand) && engine != "cxx") {
            return run_agni_formatter(argc, argv, standard_input ? &*standard_input : nullptr);
        }
        // Operands: a file is formatted as given (twice is an error); a directory, or no operand
        // at all (the current package), expands to its .agni sources, which may overlap others.
        std::vector<std::pair<fs::path, bool>> paths;
        if (stdin_mode) {
            paths.emplace_back(stdin_path, true);
        } else if (!has_operand) {
            std::vector<fs::path> sources;
            try {
                sources = project::PackageSources(project::Discover(fs::current_path()));
            } catch (const project::Error& error) {
                throw FormatError("FMT0001", std::string(error.what()) +
                                                 "; outside a package, name files, directories "
                                                 "or @FILE lists");
            }
            LintResolver policies({}, project::kGeneratedSourceTree);
            for (auto& source : sources) {
                // An implicit package-wide write must preserve generated receipts.
                if (!policies.resolve(source).generated) {
                    paths.emplace_back(std::move(source), false);
                }
            }
        } else {
            for (const auto& operand : operands) {
                if (fs::is_directory(operand)) {
                    for (auto& source : project::DirectorySources(operand)) {
                        paths.emplace_back(std::move(source), false);
                    }
                } else {
                    paths.emplace_back(operand, true);
                }
            }
        }
        std::map<fs::path, bool> targets; // canonical target -> named as a file operand
        for (const auto& [path, explicit_file] : paths) {
            FileEdit edit;
            edit.logical = fs::absolute(path).lexically_normal();
            if (!stdin_mode) {
                if (!fs::is_regular_file(edit.logical)) {
                    throw FormatError("FMT0002", "source is not a file: " + edit.logical.string());
                }
                edit.target = fs::canonical(edit.logical);
                const auto [seen, added] = targets.emplace(edit.target, explicit_file);
                if (!added) {
                    if (explicit_file && seen->second) {
                        throw FormatError("FMT0001",
                                          "duplicate formatter target: " + edit.logical.string());
                    }
                    seen->second = seen->second || explicit_file;
                    continue;
                }
            }
            auto configuration = format_configuration(edit.logical, config);
            edit.config = configuration.path;
            edit.original = stdin_mode ? *standard_input : source_text(edit);
            Source source{edit.logical.string(), edit.original, {}};
            try {
                edit.formatted = format_source(source, configuration.options);
            } catch (const Stop&) {
                diagnostics = std::move(source.diagnostics);
                throw FormatError("FMT0003", "source cannot be formatted safely; no edits applied");
            }
            edits.push_back(std::move(edit));
        }
        const bool changed = std::any_of(edits.begin(), edits.end(),
                                         [](const auto& edit) { return edit.changed(); });
        const int code = check && changed ? 1 : 0;
        if (!check && !stdin_mode) {
            for (const auto& edit : edits) {
                if (!unchanged(edit)) {
                    throw FormatError("FMT0002", "source changed during formatting; retry: " +
                                                     edit.logical.string());
                }
            }
            for (auto& edit : edits) {
                if (edit.changed()) {
                    replace(edit);
                }
            }
        }
        if (json) {
            report(code, check, edits, {}, {}, {}, stdin_mode);
        } else if (stdin_mode && !check) {
            std::cout << edits[0].formatted;
        } else if (check && changed) {
            for (const auto& edit : edits) {
                if (edit.changed()) {
                    std::cerr << "needs formatting: " << edit.logical.string() << '\n';
                }
            }
        }
        return code;
    } catch (const FormatError& error) {
        if (json) {
            report(2, check, edits, error.code, error.what(), diagnostics);
        } else {
            std::cerr << error.code << ": " << error.what() << '\n';
            for (const auto& diagnostic : diagnostics) {
                const auto& location = *diagnostic.location;
                std::cerr << location.file << ':' << location.start.first << ':'
                          << location.start.second << ": " << diagnostic.code << ": "
                          << diagnostic.message << '\n';
            }
        }
    } catch (const std::exception& error) {
        if (json) {
            report(2, check, edits, "FMT0002", error.what());
        } else {
            std::cerr << "FMT0002: " << error.what() << '\n';
        }
    }
    return 2;
}
} // namespace crux
