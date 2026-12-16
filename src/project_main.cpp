#include "bind_c/bind_c.hpp"
#include "bind_c/c_import_cache.hpp"
#include "bind_c/c_interop_config.hpp"
#include "bind_c/manifest.hpp"
#include "build_id.hpp"
#include "c_source.hpp"
#include "codegen/pool.hpp"
#include "compiler_identity.hpp"
#include "config.hpp"
#include "daemon.hpp"
#include "diagnostic_index.hpp"
#include "diagnostic_render.hpp"
#include "diagnostic_rules.hpp"
#include "doc/check.hpp"
#include "feature_inventory.inc"
#include "formatter.hpp"
#include "hash.hpp"
#include "lsp.hpp"
#include "lsp_json.hpp"
#include "noop.hpp"
#include "process_tuning.hpp"
#include "progress.hpp"
#include "project.hpp"
#include "registry_source.hpp"
#include "stack.hpp"
#include "std_snapshot.hpp"
#include "upgrade.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string_view>
#include <thread>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <process.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace cp = crux::project;
namespace fs = std::filesystem;
namespace {
// P2 a0: where a --timings report's total_ms starts (set first thing in main).
std::chrono::steady_clock::time_point driver_start = std::chrono::steady_clock::now();
#ifdef _WIN32
constexpr const char* executable_suffix = ".exe";
#else
constexpr const char* executable_suffix = "";
#endif
// The user's program is not ours: a print loop must not grow `crux` without bound while its
// output is buffered for the report. Past this, the report says program_output_truncated.
// (Compiler output is captured whole; see capture_process.)
constexpr size_t program_output_limit = size_t{4} * 1024 * 1024;
// Writes captured child output to one of our streams. On Windows the stream is text mode (it
// turns '\n' into CRLF) while cruxc already wrote CRLF through its own text-mode streams, so a
// CR before '\n' is dropped here: each relayed line ends in exactly one CRLF, not `\r\r\n`.
void relay(std::ostream& stream, const std::string& text) {
#ifdef _WIN32
    std::string lines;
    lines.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\r' || i + 1 >= text.size() || text[i + 1] != '\n') {
            lines += text[i];
        }
    }
    stream << lines;
#else
    stream << text;
#endif
}
const char* const host = crux::host_target().name;
// R6a.9e slice 3 (D791): the crux.lock row of one generated (or vendored) output: its bind-c
// manifest (untrusted, bounded reader) names every header opened; only inputs under the package
// root count toward `headers` (SDK / system roots differ per machine), `output` = BLAKE3 of the
// `.cx` bytes as read now.
// CI.1: each package-local input is also re-read now (bounded, CRLF folded like bind-c): a
// vendored output is never regenerated, so its manifest digests alone would hide a header edited
// since `bind-c --vendor`. `vendored`: the row keeps the manifest digests (what the output was
// bound from) and `stale` marks a mismatch. A table bind-c just generated records the manifest
// digests too (the bytes bind-c bound, not a later re-read); a cache table under
// `check --locked` records the bytes now on disk, so an edit since the last build shows as
// drift (headers).
// The `bind-c` arguments for one table (argv[0] = "bind-c"): what generate_c_imports runs, and
// what a vendored table's options digest is recomputed from (CI.1).
std::vector<std::string> c_import_arguments(const cp::Package& package, const cp::CImport& import,
                                            const crux::TargetDescription& target,
                                            const fs::path& output) {
    std::vector<std::string> arguments{"bind-c",
                                       "--header",
                                       import.header.string(),
                                       "--module",
                                       cp::c_import_module_declaration(import),
                                       "--target",
                                       target.name,
                                       "--out",
                                       output.string()};
    for (const auto& include : import.includes) {
        arguments.insert(arguments.end(), {"--include", include.string()});
    }
    for (const auto& include : import.system_includes) {
        arguments.insert(arguments.end(), {"--system-include", include.string()});
    }
    if (import.clang_builtins) {
        arguments.emplace_back("--clang-builtins");
    }
    for (const auto& define : import.defines) {
        arguments.insert(arguments.end(), {"--define", define});
    }
    if (!import.dylib_table.empty()) {
        arguments.insert(arguments.end(), {"--dylib-table", import.dylib_table});
    }
    // HX1.7 (L1604): the paths were checked at manifest parse; bind-c re-resolves them and
    // refuses one that a link swapped in since then takes outside the package root or, for
    // an env-rooted entry (D793), outside the canonical ${NAME} value the manifest check
    // resolved (the base, not the entry: bind-c would canonicalize the entry to itself).
    // The package root comes first: the options digest spells paths relative to it.
    arguments.insert(arguments.end(), {"--confine", package.root.string()});
    for (const auto& base : import.env_bases) {
        arguments.insert(arguments.end(), {"--confine", base.string()});
    }
    return arguments;
}
// CI.1 (finding 5): a committed manifest is untrusted; its inputs are read at most once each
// and at most this many bytes in all, so a hostile one cannot make a check re-read the same
// large header a million times.
constexpr uint64_t c_import_lock_read_budget = uint64_t{1} << 30;
// Where a lock row's output comes from: bind-c just wrote it (`Generated`), vendor/c-import
// (`Vendored`), or the build cache as `check --locked` finds it (`Cached`, never regenerated).
enum class LockRowSource { Generated, Vendored, Cached };
cp::CImportLock c_import_lock_row(const cp::Package& package, const std::string& name,
                                  const cp::CImport& import, const crux::TargetDescription& target,
                                  const fs::path& output, LockRowSource source) {
    const bool vendored = source == LockRowSource::Vendored;
    std::string why;
    const auto manifest = crux::bind_c::read_manifest(crux::bind_c::manifest_path(output), why);
    if (!manifest) {
        throw cp::Error("PKG0001", "[c-import." + name + "] bind-c manifest is unusable: " + why);
    }
    if (manifest->target != target.name) {
        throw cp::Error("PKG0001",
                        "[c-import." + name + "] output was generated for another target; run " +
                            std::string(crux::invoked_brand_cli()) +
                            (vendored ? " bind-c --vendor --target " : " build --target ") +
                            std::string(target.name));
    }
    std::vector<fs::path> roots{import.header.parent_path()};
    roots.insert(roots.end(), import.includes.begin(), import.includes.end());
    roots.insert(roots.end(), import.system_includes.begin(), import.system_includes.end());
    std::string recorded;
    std::string live;
    const auto append = [](std::string& into, const std::string& spelled, std::string_view digest) {
        into += std::to_string(spelled.size());
        into += ':';
        into += spelled;
        into += '=';
        into += digest;
        into += '\n';
    };
    std::set<std::string> seen;
    uint64_t budget = c_import_lock_read_budget;
    for (const auto& input : manifest->inputs) {
        if (input.root >= roots.size()) {
            continue; // the clang builtins root (last) or a root this table no longer names
        }
        const auto file = roots[input.root] / input.path;
        const auto relative = file.lexically_relative(package.root);
        if (relative.empty() || *relative.begin() == "..") {
            continue;
        }
        const auto spelled = relative.generic_string();
        if (!seen.insert(spelled).second) {
            continue; // listed twice (bind-c never does): read and counted once
        }
        append(recorded, spelled, input.digest);
        if (source == LockRowSource::Generated) {
            continue; // bind-c read these bytes just now: nothing to re-read
        }
        const auto bytes = crux::read_bounded(
            file, static_cast<size_t>(std::min<uint64_t>(crux::bind_c::header_max_bytes, budget)));
        if (bytes.status == crux::BoundedRead::Ok) {
            budget -= bytes.text.size();
        } else if (bytes.status == crux::BoundedRead::TooLarge &&
                   budget < crux::bind_c::header_max_bytes) {
            throw cp::Error("PKG0001",
                            "[c-import." + name + "] the headers its manifest lists exceed " +
                                std::to_string(c_import_lock_read_budget >> 20) + " MiB in all");
        }
        append(live, spelled,
               bytes.status == crux::BoundedRead::Ok ? crux::bind_c::text_digest(bytes.text)
                                                     : std::string("unreadable"));
    }
    const auto bytes = crux::read_bounded(output, crux::bind_c::manifest_max_bytes);
    if (bytes.status != crux::BoundedRead::Ok) {
        throw cp::Error("PKG0001", "[c-import." + name + "] output is unreadable or too large");
    }
    cp::CImportLock row{name,
                        target.name,
                        crux::hash_hex(source == LockRowSource::Cached ? live : recorded),
                        crux::bind_c::text_digest(bytes.text),
                        manifest->generator,
                        ""};
    row.vendored = vendored;
    if (vendored && live != recorded) {
        row.stale = "headers";
    } else if (vendored && manifest->options.empty()) {
        row.options_unchecked = true; // vendored before CI.1: a plain build says so
    } else if (source != LockRowSource::Generated && !manifest->options.empty()) {
        // CI.1 (D-CI1-2): a `define`, header or include edit in the toml changes what bind-c
        // would bind (a define can change a struct's layout) without touching a header byte.
        // A cache manifest from before CI.1 has no options digest; the next build regenerates.
        const auto current =
            crux::bind_c::options_digest(c_import_arguments(package, import, target, output), why);
        if (!current) {
            throw cp::Error("PKG0001", "[c-import." + name + "] bind-c options: " + why);
        }
        if (*current != manifest->options) {
            row.stale = "options";
        }
    }
    return row;
}
// R6a.9e (D-C236): runs `crux bind-c` in process for each `[c-import.*]` of the entry package
// into the project build cache (`.crux/c-import/..`, links refused, cp::c_import_output). The
// paths come validated from cp::package_at (inside the package root or under an env root,
// D793); bind-c re-checks every file the header opens against the roots (D985). Its stdout
// notes go to stderr, so a JSON report stays clean; a refusal stops the build naming the table.
// A vendored module root (D792) is never generated (no libclang) unless `vendor` re-vendors.
// Each output's lock row is recorded / checked (`locked`, D791) once all are generated.
void generate_c_imports(const cp::Package& package, const crux::TargetDescription& target,
                        bool locked, bool vendor = false,
                        const std::vector<cp::CImport>& extra = {},
                        const std::set<std::string>& extra_known_names = {}) {
    std::vector<cp::CImportLock> rows;
    std::vector<std::pair<const cp::CImport*, bool>> work;
    for (const auto& [name, import] : package.c_imports) {
        (void)name;
        work.emplace_back(&import, true);
    }
    for (const auto& import : extra) {
        work.emplace_back(&import, false);
    }
    for (const auto& [import_ptr, declared] : work) {
        const auto& import = *import_ptr;
        const auto& name = import.name;
        if (declared && !vendor && cp::c_import_is_vendored(package.root, import)) {
            const auto vendored = cp::c_import_vendored(package.root, import);
            if (!fs::is_regular_file(vendored)) {
                throw cp::Error("PKG0002", "[c-import." + name + "] is not vendored; run " +
                                               std::string(crux::invoked_brand_cli()) +
                                               " bind-c --vendor");
            }
            rows.push_back(c_import_lock_row(package, name, import, target, vendored,
                                             LockRowSource::Vendored));
            if (rows.back().options_unchecked && !locked) {
                std::cerr << "warning: [c-import." << name
                          << "] was vendored before the options check; its [c-import] options "
                             "are not checked (re-run "
                          << crux::invoked_brand_cli() << " bind-c --vendor)\n";
            }
            if (const auto& stale = rows.back().stale; !stale.empty() && !locked) {
                // D-CI1-1: no libclang on this path (D792), so nothing is regenerated; the build
                // keeps the vendored output and the lock its vendored digest, and says so.
                std::cerr << "warning: [c-import." << name
                          << (stale == "options" ? "] its [c-import] options changed"
                                                 : "] a header changed")
                          << " since it was vendored; the build uses vendor/c-import as it is (run "
                          << crux::invoked_brand_cli() << " bind-c --vendor)\n";
            }
            continue;
        }
        const auto output = cp::c_import_output(package.root, import);
        // Every directory down to the output, the output and its manifest: none may be a link
        // (a planted link would redirect bind-c's writes outside the cache).
        for (const auto& written : {output, crux::bind_c::manifest_path(output)}) {
            crux::require_no_links(package.root, written.lexically_relative(package.root),
                                   "c-import cache path");
        }
        fs::create_directories(output.parent_path());
        auto arguments = c_import_arguments(package, import, target, output);
        crux::internal_race_hook("CRUX_INTERNAL_C_IMPORT_RACE");
        std::vector<char*> argv;
        argv.reserve(arguments.size());
        for (auto& argument : arguments) {
            argv.push_back(argument.data());
        }
        auto* const saved = std::cout.rdbuf(std::cerr.rdbuf());
        int code = 1;
        try {
            code = crux::bind_c::run_bind_c(static_cast<int>(argv.size()), argv.data());
        } catch (...) {
            std::cout.rdbuf(saved);
            throw;
        }
        std::cout.rdbuf(saved);
        if (code != 0) {
            throw cp::Error("PKG0001", "[c-import." + name + "] bind-c failed (see above)");
        }
        if (declared) {
            rows.push_back(
                c_import_lock_row(package, name, import, target, output, LockRowSource::Generated));
        }
        if (declared && vendor) {
            // D792: the output and its manifest (lock row inputs) are committed under
            // vendor/c-import; no link anywhere from the package root down to them.
            const auto vendored = cp::c_import_vendored(package.root, import);
            for (const auto& written : {vendored, crux::bind_c::manifest_path(vendored)}) {
                crux::require_no_links(package.root, written.lexically_relative(package.root),
                                       "c-import vendor path");
            }
            fs::create_directories(vendored.parent_path());
            fs::copy_file(output, vendored, fs::copy_options::overwrite_existing);
            fs::copy_file(crux::bind_c::manifest_path(output),
                          crux::bind_c::manifest_path(vendored),
                          fs::copy_options::overwrite_existing);
            std::cerr << "bind-c: vendored [c-import." << name << "] into "
                      << vendored.lexically_relative(package.root).generic_string() << "\n";
        }
    }
    cp::record_c_import_lock(package.root, package, target.name, rows, locked, extra_known_names);
}
// CI.1: `check --locked` (and the other commands that never run bind-c) still holds each
// declared table to its crux.lock row: the row is built from what they read (vendor/c-import, or
// the build cache, as attach_c_imports picks) plus the headers on disk now. A table not
// generated yet is left to attach_c_imports (PKG0002 "run build").
void check_c_import_lock(const cp::Package& package, const crux::TargetDescription& target,
                         const std::set<std::string>& extra_known_names = {}) {
    if (package.c_imports.empty()) {
        return;
    }
    std::vector<cp::CImportLock> rows;
    for (const auto& [name, import] : package.c_imports) {
        const bool vendored = cp::c_import_is_vendored(package.root, import);
        const auto output = vendored ? cp::c_import_vendored(package.root, import)
                                     : cp::c_import_output(package.root, import);
        std::error_code error;
        if (!fs::is_regular_file(output, error)) {
            continue;
        }
        rows.push_back(
            c_import_lock_row(package, name, import, target, output,
                              vendored ? LockRowSource::Vendored : LockRowSource::Cached));
    }
    cp::record_c_import_lock(package.root, package, target.name, rows, true, extra_known_names);
}

// G0.3 Phase 2A: [c-interop], vendor-stage auto-discovery, source pre-scan (`import c` /
// `@import_c`),
// `.agni/cimport/` caching, and linker flags.
struct ScannedCImportSite {
    std::string header_spec;
    std::string alias;
    fs::path caller_dir;
};

// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct CInteropPrepared {
    std::vector<cp::CImport> entry_c_imports;
    std::map<std::string, std::vector<cp::CImport>> per_pkg_c_imports;
    std::vector<std::string> link_libraries;
    std::vector<fs::path> link_archives;
    std::vector<cp::CImportLock> lock_rows;
    std::set<std::string> lock_names;
};

fs::path try_discover_project_root(const fs::path& manifest) {
    try {
        return cp::discover(manifest);
    } catch (const std::exception&) {
        return {};
    }
}

bool write_file_if_changed(const fs::path& dst, std::string_view content) {
    std::error_code ec;
    if (fs::is_regular_file(dst, ec)) {
        const auto existing = crux::read_bounded(dst, size_t{64} * 1024 * 1024);
        if (existing.status == crux::BoundedRead::Ok && existing.text == content) {
            return false;
        }
    }
    if (!dst.parent_path().empty()) {
        fs::create_directories(dst.parent_path());
    }
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw cp::Error("PKG0003", "cannot write " + dst.string());
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    if (!out) {
        throw cp::Error("PKG0003", "failed writing " + dst.string());
    }
    return true;
}

bool valid_cx_ident_char(char c, bool first) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
           (!first && c >= '0' && c <= '9');
}

// G0.3 Phase 2B: scan `.agni` / `.cx` sources via compiler lexer + decl-only parser +
// `select_target` so comments, escapes, multiline syntax, reserved-keyword checks, and
// `@target`/`@build` conditions match `agnic` identically without staging/rewriting files on disk.
void scan_cx_c_imports(const fs::path& cx_file, std::string_view text,
                       const crux::BuildConfig& build_cfg,
                       std::vector<ScannedCImportSite>& out_sites) {
    if (text.find("import") == std::string_view::npos &&
        text.find("@import_c") == std::string_view::npos) {
        return;
    }
    crux::Source src{cx_file.generic_string(), std::string(text), {}};
    crux::Module mod;
    try {
        auto tokens = crux::lex(src);
        mod = crux::parse_decl_only(src, tokens);
        std::vector<crux::Span> inactive;
        crux::select_target(src, mod, build_cfg, inactive);
    } catch (const crux::Stop&) {
        return;
    }
    const fs::path caller_dir = cx_file.parent_path();
    for (const auto& imp : mod.imports) {
        if (!imp.c_header.empty()) {
            out_sites.push_back({imp.c_header, imp.alias, caller_dir});
        }
    }
}

struct StagedTestProgram {
    std::string staged_source;
};

// Analyze a standalone `tests/*.cx` program and, if compatible with single-binary test bundling,
// rewrite it into a self-contained module `p<bundle_slot>` exposing
// `pub fn __agni_prog_main_<bundle_slot>(): i32`. Returns nullopt for any file that uses
// unmangled C exports/externs, `@link`, `import c`, `@build::embed_*`, package-local module
// imports, or non-standard `main` signatures so the caller falls back transparently to a
// per-program binary.
std::optional<StagedTestProgram>
stage_test_program_for_bundle(const fs::path& file, size_t bundle_slot,
                              const crux::BuildConfig& cfg, const std::string& import_alias,
                              bool valid_import_alias,
                              const std::map<std::string, std::string>& dependencies) {
    const auto read = crux::read_bounded(file, size_t{16} * 1024 * 1024);
    if (read.status != crux::BoundedRead::Ok) {
        return std::nullopt;
    }
    const std::string& text = read.text;
    if (text.find("embed_bytes") != std::string::npos ||
        text.find("embed_text") != std::string::npos) {
        return std::nullopt;
    }
    crux::Source src{file.generic_string(), text, {}};
    std::vector<crux::Token> tokens;
    crux::Module mod;
    std::vector<crux::Span> inactive;
    try {
        tokens = crux::lex(src);
        mod = crux::parse_decl_only(src, tokens);
        crux::select_target(src, mod, cfg, inactive);
    } catch (const crux::Stop&) {
        return std::nullopt;
    }

    auto has_link_annotation = [](const std::vector<crux::BuiltinAnnotation>& anns) {
        for (const auto& ann : anns) {
            if (ann.space == "link") {
                return true;
            }
        }
        return false;
    };

    for (const auto& g : mod.globals) {
        if (g.c_extern || has_link_annotation(g.annotations)) {
            return std::nullopt;
        }
    }

    for (const auto& imp : mod.imports) {
        if (!imp.c_header.empty()) {
            return std::nullopt;
        }
        const size_t sep = imp.path.find_first_of(".:");
        const std::string root_seg = sep == std::string::npos ? imp.path : imp.path.substr(0, sep);
        const bool allowed = root_seg == "std" ||
                             (valid_import_alias && root_seg == import_alias) ||
                             dependencies.contains(root_seg);
        if (!allowed) {
            return std::nullopt;
        }
    }

    const crux::Function* failing_main_fn = nullptr;
    const crux::Function* plain_main_fn = nullptr;
    size_t failing_main_count = 0;
    size_t plain_main_count = 0;
    for (const auto& fn : mod.functions) {
        if (fn.c_abi == crux::Function::CAbi::Export || fn.c_abi == crux::Function::CAbi::Extern ||
            has_link_annotation(fn.annotations)) {
            return std::nullopt;
        }
        if (fn.receiver || fn.method_type) {
            continue;
        }
        if (fn.name == "$main") {
            failing_main_fn = &fn;
            ++failing_main_count;
        } else if (fn.name == "main") {
            plain_main_fn = &fn;
            ++plain_main_count;
        }
    }

    bool is_failing = false;
    bool is_void_result = false;
    if (failing_main_count == 1) {
        const auto& fn = *failing_main_fn;
        if (fn.result.form != crux::Type::Result || !fn.result.element || !fn.parameters.empty() ||
            !fn.generics.empty() || fn.async_function || fn.unsafe_function ||
            fn.c_abi != crux::Function::CAbi::None || fn.never_result) {
            return std::nullopt;
        }
        const auto& elem = *fn.result.element;
        if (elem.form == crux::Type::Named && elem.name == "void") {
            is_void_result = true;
        } else if (elem.form == crux::Type::Named && elem.name == "i32") {
            is_void_result = false;
        } else {
            return std::nullopt;
        }
        is_failing = true;
    } else if (failing_main_count == 0 && plain_main_count == 1) {
        const auto& fn = *plain_main_fn;
        if (!fn.parameters.empty() || !fn.generics.empty() || fn.async_function ||
            fn.unsafe_function || fn.c_abi != crux::Function::CAbi::None || fn.never_result) {
            return std::nullopt;
        }
        if (fn.result.form == crux::Type::Named && fn.result.name == "void") {
            is_void_result = true;
        } else if (fn.result.form == crux::Type::Named && fn.result.name == "i32") {
            is_void_result = false;
        } else {
            return std::nullopt;
        }
        is_failing = false;
    } else {
        return std::nullopt;
    }

    auto in_inactive = [&](size_t offset) {
        for (const auto& sp : inactive) {
            if (offset >= sp.start && offset < sp.end) {
                return true;
            }
        }
        return false;
    };

    std::optional<crux::Span> module_decl_span;
    std::string orig_module_name;
    std::optional<crux::Span> main_name_span;
    size_t main_token_hits = 0;
    int brace_depth = 0;
    for (size_t i = 0; i < tokens.size(); ++i) {
        const auto& tok = tokens[i];
        if (tok.kind == crux::Token::Symbol) {
            if (tok.text == "{") {
                ++brace_depth;
            } else if (tok.text == "}") {
                if (brace_depth > 0) {
                    --brace_depth;
                }
            }
            continue;
        }
        if (brace_depth != 0 || in_inactive(tok.span.start)) {
            continue;
        }
        if (!module_decl_span && tok.kind == crux::Token::Word && tok.text == "module") {
            for (size_t j = i + 1; j < tokens.size(); ++j) {
                if (tokens[j].kind == crux::Token::Symbol && tokens[j].text == ";") {
                    module_decl_span = crux::Span{tok.span.start, tokens[j].span.end};
                    if (j == i + 2 && tokens[i + 1].kind == crux::Token::Word) {
                        orig_module_name = tokens[i + 1].text;
                    }
                    i = j;
                    break;
                }
            }
            continue;
        }
        if (tok.kind == crux::Token::Word && tok.text == "fn" && i + 2 < tokens.size() &&
            tokens[i + 1].kind == crux::Token::Word && tokens[i + 1].text == "main" &&
            tokens[i + 2].kind == crux::Token::Symbol && tokens[i + 2].text == "(") {
            main_name_span = tokens[i + 1].span;
            ++main_token_hits;
        }
    }
    if (main_token_hits != 1 || !main_name_span || main_name_span->start > text.size() ||
        main_name_span->end > text.size() || main_name_span->start >= main_name_span->end) {
        return std::nullopt;
    }

    const std::string slot_str = std::to_string(bundle_slot);
    const std::string staged_mod_name = "p" + slot_str;
    std::string mod_header = "module " + staged_mod_name + ";";
    if (is_failing) {
        mod_header += " import std::io as __agni_bundle_io;";
    }

    struct ByteEdit {
        size_t start;
        size_t end;
        std::string replacement;
    };
    std::vector<ByteEdit> edits;
    if (module_decl_span) {
        edits.push_back({module_decl_span->start, module_decl_span->end, mod_header});
    } else {
        edits.push_back({0, 0, mod_header + "\n"});
    }
    edits.push_back({main_name_span->start, main_name_span->end, "__agni_orig_main_" + slot_str});

    // If the file declared `module <orig>;` (single identifier != "main") and self-qualifies
    // annotations or items as `@<orig>::...` / `<orig>::...`, rewrite `<orig>` -> `p<slot>`.
    bool orig_shadowed_by_import = false;
    if (!orig_module_name.empty() && orig_module_name != "main") {
        for (const auto& imp : mod.imports) {
            if (imp.alias == orig_module_name || imp.path == orig_module_name) {
                orig_shadowed_by_import = true;
                break;
            }
        }
    }
    if (!orig_module_name.empty() && orig_module_name != "main" && !orig_shadowed_by_import) {
        for (size_t i = 0; i + 1 < tokens.size(); ++i) {
            const auto& tok = tokens[i];
            if (tok.kind != crux::Token::Word || tok.text != orig_module_name ||
                in_inactive(tok.span.start)) {
                continue;
            }
            if (module_decl_span && tok.span.start >= module_decl_span->start &&
                tok.span.end <= module_decl_span->end) {
                continue;
            }
            if (tokens[i + 1].kind == crux::Token::Symbol && tokens[i + 1].text == "::") {
                const bool preceded_by_sep =
                    i > 0 && tokens[i - 1].kind == crux::Token::Symbol &&
                    (tokens[i - 1].text == "::" || tokens[i - 1].text == ".");
                if (!preceded_by_sep) {
                    edits.push_back({tok.span.start, tok.span.end, staged_mod_name});
                }
            }
        }
    }

    std::sort(edits.begin(), edits.end(),
              [](const ByteEdit& a, const ByteEdit& b) { return a.start < b.start; });
    for (size_t i = 1; i < edits.size(); ++i) {
        if (edits[i].start < edits[i - 1].end) {
            return std::nullopt;
        }
    }

    std::string out;
    out.reserve(text.size() + 320);
    size_t cursor = 0;
    for (const auto& edit : edits) {
        if (edit.start > text.size() || edit.end > text.size() || edit.start < cursor) {
            return std::nullopt;
        }
        out.append(text, cursor, edit.start - cursor);
        out.append(edit.replacement);
        cursor = edit.end;
    }
    out.append(text, cursor, text.size() - cursor);

    out.append("\npub fn __agni_prog_main_" + slot_str + "(): i32 {\n");
    if (is_failing) {
        out.append("    match __agni_orig_main_" + slot_str + "() {\n");
        if (is_void_result) {
            out.append("        ok() => { return 0; },\n");
        } else {
            out.append("        ok(code) => { return code; },\n");
        }
        out.append("        err(e) => {\n");
        out.append("            discard __agni_bundle_io::eprintln($\"error: {e}\");\n");
        out.append("            return 1;\n");
        out.append("        },\n");
        out.append("    }\n");
    } else if (is_void_result) {
        out.append("    __agni_orig_main_" + slot_str + "();\n");
        out.append("    return 0;\n");
    } else {
        out.append("    return __agni_orig_main_" + slot_str + "();\n");
    }
    out.append("}\n");

    return StagedTestProgram{std::move(out)};
}

std::vector<fs::path> discover_vendor_stage_includes(const fs::path& pkg_root,
                                                     const fs::path& exe_dir) {
    std::vector<fs::path> stage_roots;
    std::error_code ec;
    auto push_stage = [&](const fs::path& p) {
        if (p.empty() || fs::is_symlink(p, ec) || !fs::is_directory(p, ec)) {
            return;
        }
        const fs::path canon = crux::bind_c::canonical_confined_path(p);
        if (!canon.empty() &&
            std::find(stage_roots.begin(), stage_roots.end(), canon) == stage_roots.end()) {
            stage_roots.push_back(canon);
        }
    };
    push_stage(pkg_root / "vendor-stage");
    if (!exe_dir.empty()) {
        push_stage(exe_dir / "vendor-stage");
        push_stage(exe_dir.parent_path() / "lib" / "crux" / "vendor");
    }
    if (const auto env_stage = crux::agni_env("VENDOR_STAGE"); env_stage && !env_stage->empty()) {
        push_stage(fs::path(*env_stage));
    }
    std::vector<fs::path> result;
    for (const fs::path& stage : stage_roots) {
        std::vector<fs::path> lib_dirs;
        for (fs::directory_iterator it(stage, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->is_symlink(ec) || !it->is_directory(ec)) {
                continue;
            }
            const fs::path inc = it->path() / "include";
            if (fs::is_symlink(inc, ec) || !fs::is_directory(inc, ec)) {
                continue;
            }
            const fs::path canon_inc = crux::bind_c::canonical_confined_path(inc);
            if (!canon_inc.empty() && crux::bind_c::path_within_root(canon_inc, stage)) {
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

std::vector<fs::path> collect_pkg_c_source_include_dirs(const cp::Package& pkg) {
    std::vector<fs::path> out;
    std::error_code ec;
    const fs::path canon_pkg = crux::bind_c::canonical_confined_path(pkg.root);
    auto push_unique = [&](const fs::path& dir) {
        const fs::path canon = crux::bind_c::canonical_confined_path(dir);
        if (!canon.empty() && fs::is_directory(canon, ec) &&
            std::find(out.begin(), out.end(), canon) == out.end()) {
            out.push_back(canon);
        }
    };
    for (const auto& [unused_name, cs] : pkg.c_sources) {
        (void)unused_name;
        if (!cs.path.empty()) {
            crux::require_no_links(pkg.root, cs.path, "c-source path");
        }
        const fs::path base = cs.path.empty() ? pkg.root : (pkg.root / cs.path);
        const fs::path canon_base = crux::bind_c::canonical_confined_path(base);
        if (!crux::bind_c::path_within_root(canon_base, canon_pkg)) {
            continue;
        }
        for (const auto& inc : cs.includes) {
            crux::require_no_links(canon_base, inc, "c-source include");
            const fs::path cand = crux::bind_c::canonical_confined_path(canon_base / inc);
            if (crux::bind_c::path_within_root(cand, canon_base)) {
                push_unique(cand);
            }
        }
        for (const auto& hdr : cs.headers) {
            crux::require_no_links(canon_base, hdr, "c-source header");
            const fs::path cand = crux::bind_c::canonical_confined_path(canon_base / hdr);
            if (crux::bind_c::path_within_root(cand, canon_base) && fs::is_regular_file(cand, ec)) {
                push_unique(cand.parent_path());
            }
        }
    }
    return out;
}

cp::CInteropConfig merge_c_interop_config(const cp::CInteropConfig& base,
                                          const cp::CInteropConfig* over, bool override_lists) {
    cp::CInteropConfig out = base;
    if (!over) {
        return out;
    }
    auto append_unique = [](std::vector<std::string>& dst, const std::vector<std::string>& src) {
        for (const auto& item : src) {
            if (std::find(dst.begin(), dst.end(), item) == dst.end()) {
                dst.push_back(item);
            }
        }
    };
    append_unique(out.include_dirs, over->include_dirs);
    append_unique(out.system_includes, over->system_includes);
    append_unique(out.defines, over->defines);
    append_unique(out.library_dirs, over->library_dirs);
    if (!over->libs.empty()) {
        if (override_lists) {
            out.libs = over->libs;
        } else {
            append_unique(out.libs, over->libs);
        }
    }
    if (!over->pkg_config.empty()) {
        if (override_lists) {
            out.pkg_config = over->pkg_config;
        } else {
            append_unique(out.pkg_config, over->pkg_config);
        }
    }
    for (const auto& [ak, hv] : over->headers) {
        out.headers[ak] = hv;
    }
    if (!over->header.empty()) {
        out.header = over->header;
    }
    if (!over->module.empty()) {
        out.module = over->module;
    }
    if (!over->overlay.empty()) {
        out.overlay = over->overlay;
    }
    if (over->clang_builtins.has_value()) {
        out.clang_builtins = over->clang_builtins;
    }
    if (!over->strip_prefix.empty()) {
        out.strip_prefix = over->strip_prefix;
    }
    if (!over->dylib_table.empty()) {
        out.dylib_table = over->dylib_table;
    }
    return out;
}

cp::CImportLock c_interop_lock_row(const std::string& lock_name, const fs::path& pkg_root,
                                   const crux::TargetDescription& target,
                                   const std::vector<fs::path>& roots,
                                   const crux::bind_c::Manifest& manifest,
                                   const fs::path& cx_path) {
    std::string recorded;
    std::set<std::string> seen;
    const auto append = [](std::string& into, const std::string& spelled, std::string_view digest) {
        into += std::to_string(spelled.size());
        into += ':';
        into += spelled;
        into += '=';
        into += digest;
        into += '\n';
    };
    for (const auto& input : manifest.inputs) {
        if (input.root >= roots.size()) {
            continue;
        }
        const fs::path file = roots[input.root] / input.path;
        const fs::path relative = file.lexically_relative(pkg_root);
        if (relative.empty() || *relative.begin() == "..") {
            continue;
        }
        const std::string spelled = relative.generic_string();
        if (!seen.insert(spelled).second) {
            continue;
        }
        append(recorded, spelled, input.digest);
    }
    const auto bytes = crux::read_bounded(cx_path, crux::bind_c::manifest_max_bytes);
    if (bytes.status != crux::BoundedRead::Ok) {
        throw cp::Error("PKG0001",
                        "[c-interop] cached module unreadable or too large: " + cx_path.string());
    }
    return cp::CImportLock{
        lock_name,
        target.name,
        crux::hash_hex(recorded),
        crux::bind_c::text_digest(bytes.text),
        manifest.generator,
        "",
    };
}

std::string sanitize_pkg_id_for_dir(std::string_view id) {
    std::string out;
    out.reserve(id.size());
    for (char c : id) {
        out.push_back(valid_cx_ident_char(c, false) || c == '-' ? c : '_');
    }
    return out;
}

CInteropPrepared prepare_c_interops(cp::Graph& graph, const crux::TargetDescription& target,
                                    const cp::FeatureSets& feature_sets,
                                    const std::vector<std::string>& profile_chain,
                                    const fs::path& root, const fs::path& exe_dir,
                                    const std::vector<fs::path>& test_files, bool allow_generate,
                                    bool locked, bool vendor, bool test_command) {
    CInteropPrepared out;
    const auto& entry_pkg = graph.packages.at(graph.entry);
    const std::string state_dir = cp::state_dir_name(root);
    const fs::path cache_dir = root / state_dir / "cimport";
    // Verify state_dir & `.agni/cimport` hold no planted links BEFORE any write.
    crux::require_no_links(root, fs::path(state_dir), "state directory");
    if (fs::exists(cache_dir)) {
        crux::require_no_links(root, fs::path(state_dir) / "cimport", "cimport cache directory");
    }
    // Only root package gets vendor-stage and root [c-source] include auto-discovery.
    const auto root_cs_include_dirs = collect_pkg_c_source_include_dirs(entry_pkg);
    const auto vendor_stage_dirs = discover_vendor_stage_includes(root, exe_dir);

    auto push_link_lib = [&](const std::string& lib) {
        if (!crux::bind_c::valid_link_lib_name(lib)) {
            throw cp::Error("PKG0001", "[c-interop] invalid library name");
        }
        if (std::find(out.link_libraries.begin(), out.link_libraries.end(), lib) ==
            out.link_libraries.end()) {
            out.link_libraries.push_back(lib);
        }
    };
    auto push_link_archive = [&](const fs::path& arch) {
        if (std::find(out.link_archives.begin(), out.link_archives.end(), arch) ==
            out.link_archives.end()) {
            out.link_archives.push_back(arch);
        }
    };

    const bool windows = std::string_view(target.os) == "windows";
    // Order root package first, then dependencies deterministically by id.
    std::vector<std::string> pkg_ids{graph.entry};
    for (const auto& [id, unused_pkg] : graph.packages) {
        (void)unused_pkg;
        if (id != graph.entry) {
            pkg_ids.push_back(id);
        }
    }

    for (const std::string& pkg_id : pkg_ids) {
        auto& pkg = graph.packages.at(pkg_id);
        const bool is_root = (pkg_id == graph.entry);

        const cp::CInteropConfig* target_over = nullptr;
        if (const auto tit = pkg.c_interop.targets.find(target.name);
            tit != pkg.c_interop.targets.end()) {
            target_over = &tit->second;
        }
        const cp::CInteropConfig eff =
            merge_c_interop_config(pkg.c_interop.base, target_over, true);

        // Enforce root-only pkg_config even if declared via target override.
        if (!is_root && !eff.pkg_config.empty()) {
            throw cp::Error("PKG0001",
                            "package " + pkg.name +
                                " [c-interop]: pkg_config is restricted to root package");
        }

        // Resolve package include_dirs, system_includes, library_dirs, overlay.
        // Only the resolved include/system-include subpaths are added to --confine (never full
        // ${ENV} roots, and never library_dirs or overlay).
        auto resolve_paths_for_cfg =
            [&](const cp::CInteropConfig& cfg, std::vector<fs::path>& inc_confine_out,
                std::vector<fs::path>& inc_out, std::vector<fs::path>& sys_inc_out,
                std::vector<fs::path>& lib_dirs_out, std::optional<fs::path>& overlay_out) {
                auto push_confine_subpath = [&](const fs::path& sub) {
                    const fs::path canon = crux::bind_c::canonical_confined_path(sub);
                    if (!canon.empty() && std::find(inc_confine_out.begin(), inc_confine_out.end(),
                                                    canon) == inc_confine_out.end()) {
                        inc_confine_out.push_back(canon);
                    }
                };
                std::string rerr;
                for (const auto& raw : cfg.include_dirs) {
                    const auto resolved =
                        crux::bind_c::resolve_interop_path(pkg.root, raw, is_root, rerr, nullptr);
                    if (!resolved) {
                        throw cp::Error("PKG0001", "package " + pkg.name + " [c-interop]: " + rerr);
                    }
                    push_confine_subpath(*resolved);
                    inc_out.push_back(*resolved);
                }
                for (const auto& raw : cfg.system_includes) {
                    const auto resolved =
                        crux::bind_c::resolve_interop_path(pkg.root, raw, is_root, rerr, nullptr);
                    if (!resolved) {
                        throw cp::Error("PKG0001", "package " + pkg.name + " [c-interop]: " + rerr);
                    }
                    push_confine_subpath(*resolved);
                    sys_inc_out.push_back(*resolved);
                }
                for (const auto& raw : cfg.library_dirs) {
                    const auto resolved =
                        crux::bind_c::resolve_interop_path(pkg.root, raw, is_root, rerr, nullptr);
                    if (!resolved) {
                        throw cp::Error("PKG0001", "package " + pkg.name + " [c-interop]: " + rerr);
                    }
                    lib_dirs_out.push_back(*resolved);
                }
                if (!cfg.overlay.empty()) {
                    const auto resolved = crux::bind_c::resolve_interop_path(
                        pkg.root, cfg.overlay, is_root, rerr, nullptr);
                    if (!resolved) {
                        throw cp::Error("PKG0001", "package " + pkg.name + " [c-interop]: " + rerr);
                    }
                    overlay_out = *resolved;
                }
            };

        auto resolve_links_for_cfg = [&](const cp::CInteropConfig& cfg,
                                         const std::vector<fs::path>& resolved_lib_dirs) {
            if (!is_root && !cfg.pkg_config.empty()) {
                throw cp::Error("PKG0001", "package " + pkg.name +
                                               " [c-interop]: pkg_config is restricted to root "
                                               "package");
            }
            std::vector<std::string> eff_libs = cfg.libs;
            std::vector<fs::path> eff_lib_dirs = resolved_lib_dirs;
            if (!cfg.pkg_config.empty()) {
                std::string perr;
                const auto pkg_cfg =
                    crux::bind_c::resolve_pkg_config(cfg.pkg_config, is_root, "", 30000, perr);
                if (!pkg_cfg) {
                    throw cp::Error("PKG0001", "package " + pkg.name + " [c-interop]: " + perr);
                }
                for (const auto& ld : pkg_cfg->library_dirs) {
                    eff_lib_dirs.emplace_back(ld);
                }
                for (const auto& lb : pkg_cfg->libs) {
                    if (std::find(eff_libs.begin(), eff_libs.end(), lb) == eff_libs.end()) {
                        eff_libs.push_back(lb);
                    }
                }
            }
            for (const auto& lib_name : eff_libs) {
                if (!crux::valid_link_library(lib_name) ||
                    lib_name.find("..") != std::string::npos) {
                    throw cp::Error("PKG0001", "package " + pkg.name + " [c-interop] invalid lib");
                }
                std::optional<fs::path> static_arch;
                std::error_code ec;
                for (const auto& ldir : eff_lib_dirs) {
                    const fs::path canon_ldir = crux::bind_c::canonical_confined_path(ldir);
                    const fs::path cand =
                        ldir / (windows ? (lib_name + ".lib") : ("lib" + lib_name + ".a"));
                    if (fs::is_symlink(cand, ec)) {
                        throw cp::Error("PKG0001", "package " + pkg.name +
                                                       " [c-interop] symlinked library disallowed");
                    }
                    if (fs::is_regular_file(cand, ec)) {
                        const fs::path canon_cand = crux::bind_c::canonical_confined_path(cand);
                        if (!crux::bind_c::path_within_root(canon_cand, canon_ldir)) {
                            throw cp::Error("PKG0001",
                                            "package " + pkg.name +
                                                " [c-interop] library escapes library_dirs");
                        }
                        static_arch = canon_cand;
                        break;
                    }
                }
                if (static_arch) {
                    push_link_archive(*static_arch);
                } else {
                    push_link_lib(lib_name);
                }
            }
        };

        std::vector<fs::path> base_inc_confine, base_incs, base_sys_incs, base_lib_dirs;
        std::optional<fs::path> base_overlay;
        if (pkg.c_interop.present) {
            resolve_paths_for_cfg(eff, base_inc_confine, base_incs, base_sys_incs, base_lib_dirs,
                                  base_overlay);
            resolve_links_for_cfg(eff, base_lib_dirs);
        }

        // Scan `.cx` sources of this package (plus pkg.entry if outside source_root and
        // tests/*.cx on root) using compiler lex+parse+select_target.
        crux::BuildConfig pkg_build_cfg;
        pkg_build_cfg.target = &target;
        pkg_build_cfg.profiles =
            profile_chain.empty() ? std::vector<std::string>{"dev"} : profile_chain;
        pkg_build_cfg.features_declared = true;
        pkg_build_cfg.test_build = is_root && test_command;
        for (const auto& [fname, unused_deps] : pkg.features) {
            (void)unused_deps;
            pkg_build_cfg.declared_features.push_back(fname);
        }
        if (const auto fit = feature_sets.find(pkg_id); fit != feature_sets.end()) {
            pkg_build_cfg.features.assign(fit->second.begin(), fit->second.end());
        }

        std::vector<ScannedCImportSite> scanned_sites;
        std::set<fs::path> scanned_paths;
        auto scan_file = [&](const fs::path& cx_file, const crux::BuildConfig& cfg) {
            std::error_code cec;
            const fs::path norm = fs::weakly_canonical(cx_file, cec);
            const fs::path& key = norm.empty() ? cx_file : norm;
            if (!scanned_paths.insert(key).second) {
                return;
            }
            const auto read = crux::read_bounded(cx_file, size_t{16} * 1024 * 1024);
            if (read.status != crux::BoundedRead::Ok) {
                return;
            }
            scan_cx_c_imports(cx_file, read.text, cfg, scanned_sites);
        };
        if (!pkg.source_root.empty() && fs::is_directory(pkg.source_root)) {
            for (const auto& src_file : cp::module_sources(pkg)) {
                scan_file(src_file, pkg_build_cfg);
            }
        }
        if (!pkg.entry.empty() && fs::is_regular_file(pkg.entry)) {
            scan_file(pkg.entry, pkg_build_cfg);
        }
        if (is_root) {
            crux::BuildConfig test_cfg = pkg_build_cfg;
            test_cfg.test_build = true;
            for (const auto& tf : test_files) {
                scan_file(tf, test_cfg);
            }
        }

        // Collect all C header bindings required by this package:
        // 1) [c-interop] headers = ...
        // 2) [c-interop.<subname>] sub-tables
        // 3) Scanned source `import c` / `@import_c` declarations
        const auto pkg_cs_include_dirs =
            is_root ? root_cs_include_dirs : collect_pkg_c_source_include_dirs(pkg);
        // NOLINTNEXTLINE(bugprone-exception-escape): CInteropConfig move allocates on MSVC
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
        std::vector<BindingJob> jobs;
        std::map<std::string, size_t> by_module;

        auto add_job = [&](BindingJob job) {
            const std::string key = job.module;
            if (const auto found = by_module.find(key); found != by_module.end()) {
                const auto& prev = jobs[found->second];
                const bool same_resolved =
                    !prev.resolved_header.empty() && !job.resolved_header.empty()
                        ? (prev.resolved_header == job.resolved_header)
                        : (prev.header_spec == job.header_spec &&
                           prev.caller_dir == job.caller_dir);
                if (!same_resolved || prev.cfg.defines != job.cfg.defines ||
                    prev.cfg.strip_prefix != job.cfg.strip_prefix ||
                    prev.cfg.dylib_table != job.cfg.dylib_table || prev.overlay != job.overlay) {
                    throw cp::Error("PKG0001", "conflicting C import bindings for module '" + key +
                                                   "' in package " + pkg.name);
                }
                return;
            }
            if (is_root && pkg.c_imports.contains(job.alias)) {
                throw cp::Error("PKG0001", "[c-interop] module '" + job.module +
                                               "' duplicates existing [c-import." + job.alias +
                                               "]");
            }
            by_module.emplace(key, jobs.size());
            jobs.push_back(std::move(job));
        };

        auto make_job = [&](const std::string& alias, const std::string& module_path,
                            const std::string& header_spec, const fs::path& caller_dir,
                            const cp::CInteropConfig& cfg) {
            BindingJob job;
            job.alias = alias;
            job.module = module_path;
            job.header_spec = header_spec;
            job.caller_dir = crux::bind_c::canonical_confined_path(caller_dir);
            job.cfg = cfg;
            std::vector<fs::path> lib_dirs_unused;
            resolve_paths_for_cfg(cfg, job.inc_confine, job.inc_dirs, job.sys_dirs, lib_dirs_unused,
                                  job.overlay);
            // Append package `[c-source]` include dirs, and root `vendor-stage/<lib>/include`.
            for (const auto& d : pkg_cs_include_dirs) {
                if (std::find(job.inc_dirs.begin(), job.inc_dirs.end(), d) == job.inc_dirs.end()) {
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
            // Resolve canonical header path so identical imports from different subdirs/tests
            // deduplicate cleanly.
            {
                std::string herr;
                if (const auto spec = crux::bind_c::validate_header_spec(header_spec, herr)) {
                    std::vector<fs::path> search_roots;
                    if (spec->is_angled_system) {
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
                        const fs::path csr = crux::bind_c::canonical_confined_path(sr);
                        const fs::path cand =
                            crux::bind_c::canonical_confined_path(csr / fs::path(spec->inner_path));
                        if (crux::bind_c::path_within_root(cand, csr) &&
                            fs::is_regular_file(cand, rec)) {
                            job.resolved_header = cand;
                            break;
                        }
                    }
                }
            }
            job.lock_name = (is_root ? std::string("cinterop_")
                                     : ("cinterop_" + sanitize_pkg_id_for_dir(pkg_id) + "_")) +
                            alias;
            return job;
        };

        for (const auto& [alias, spec] : eff.headers) {
            add_job(make_job(alias, "c::" + alias, spec, pkg.root, eff));
        }
        for (const auto& [subname, subcfg] : pkg.c_interop.named) {
            const cp::CInteropConfig* sub_t = nullptr;
            if (const auto nt = pkg.c_interop.named_targets.find(subname);
                nt != pkg.c_interop.named_targets.end()) {
                if (const auto tit = nt->second.find(target.name); tit != nt->second.end()) {
                    sub_t = &tit->second;
                }
            }
            const cp::CInteropConfig merged_sub =
                merge_c_interop_config(merge_c_interop_config(eff, &subcfg, true), sub_t, true);
            if (!is_root && !merged_sub.pkg_config.empty()) {
                throw cp::Error("PKG0001", "package " + pkg.name + " [c-interop." + subname +
                                               "]: pkg_config is restricted to root package");
            }
            // Resolve and push links declared inside `[c-interop.<subname>]` / its target override.
            {
                std::vector<fs::path> sub_confine, sub_inc, sub_sys, sub_lib_dirs;
                std::optional<fs::path> sub_overlay;
                resolve_paths_for_cfg(merged_sub, sub_confine, sub_inc, sub_sys, sub_lib_dirs,
                                      sub_overlay);
                cp::CInteropConfig sub_link_only;
                sub_link_only.libs = sub_t && !sub_t->libs.empty() ? sub_t->libs : subcfg.libs;
                sub_link_only.pkg_config =
                    sub_t && !sub_t->pkg_config.empty() ? sub_t->pkg_config : subcfg.pkg_config;
                if (!sub_link_only.libs.empty() || !sub_link_only.pkg_config.empty()) {
                    resolve_links_for_cfg(sub_link_only, sub_lib_dirs);
                }
            }
            if (!merged_sub.header.empty()) {
                const std::string mod =
                    merged_sub.module.empty() ? ("c::" + subname) : merged_sub.module;
                add_job(make_job(subname, mod, merged_sub.header, pkg.root, merged_sub));
            }
            std::map<std::string, std::string> sub_headers = subcfg.headers;
            if (sub_t) {
                for (const auto& [ak, hv] : sub_t->headers) {
                    sub_headers[ak] = hv;
                }
            }
            for (const auto& [alias, spec] : sub_headers) {
                add_job(make_job(alias, "c::" + alias, spec, pkg.root, merged_sub));
            }
        }
        for (const auto& site : scanned_sites) {
            add_job(
                make_job(site.alias, "c::" + site.alias, site.header_spec, site.caller_dir, eff));
        }

        // Execute / probe bind-c cache for each job and expose module to attach_c_imports.
        for (const auto& job : jobs) {
            cp::CImport synth;
            synth.name = job.lock_name;
            synth.module = job.module;
            synth.clang_builtins = job.cfg.clang_builtins.value_or(true);
            synth.defines = job.cfg.defines;
            synth.dylib_table = job.cfg.dylib_table;

            // Construct bind-c argument list for request resolution and execution.
            std::vector<std::string> args{
                "bind-c",       "--cimport",
                "--header",     job.header_spec,
                "--module",     cp::c_import_module_declaration(synth),
                "--target",     target.name,
                "--caller-dir", job.caller_dir.string(),
                "--cache-dir",  cache_dir.string(),
            };
            if (!is_root) {
                args.emplace_back("--dependency");
            }
            args.insert(args.end(), {"--confine", pkg.root.string()});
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
            if (synth.clang_builtins) {
                args.emplace_back("--clang-builtins");
            }
            for (const auto& def : job.cfg.defines) {
                args.insert(args.end(), {"--define", def});
            }
            if (job.overlay) {
                args.insert(args.end(), {"--overlay", job.overlay->string()});
            }
            if (!job.cfg.strip_prefix.empty()) {
                args.insert(args.end(), {"--strip-prefix", job.cfg.strip_prefix});
            }
            if (!job.cfg.dylib_table.empty()) {
                args.insert(args.end(), {"--dylib-table", job.cfg.dylib_table});
            }
            for (const auto& pc : job.cfg.pkg_config) {
                args.insert(args.end(), {"--pkg-config", pc});
            }

            std::string req_err;
            const auto req = crux::bind_c::resolve_c_import_request(args, req_err);
            if (!req) {
                throw cp::Error("PKG0001", "package " + pkg.name + " [c-interop] '" +
                                               job.header_spec + "': " + req_err);
            }

            // Ensure `.agni/cimport/` has no planted symlinks before probing/writing.
            crux::require_no_links(root, fs::path(state_dir), "state directory");
            if (fs::exists(cache_dir)) {
                crux::require_no_links(root, fs::path(state_dir) / "cimport",
                                       "cimport cache directory");
            }

            const bool vendored_root = is_root && cp::c_import_is_vendored(root, synth);
            std::optional<crux::bind_c::CImportCacheHit> hit;
            if (vendored_root) {
                const auto vend_cx = cp::c_import_vendored(root, synth);
                const auto vend_man = crux::bind_c::manifest_path(vend_cx);
                std::string mwhy;
                const auto man = crux::bind_c::read_manifest(vend_man, mwhy);
                const auto cxb = crux::read_bounded(vend_cx, crux::bind_c::header_max_bytes);
                if (!man || cxb.status != crux::BoundedRead::Ok) {
                    throw cp::Error("PKG0002", "vendored [c-interop] module '" + job.module +
                                                   "' is missing or unreadable");
                }
                if (vendor) {
                    // --vendor falls through to regenerate/update vendored output below.
                } else {
                    out.lock_rows.push_back(c_interop_lock_row(job.lock_name, pkg.root, target,
                                                               req->roots, *man, vend_cx));
                    out.lock_names.insert(job.lock_name);
                    if (is_root) {
                        out.entry_c_imports.push_back(std::move(synth));
                    } else {
                        out.per_pkg_c_imports[pkg_id].push_back(std::move(synth));
                    }
                    continue;
                }
            }

            if (locked && !allow_generate) {
                hit = crux::bind_c::probe_c_import_cache(
                    req->paths, req->key_input, req->target_profile, req->module, req->roots);
                if (!hit) {
                    throw cp::Error("PKG0007",
                                    "[c-interop] binding for '" + job.header_spec +
                                        "' is missing or drifted from cached headers/lock; run " +
                                        std::string(crux::invoked_brand_cli()) +
                                        " build without --locked");
                }
            } else {
                fs::create_directories(cache_dir);
                std::vector<char*> argv;
                argv.reserve(args.size());
                for (auto& a : args) {
                    argv.push_back(a.data());
                }
                auto* const saved = std::cout.rdbuf(std::cerr.rdbuf());
                int code = 1;
                try {
                    code = crux::bind_c::run_bind_c(static_cast<int>(argv.size()), argv.data());
                } catch (...) {
                    std::cout.rdbuf(saved);
                    throw;
                }
                std::cout.rdbuf(saved);
                if (code != 0) {
                    throw cp::Error("PKG0001", "package " + pkg.name + " [c-interop] '" +
                                                   job.header_spec + "' bind-c failed");
                }
                hit = crux::bind_c::probe_c_import_cache(
                    req->paths, req->key_input, req->target_profile, req->module, req->roots);
                if (!hit) {
                    throw cp::Error("PKG0002", "package " + pkg.name +
                                                   " [c-interop] cache output "
                                                   "missing after generation");
                }
            }

            // Sync generated module into attach_c_imports layout ONLY when bytes change so
            // compiler incremental cache keeps warm timestamps.
            fs::path mod_cx;
            if (is_root) {
                mod_cx = cp::c_import_output(entry_pkg.root, synth);
            } else {
                mod_cx = entry_pkg.root / state_dir / "c-import" / "deps" /
                         sanitize_pkg_id_for_dir(pkg_id);
                std::vector<std::string> segs;
                size_t seg_pos = 0;
                while (true) {
                    const size_t sep = synth.module.find("::", seg_pos);
                    segs.push_back(synth.module.substr(
                        seg_pos, sep == std::string::npos ? std::string::npos : sep - seg_pos));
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
            crux::require_no_links(root, mod_cx.lexically_relative(root), "c-import module file");
            write_file_if_changed(mod_cx, hit->cx_text);

            if (is_root && vendor) {
                const auto vend_cx = cp::c_import_vendored(root, synth);
                write_file_if_changed(vend_cx, hit->cx_text);
                const auto man_bytes =
                    crux::read_bounded(hit->paths.manifest_path, crux::bind_c::manifest_max_bytes);
                if (man_bytes.status == crux::BoundedRead::Ok) {
                    write_file_if_changed(crux::bind_c::manifest_path(vend_cx), man_bytes.text);
                }
            }

            out.lock_rows.push_back(c_interop_lock_row(job.lock_name, pkg.root, target, req->roots,
                                                       hit->manifest, hit->paths.cx_path));
            out.lock_names.insert(job.lock_name);
            if (is_root) {
                out.entry_c_imports.push_back(std::move(synth));
            } else {
                out.per_pkg_c_imports[pkg_id].push_back(std::move(synth));
            }
        }
    }
    return out;
}
#ifdef _WIN32
BOOL WINAPI ignore_interrupt(DWORD event) {
    return event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT;
}
#else
void ignore_interrupt(int) {}
#endif
// Ctrl-C in the console reaches both crux and an inheriting child (libFuzzer): crux keeps
// waiting while the child writes its final report, then returns the child's status. A handler,
// not SIG_IGN / a NULL console handler, so the child does not inherit the ignore.
class InterruptGuard {
#ifndef _WIN32
    struct sigaction previous{};
#endif

  public:
    InterruptGuard() {
#ifdef _WIN32
        SetConsoleCtrlHandler(ignore_interrupt, TRUE);
#else
        struct sigaction action{};
        action.sa_handler = ignore_interrupt;
        action.sa_flags = SA_RESTART;
        sigemptyset(&action.sa_mask);
        sigaction(SIGINT, &action, &previous);
#endif
    }
    InterruptGuard(const InterruptGuard&) = delete;
    InterruptGuard& operator=(const InterruptGuard&) = delete;
    ~InterruptGuard() {
#ifdef _WIN32
        SetConsoleCtrlHandler(ignore_interrupt, FALSE);
#else
        sigaction(SIGINT, &previous, nullptr);
#endif
    }
};
// `crux doc --open`: hands `target` to the desktop opener and returns at once. The opener is
// never waited on (xdg-open may block until the browser exits); POSIX double-forks so no zombie
// is left, Windows spawns detached. False = Windows could not spawn it, or the POSIX fork failed;
// an `execlp` failure in the POSIX grandchild is not seen (true), since nothing waits on it.
bool open_detached(const std::string& opener, const std::string& target) {
#ifdef _WIN32
    // The CRT joins argv unquoted; a site path holds no `"` on Windows.
    const std::string quoted = "\"" + target + "\"";
    return _spawnlp(_P_DETACH, opener.c_str(), opener.c_str(), quoted.c_str(), nullptr) != -1;
#else
    const pid_t child = fork();
    if (child < 0) {
        return false;
    }
    if (child == 0) {
        setsid();
        if (fork() == 0) {
            const int null = ::open("/dev/null", O_RDWR);
            if (null >= 0) {
                dup2(null, 0);
                dup2(null, 1);
                dup2(null, 2);
            }
            execlp(opener.c_str(), opener.c_str(), target.c_str(), static_cast<char*>(nullptr));
        }
        _exit(0);
    }
    int status = 0;
    waitpid(child, &status, 0);
    return true;
#endif
}
class PlanFile {
    fs::path directory;

  public:
    fs::path path;
    explicit PlanFile(const std::string& data) {
        std::random_device random;
        for (size_t attempt = 0; attempt < 16; ++attempt) {
            directory = fs::temp_directory_path() /
                        (std::string(crux::invoked_brand_cli()) + "-inputs-" +
                         std::to_string(random()) + '-' + std::to_string(random()));
            if (fs::create_directory(directory)) {
                path = directory / "inputs.toml";
                crux::write_file(path, data);
                return;
            }
        }
        throw cp::Error("PKG0002", "cannot create an isolated compiler input file");
    }
    PlanFile(const PlanFile&) = delete;
    PlanFile& operator=(const PlanFile&) = delete;
    ~PlanFile() {
        std::error_code error;
        if (!path.empty()) {
            fs::remove(path, error);
        }
        fs::remove(directory, error);
    }
};
struct Phase {
    std::string name;
    double milliseconds;
    std::optional<bool> cache_hit;
};
struct TestResult {
    std::string path;
    int exit_code;
    std::string compiler_json, out, err;
    bool output_truncated = false;
};
// L3 (D639): one `test "name" { }` declaration's outcome.
struct UnitTestResult {
    std::string module, name, expected_panic, status, out, err, message;
    bool serial = false;
    std::vector<std::string> tags;
};
struct UnitTestOptions {
    std::string filter;
    std::vector<std::string> excludes;
    std::vector<std::string> include_tags;
    std::vector<std::string> exclude_tags;
    size_t jobs = 0; // 0 = auto (headroom-aware default_workers)
    // Failed tests: emit the report and its PKG0010 here (`--fail-fast`), or only return 1 so the
    // caller runs tests/*.cx programs too and reports every failure at once.
    bool emit_failure = true;
};
bool valid_test_tag(std::string_view tag) {
    if (tag.empty() || tag.size() > 64) {
        return false;
    }
    return std::all_of(tag.begin(), tag.end(), [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
               ch == '_' || ch == '.' || ch == '-';
    });
}
// VG (G1b): one `bench "name" (b: &mut test::Bencher) { }` measurement.
struct BenchCaseResult {
    std::string module, name;
    size_t samples = 0;
    uint64_t iters_per_sample = 0;
    double median_ns = 0, p95_ns = 0, min_ns = 0, mad_ns = 0, cpu_wall_ratio = 1.0;
    std::optional<double> mb_per_sec, ratio_median{}, ratio_min{}, ratio_max{};
};
struct DeferredMigrationItem {
    std::string file;
    size_t line = 0;
    size_t column = 0;
    std::string code;
    std::string rule;
    std::string migration_id;
    std::string guide;
    std::string message;
};
struct MigrationSummary {
    bool active = false;
    std::string migrate_target;
    bool dry_run = true;
    bool verified_empty_second_diff = false;
    size_t files_changed = 0;
    size_t edits_applied = 0;
    std::string unified_diff;
    std::vector<DeferredMigrationItem> deferred;
};
struct Report {
    std::string command;
    bool json = false, locked = false, offline = false, color = false, quiet = false;
    const crux::TargetDescription* target = &crux::host_target();
    std::vector<Phase> phases;
    std::optional<cp::Graph> graph;
    std::optional<crux::ProcessOutput> compiler, program;
    std::vector<TestResult> tests;
    std::vector<UnitTestResult> unit_tests;
    size_t unit_filtered = 0;
    bool unit_ran = false;
    std::vector<BenchCaseResult> bench_cases;
    bool bench_ran = false;
    std::vector<std::string> copied_artifacts;
    MigrationSummary migration;
    std::optional<cp::PublishSummary> publish_summary;
    std::optional<cp::UpgradeResult> upgrade_result;
    std::vector<std::pair<std::string, std::string>> owners_list;
    bool owners_listed = false;
    void emit(int code, const std::string& diagnostic = {}, const std::string& message = {}) const {
        crux::progress::stop(); // the report never lands on the progress line
        if (!json) {
            if (code == 0 && migration.active && !migration.unified_diff.empty()) {
                relay(std::cout, migration.unified_diff);
            }
            if (compiler) {
                if (!quiet || code != 0) {
                    relay(std::cout, compiler->out);
                }
                relay(std::cerr, compiler->err);
            }
            if (!program && !quiet && graph) {
                for (const auto& w : graph->warnings) {
                    std::cerr << "warning: " << w << '\n';
                }
            }
            if (program) {
                if (!quiet && graph) {
                    for (const auto& w : graph->warnings) {
                        std::cerr << "warning: " << w << '\n';
                    }
                }
                relay(std::cout, program->out);
                relay(std::cerr, program->err);
            }
            if (!diagnostic.empty()) {
                if (color) {
                    const auto p = crux::ansi_palette(true);
                    std::cerr << p.red_bold << "error[" << diagnostic << ']' << p.reset << p.bold
                              << ": " << message << p.reset << '\n';
                } else {
                    std::cerr << diagnostic << ": " << message << '\n';
                }
            }
            return;
        }
        std::cout << "{\"schema_version\":\"1.0\",\"component\":"
                  << crux::json_string(std::string(crux::invoked_brand_cli()))
                  << ",\"tool_version\":"
                     "\"" CRUX_COMPILER_VERSION "\",\"command\":"
                  << crux::json_string(command)
                  << ",\"status\":" << crux::json_string(code == 0 ? "success" : "error")
                  << ",\"exit_code\":" << code << ",\"offline\":" << (offline ? "true" : "false")
                  << ",\"target_model\":" << crux::target_description_json(*target)
                  << ",\"locked\":" << (locked ? "true" : "false") << ",\"phases\":[";
        bool first = true;
        for (const auto& phase : phases) {
            if (!first) {
                std::cout << ',';
            }
            first = false;
            std::cout << "{\"name\":" << crux::json_string(phase.name)
                      << ",\"milliseconds\":" << phase.milliseconds << ",\"cache_hit\":"
                      << (phase.cache_hit ? (*phase.cache_hit ? "true" : "false") : "null") << '}';
        }
        std::cout << "],\"packages\":" << (graph ? cp::graph_json(*graph) : "[]");
        if (compiler) {
            std::cout << ",\"compiler_report_json\":" << crux::json_string(compiler->out)
                      << ",\"compiler_stderr\":" << crux::json_string(compiler->err)
                      << ",\"compiler_output_truncated\":"
                      << (compiler->truncated ? "true" : "false");
        }
        if (program) {
            std::cout << ",\"program_stdout\":" << crux::json_string(program->out)
                      << ",\"program_stderr\":" << crux::json_string(program->err)
                      << ",\"program_output_truncated\":"
                      << (program->truncated ? "true" : "false");
        }
        std::cout << ",\"tests\":[";
        first = true;
        for (const auto& test : tests) {
            if (!first) {
                std::cout << ',';
            }
            first = false;
            std::cout << "{\"path\":" << crux::json_string(test.path)
                      << ",\"exit_code\":" << test.exit_code
                      << ",\"compiler_report_json\":" << crux::json_string(test.compiler_json)
                      << ",\"stdout\":" << crux::json_string(test.out)
                      << ",\"stderr\":" << crux::json_string(test.err)
                      << ",\"output_truncated\":" << (test.output_truncated ? "true" : "false")
                      << '}';
        }
        std::cout << ']';
        if (unit_ran) {
            // L3 (D639): `test_cases` (one per selected declaration) + `test_summary`.
            size_t passed = 0, skipped = 0;
            std::cout << ",\"test_cases\":[";
            first = true;
            for (const auto& test : unit_tests) {
                passed += test.status == "pass" ? 1 : 0;
                skipped += test.status == "skipped" ? 1 : 0; // L-3 (D1049)
                std::cout << (first ? "" : ",") << "{\"module\":" << crux::json_string(test.module)
                          << ",\"name\":" << crux::json_string(test.name) << ",\"expected_panic\":"
                          << (test.expected_panic.empty() ? "null"
                                                          : crux::json_string(test.expected_panic))
                          << ",\"serial\":" << (test.serial ? "true" : "false") << ",\"tags\":[";
                for (size_t ti = 0; ti < test.tags.size(); ++ti) {
                    std::cout << (ti ? "," : "") << crux::json_string(test.tags[ti]);
                }
                std::cout << "],\"status\":" << crux::json_string(test.status)
                          << ",\"message\":" << crux::json_string(test.message)
                          << ",\"stdout\":" << crux::json_string(test.out)
                          << ",\"stderr\":" << crux::json_string(test.err) << '}';
                first = false;
            }
            std::cout << "],\"test_summary\":{\"passed\":" << passed
                      << ",\"failed\":" << unit_tests.size() - passed - skipped
                      << ",\"skipped\":" << skipped << ",\"filtered\":" << unit_filtered << '}';
        }
        if (bench_ran) {
            auto opt_num = [](const std::optional<double>& v) -> std::string {
                if (!v) {
                    return "null";
                }
                std::ostringstream oss;
                oss << *v;
                return oss.str();
            };
            std::cout << ",\"bench_cases\":[";
            first = true;
            for (const auto& b : bench_cases) {
                std::cout << (first ? "" : ",") << "{\"module\":" << crux::json_string(b.module)
                          << ",\"name\":" << crux::json_string(b.name)
                          << ",\"samples\":" << b.samples
                          << ",\"iters_per_sample\":" << b.iters_per_sample
                          << ",\"median_ns\":" << b.median_ns << ",\"p95_ns\":" << b.p95_ns
                          << ",\"min_ns\":" << b.min_ns << ",\"mad_ns\":" << b.mad_ns
                          << ",\"mb_per_sec\":" << opt_num(b.mb_per_sec)
                          << ",\"cpu_wall_ratio\":" << b.cpu_wall_ratio
                          << ",\"ratio_median\":" << opt_num(b.ratio_median)
                          << ",\"ratio_min\":" << opt_num(b.ratio_min)
                          << ",\"ratio_max\":" << opt_num(b.ratio_max) << '}';
                first = false;
            }
            std::cout << ']';
        }
        if (!copied_artifacts.empty()) {
            std::cout << ",\"copied_artifacts\":[";
            for (size_t i = 0; i < copied_artifacts.size(); ++i) {
                std::cout << (i ? "," : "") << crux::json_string(copied_artifacts[i]);
            }
            std::cout << ']';
        }
        if (graph && !graph->warnings.empty()) {
            std::cout << ",\"warnings\":[";
            for (size_t i = 0; i < graph->warnings.size(); ++i) {
                std::cout << (i ? "," : "") << crux::json_string(graph->warnings[i]);
            }
            std::cout << ']';
        }
        if (publish_summary) {
            std::cout << ",\"publish\":{\"name\":" << crux::json_string(publish_summary->name)
                      << ",\"version\":" << crux::json_string(publish_summary->version)
                      << ",\"registry\":" << crux::json_string(publish_summary->registry)
                      << ",\"archive_sha256\":"
                      << crux::json_string(publish_summary->archive_sha256)
                      << ",\"tree_blake3\":" << crux::json_string(publish_summary->tree_blake3)
                      << ",\"uncompressed_bytes\":" << publish_summary->uncompressed_bytes
                      << ",\"compressed_bytes\":" << publish_summary->compressed_bytes
                      << ",\"dry_run\":" << (publish_summary->dry_run ? "true" : "false")
                      << ",\"files\":[";
            for (size_t i = 0; i < publish_summary->files.size(); ++i) {
                std::cout << (i ? "," : "") << crux::json_string(publish_summary->files[i]);
            }
            std::cout << "]}";
        }
        if (owners_listed) {
            std::cout << ",\"owners\":[";
            for (size_t i = 0; i < owners_list.size(); ++i) {
                std::cout << (i ? "," : "")
                          << "{\"github_login\":" << crux::json_string(owners_list[i].first)
                          << ",\"added_at\":" << crux::json_string(owners_list[i].second) << '}';
            }
            std::cout << ']';
        }
        if (upgrade_result) {
            std::cout << ",\"upgrade\":{\"current_version\":"
                      << crux::json_string(upgrade_result->current_version)
                      << ",\"target_version\":" << crux::json_string(upgrade_result->target_version)
                      << ",\"tag_name\":" << crux::json_string(upgrade_result->tag_name)
                      << ",\"repo\":" << crux::json_string(upgrade_result->repo)
                      << ",\"asset\":" << crux::json_string(upgrade_result->asset_name)
                      << ",\"install_root\":" << crux::json_string(upgrade_result->install_root)
                      << ",\"check_only\":" << (upgrade_result->check_only ? "true" : "false")
                      << ",\"update_available\":"
                      << (upgrade_result->update_available ? "true" : "false")
                      << ",\"upgraded\":" << (upgrade_result->upgraded ? "true" : "false")
                      << ",\"forced\":" << (upgrade_result->forced ? "true" : "false") << '}';
        }
        if (migration.active) {
            std::cout << ",\"migrate_id\":" << crux::json_string(migration.migrate_target)
                      << ",\"dry_run\":" << (migration.dry_run ? "true" : "false")
                      << ",\"applied_files\":" << migration.files_changed
                      << ",\"applied_fixes\":" << migration.edits_applied
                      << ",\"verified_empty_second_diff\":"
                      << (migration.verified_empty_second_diff ? "true" : "false")
                      << ",\"diff\":" << crux::json_string(migration.unified_diff)
                      << ",\"deferred\":[";
            for (size_t i = 0; i < migration.deferred.size(); ++i) {
                const auto& item = migration.deferred[i];
                std::cout << (i ? "," : "") << "{\"file\":" << crux::json_string(item.file)
                          << ",\"line\":" << item.line << ",\"column\":" << item.column
                          << ",\"code\":" << crux::json_string(item.code)
                          << ",\"rule\":" << crux::json_string(item.rule)
                          << ",\"migration_id\":" << crux::json_string(item.migration_id)
                          << ",\"guide\":" << crux::json_string(item.guide)
                          << ",\"message\":" << crux::json_string(item.message) << '}';
            }
            std::cout << ']';
        }
        std::cout << ",\"diagnostics\":[";
        if (!diagnostic.empty()) {
            std::cout << "{\"code\":" << crux::json_string(diagnostic)
                      << ",\"message\":" << crux::json_string(message) << '}';
        }
        std::cout << "]}\n";
    }
};
double elapsed(std::chrono::steady_clock::time_point start);
// L3: every module of the package's source root but the entry, as the logical names the entry
// can import (`dir.file`), sorted. A file whose path is no identifier chain is no module.
std::vector<std::string> test_module_names(const cp::Package& package) {
    const auto identifier = [](const std::string& part) {
        return !part.empty() && !std::isdigit(static_cast<unsigned char>(part[0])) &&
               std::all_of(part.begin(), part.end(), [](char c) {
                   return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
               });
    };
    std::vector<std::string> names;
    const auto entry = package.entry.lexically_normal();
    for (const auto& file : cp::module_sources(package)) {
        if (file == entry) {
            continue;
        }
        auto relative = file.lexically_relative(package.source_root.lexically_normal());
        relative.replace_extension();
        std::string name;
        bool valid = !relative.empty();
        for (const auto& part : relative) {
            valid = valid && identifier(part.string());
            name += (name.empty() ? "" : ".") + part.string();
        }
        if (valid) {
            names.push_back(name);
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}
// The `crux test` progress summary (stderr, progress on only): counts, wall time, and the
// slowest tests by begin-to-end time as the watch saw it.
void print_test_summary(
    size_t passed, size_t failed, size_t skips, std::chrono::steady_clock::duration wall,
    const std::vector<size_t>& pending, const std::vector<std::string>& labels,
    const std::vector<std::optional<std::chrono::steady_clock::time_point>>& began,
    const std::vector<std::optional<std::chrono::steady_clock::time_point>>& ended) {
    const auto seconds = [](std::chrono::steady_clock::duration spent) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(spent).count();
        return ms < 1000 ? std::to_string(ms) + " ms"
                         : std::to_string(ms / 1000) + "." + std::to_string(ms / 100 % 10) + "s";
    };
    std::vector<std::pair<std::chrono::steady_clock::duration, size_t>> times;
    for (const size_t index : pending) {
        if (began[index] && ended[index] && *ended[index] >= *began[index]) {
            times.emplace_back(*ended[index] - *began[index], index);
        }
    }
    constexpr size_t slowest = 3;
    const auto shown = std::min(times.size(), slowest);
    std::partial_sort(times.begin(), times.begin() + static_cast<std::ptrdiff_t>(shown),
                      times.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string line = "progress: tests done: " + std::to_string(passed) + " passed, " +
                       std::to_string(failed) + " failed, " + std::to_string(skips) +
                       " skipped in " + seconds(wall);
    for (size_t i = 0; i < shown; ++i) {
        line +=
            (i ? ", " : "; slowest: ") + labels[times[i].second] + " " + seconds(times[i].first);
    }
    crux::progress::print_line(line);
}
// L3 (D639): builds the `cruxc --test` binary of the entry package, lists its tests, filters
// by `UnitTestOptions`, and runs parallelizable tests across worker threads (default: host core
// count) followed by `@test::serial` tests on one worker; a panic ends that child process, which
// continues with the remaining indices of its batch. Nonzero = build failure (emitted;
// `report.unit_ran` false) or failed test (emitted only with `opts.emit_failure`).
template <class Compile>
int run_unit_tests(Report& report, Compile& compile, bool& unit_tests, const fs::path& build_root,
                   bool release, const UnitTestOptions& opts) {
    const auto& entry = report.graph->packages.at(report.graph->entry);
    const auto binary = build_root / (release ? "release" : "dev") / "tests" /
                        (entry.name + "-tests" + executable_suffix);
    unit_tests = true;
    const int built = compile(*report.graph, binary);
    unit_tests = false;
    if (built) {
        report.emit(built);
        return built;
    }
    if (!report.json && report.compiler) {
        relay(std::cout, report.compiler->out);
        relay(std::cerr, report.compiler->err);
    }
    report.compiler.reset();
    report.unit_ran = true;
    const auto listing =
        crux::capture_process({binary.string(), "--crux-test-list"}, program_output_limit);
    if (listing.exit_code) {
        throw cp::Error("PKG0010", "test binary did not list its tests: " + listing.err);
    }
    std::vector<UnitTestResult> all;
    std::istringstream lines(listing.out);
    for (std::string line; std::getline(lines, line);) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const auto first = line.find('\t');
        const auto second = first == std::string::npos ? first : line.find('\t', first + 1);
        if (second == std::string::npos) {
            throw cp::Error("PKG0010", "test binary listed a malformed line");
        }
        const auto third = line.find('\t', second + 1);
        const auto panics = line.substr(first + 1, second - first - 1);
        const auto name = third == std::string::npos ? line.substr(second + 1)
                                                     : line.substr(second + 1, third - second - 1);
        bool serial = false;
        std::vector<std::string> tags;
        if (third != std::string::npos) {
            const auto meta = line.substr(third + 1);
            for (size_t pos = 0; pos <= meta.size();) {
                const auto comma = std::min(meta.find(',', pos), meta.size());
                const auto item = meta.substr(pos, comma - pos);
                if (item == "@serial") {
                    serial = true;
                } else if (!item.empty()) {
                    tags.push_back(item);
                }
                pos = comma + 1;
            }
        }
        all.push_back({line.substr(0, first), name, panics == "-" ? std::string() : panics, "", "",
                       "", "", serial, std::move(tags)});
    }
    const auto matches_filter = [&](const UnitTestResult& test) -> bool {
        const std::string full = test.module + "::" + test.name;
        if (full.find(opts.filter) == std::string::npos) {
            return false;
        }
        for (const auto& excluded : opts.excludes) {
            if (full.find(excluded) != std::string::npos) {
                return false;
            }
        }
        auto has_tag = [&](const std::string& wanted) {
            return std::find(test.tags.begin(), test.tags.end(), wanted) != test.tags.end();
        };
        if (!opts.include_tags.empty() &&
            std::none_of(opts.include_tags.begin(), opts.include_tags.end(), has_tag)) {
            return false;
        }
        if (std::any_of(opts.exclude_tags.begin(), opts.exclude_tags.end(), has_tag)) {
            return false;
        }
        return true;
    };
    std::vector<size_t> pending, parallel_pending, serial_pending;
    for (size_t i = 0; i < all.size(); ++i) {
        if (matches_filter(all[i])) {
            pending.push_back(i);
            (all[i].serial ? serial_pending : parallel_pending).push_back(i);
        } else {
            ++report.unit_filtered;
        }
    }
    const auto start = std::chrono::steady_clock::now();
    std::vector<bool> done(all.size());
    std::vector<size_t> print_order;
    print_order.reserve(parallel_pending.size() + serial_pending.size());
    print_order.insert(print_order.end(), parallel_pending.begin(), parallel_pending.end());
    print_order.insert(print_order.end(), serial_pending.begin(), serial_pending.end());
    std::vector<std::string> rendered(all.size());
    size_t next_to_print = 0;
    using Clock = std::chrono::steady_clock;
    const bool live = crux::progress::enabled();
    std::vector<std::string> labels;
    std::vector<std::optional<Clock::time_point>> began, ended;
    if (live) {
        labels.reserve(all.size());
        for (const auto& test : all) {
            labels.push_back(test.module + "::" + test.name);
        }
        began.resize(all.size());
        ended.resize(all.size());
    }
    std::optional<crux::progress::Scope> stage;
    if (live) {
        stage.emplace(crux::progress::Stage::tests, pending.size());
    }
    std::mutex io_mu;
    const auto print_result = [&](const std::string& text) {
        const crux::progress::Hold hold;
        std::cout << text;
        std::cout.flush();
    };
    const auto flush_ordered = [&] {
        while (next_to_print < print_order.size() && done[print_order[next_to_print]]) {
            const size_t idx = print_order[next_to_print++];
            if (!rendered[idx].empty()) {
                print_result(rendered[idx]);
                rendered[idx].clear();
            }
        }
    };
    const auto finish = [&](size_t index, bool returned, const std::string& panic,
                            bool ended_in_watch) {
        auto& test = all[index];
        const bool expected = test.expected_panic.empty() ? returned : panic == test.expected_panic;
        test.status = expected ? "pass" : "fail";
        if (!expected) {
            test.message = test.expected_panic.empty()
                               ? (panic.empty() ? "the test process ended" : "panicked " + panic)
                           : returned ? "expected panic " + test.expected_panic + ", test returned"
                                      : "expected panic " + test.expected_panic + ", got " +
                                            (panic.empty() ? "an abnormal exit" : panic);
        }
        std::lock_guard<std::mutex> lock(io_mu);
        done[index] = true;
        if (live) {
            if (!expected) {
                crux::progress::add(crux::progress::state.failed);
            }
            if (!ended_in_watch) {
                crux::progress::advance();
            }
        }
        if (!report.json && !(report.quiet && expected)) {
            const auto p = crux::ansi_palette(report.color);
            const std::string status_label =
                expected ? (std::string(p.green_bold) + "ok" + std::string(p.reset))
                         : (std::string(p.red_bold) + "FAILED" + std::string(p.reset));
            rendered[index] = "test " + test.module + "::" + test.name + " ... " + status_label +
                              '\n' +
                              (expected ? std::string() : "  " + test.message + '\n' + test.err);
        }
        flush_ordered();
    };
    // L-3 (D1049): `std::test::skip(reason)` printed `crux-test-skip <reason>` and exited 77.
    const auto skipped = [&](size_t index, const std::string& reason) {
        auto& test = all[index];
        test.status = "skipped";
        test.message = reason;
        std::lock_guard<std::mutex> lock(io_mu);
        done[index] = true;
        if (live) {
            crux::progress::add(crux::progress::state.skipped);
            crux::progress::advance();
        }
        if (!report.json && !report.quiet) {
            const auto p = crux::ansi_palette(report.color);
            rendered[index] = "test " + test.module + "::" + test.name + " ... " +
                              std::string(p.yellow_bold) + "skipped" + std::string(p.reset) +
                              (reason.empty() ? std::string() : ": " + reason) + '\n';
        }
        flush_ordered();
    };
    constexpr int skip_status = 77;
    // P2 a1: one run's argv stays under the Windows command-line limit (32767 UTF-16 units,
    // quotes included), so a package with thousands of tests runs them in batches.
    constexpr size_t test_run_command_limit = 16384;
    const auto run_slice = [&](const std::vector<size_t>& items, size_t slice_begin,
                               size_t slice_end) {
        size_t pos = slice_begin;
        std::string partial_line;
        const std::function<void(std::string_view)> watch = [&](std::string_view chunk) {
            for (const char c : chunk) {
                if (c != '\n') {
                    if (partial_line.size() < 64) { // markers are short; longer lines are output
                        partial_line += c;
                    }
                    continue;
                }
                std::string_view line(partial_line);
                if (line.ends_with('\r')) {
                    line.remove_suffix(1);
                }
                const bool begin = line.starts_with("crux-test-begin ");
                if (begin || line.starts_with("crux-test-end ")) {
                    const auto digits = line.substr(begin ? 16 : 14);
                    const auto index = crux::parse_count(std::string(digits));
                    if (index && *index < all.size()) {
                        (begin ? began : ended)[*index] = Clock::now();
                        std::lock_guard<std::mutex> lock(io_mu);
                        if (begin) {
                            crux::progress::working_on(&labels[*index]);
                        } else {
                            crux::progress::advance();
                        }
                    }
                }
                partial_line.clear();
            }
        };
        while (pos < slice_end) {
            partial_line.clear();
            std::vector<std::string> run{binary.string(), "--crux-test-run"};
            size_t length = binary.string().size() + 20;
            size_t batch_end = pos;
            for (; batch_end < slice_end; ++batch_end) {
                auto index = std::to_string(items[batch_end]);
                if (batch_end > pos && length + index.size() + 3 > test_run_command_limit) {
                    break;
                }
                length += index.size() + 3; // quotes + separator
                run.push_back(std::move(index));
            }
            auto result =
                crux::capture_process(run, program_output_limit, false, 0, nullptr, nullptr,
                                      nullptr, live ? &watch : nullptr, false, true);
            const auto run_ended = Clock::now();
            std::optional<size_t> current;
            std::optional<std::string> skip_reason; // of `current`
            std::string output;
            std::istringstream stream(result.out);
            for (std::string line; std::getline(stream, line);) {
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (line.starts_with("crux-test-begin ") || line.starts_with("crux-test-end ")) {
                    const bool begin = line.starts_with("crux-test-begin ");
                    const auto index = std::stoull(line.substr(begin ? 16 : 14));
                    if (begin) {
                        current = index;
                        skip_reason.reset();
                        output.clear();
                    } else if (current == index && index < all.size()) {
                        while (!output.empty() && output.back() == '\n') {
                            output.pop_back();
                        }
                        all[index].out = output.empty() ? output : output + '\n';
                        finish(index, true, "", true);
                        current.reset();
                        ++pos;
                    }
                    continue;
                }
                if (current && line.starts_with("crux-test-skip ")) {
                    skip_reason = line.substr(15);
                    continue;
                }
                if (current) {
                    output += line + '\n';
                }
            }
            if (live && current && !ended[*current]) {
                ended[*current] = run_ended; // a skip or a panic ends the run inside the test
            }
            if (current && skip_reason && result.exit_code == skip_status) {
                while (!output.empty() && output.back() == '\n') {
                    output.pop_back();
                }
                all[*current].out = output.empty() ? output : output + '\n';
                skipped(*current, *skip_reason);
                ++pos;
                continue;
            }
            if (!current) {
                if (pos == batch_end && pos < slice_end) {
                    continue; // this batch ran to the end: start the next one
                }
                if (pos < slice_end) {
                    // Ended between tests (not a panic inside one): every remaining test fails.
                    for (; pos < slice_end; ++pos) {
                        all[items[pos]].err = result.err;
                        finish(items[pos], false, "", false);
                    }
                }
                break;
            }
            // The process died inside `*current`: the panic line is `file:line:col: Pxxxx: ...`.
            std::string err = result.err;
            if (err.find("crux-frame ") != std::string::npos) {
                std::string warning;
                try {
                    err = cp::symbolize_log(binary, err, warning);
                } catch (const std::exception& error) {
                    warning = error.what();
                }
            }
            std::string panic;
            for (size_t at = err.find(": P"); at != std::string::npos;
                 at = err.find(": P", at + 1)) {
                const auto code = err.substr(at + 2, 6);
                if (code.size() == 6 && code[5] == ':' &&
                    std::all_of(code.begin() + 1, code.begin() + 5,
                                [](char c) { return c >= '0' && c <= '9'; })) {
                    panic = code.substr(0, 5);
                    break;
                }
            }
            while (!output.empty() && output.back() == '\n') {
                output.pop_back();
            }
            all[*current].out = output.empty() ? output : output + '\n';
            all[*current].err = err;
            finish(*current, false, panic, false);
            ++pos;
        }
    };
    const size_t workers = opts.jobs > 0
                               ? std::min(opts.jobs, std::max<size_t>(1, parallel_pending.size()))
                               : crux::default_workers(parallel_pending.size());
    if (!parallel_pending.empty()) {
        if (workers <= 1) {
            run_slice(parallel_pending, 0, parallel_pending.size());
        } else {
            const size_t chunk = std::clamp<size_t>(parallel_pending.size() / (workers * 4), 1, 32);
            const size_t chunk_count = (parallel_pending.size() + chunk - 1) / chunk;
            const auto escaped = crux::run_pool(workers, chunk_count, [&](size_t chunk_idx) {
                const size_t begin = chunk_idx * chunk;
                const size_t end = std::min(begin + chunk, parallel_pending.size());
                run_slice(parallel_pending, begin, end);
                return true;
            });
            for (const auto& error : escaped) {
                if (error) {
                    std::rethrow_exception(error);
                }
            }
        }
    }
    if (!serial_pending.empty()) {
        run_slice(serial_pending, 0, serial_pending.size());
    }
    report.unit_tests.reserve(pending.size());
    for (const size_t index : pending) {
        report.unit_tests.push_back(std::move(all[index]));
    }
    report.phases.push_back({"unit_tests", elapsed(start), std::nullopt});
    size_t failed = 0, skips = 0;
    for (const auto& test : report.unit_tests) {
        failed += test.status == "fail" ? 1 : 0;
        skips += test.status == "skipped" ? 1 : 0;
    }
    if (live) {
        crux::progress::reset_counts(pending.size(), report.unit_tests.size());
        stage.reset(); // the plain `progress: tests` line, before the summary
        print_test_summary(report.unit_tests.size() - failed - skips, failed, skips,
                           Clock::now() - start, pending, labels, began, ended);
    }
    if (!report.json) {
        const auto p = crux::ansi_palette(report.color);
        const std::string summary_status =
            failed ? (std::string(p.red_bold) + "FAILED" + std::string(p.reset))
                   : (std::string(p.green_bold) + "ok" + std::string(p.reset));
        std::cout << "test result: " << summary_status << ". "
                  << report.unit_tests.size() - failed - skips << " passed; " << failed
                  << " failed; " << skips << " skipped; " << report.unit_filtered
                  << " filtered out\n";
    }
    if (failed) {
        if (opts.emit_failure) {
            report.emit(1, "PKG0010", std::to_string(failed) + " test(s) failed");
        }
        return 1;
    }
    return 0;
}
struct BenchEntry {
    std::string module, name;
    size_t index = 0;
};
struct BenchSampleRun {
    std::vector<double> ns_per_iter;
    uint64_t iters = 0, total_wall_ns = 0, total_cpu_ns = 0, bytes_per_iter = 0;
};
std::vector<BenchEntry> list_bench_entries(const fs::path& binary) {
    const auto listing =
        crux::capture_process({binary.string(), "--crux-bench-list"}, program_output_limit);
    if (listing.exit_code) {
        throw cp::Error("PKG0010", "bench binary did not list its benches: " + listing.err);
    }
    std::vector<BenchEntry> entries;
    std::istringstream lines(listing.out);
    for (std::string line; std::getline(lines, line);) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        const auto tab = line.find('\t');
        if (tab == std::string::npos) {
            throw cp::Error("PKG0010", "bench binary listed a malformed line");
        }
        entries.push_back({line.substr(0, tab), line.substr(tab + 1), entries.size()});
    }
    return entries;
}
BenchSampleRun run_bench_process(const fs::path& binary, size_t index, size_t warmup_ms,
                                 size_t samples) {
    auto res = crux::capture_process(
        {binary.string(), "--crux-bench-run", std::to_string(index), "--warmup-ms",
         std::to_string(warmup_ms), "--samples", std::to_string(samples)},
        program_output_limit, false, 0, nullptr, nullptr, nullptr, nullptr, false, true);
    if (res.exit_code != 0) {
        throw cp::Error("PKG0010", "bench #" + std::to_string(index) + " failed: " + res.err);
    }
    BenchSampleRun out;
    std::istringstream lines(res.out);
    for (std::string line; std::getline(lines, line);) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.starts_with("crux-bench-sample ")) {
            std::istringstream ls(line.substr(18));
            size_t idx = 0;
            uint64_t iters = 0, wall = 0;
            if (ls >> idx >> iters >> wall && idx == index && iters > 0) {
                out.iters = iters;
                out.total_wall_ns += wall;
                out.ns_per_iter.push_back(static_cast<double>(wall) / static_cast<double>(iters));
            }
        } else if (line.starts_with("crux-bench-end ")) {
            std::istringstream ls(line.substr(15));
            size_t idx = 0;
            uint64_t cpu = 0, bpi = 0;
            if (ls >> idx >> cpu >> bpi && idx == index) {
                out.total_cpu_ns = cpu;
                out.bytes_per_iter = bpi;
            }
        }
    }
    if (out.ns_per_iter.empty()) {
        throw cp::Error("PKG0010", "bench #" + std::to_string(index) + " produced no samples");
    }
    return out;
}
double bench_median(std::vector<double> vals) {
    std::sort(vals.begin(), vals.end());
    const size_t n = vals.size();
    return (n % 2 == 1) ? vals[n / 2] : 0.5 * (vals[n / 2 - 1] + vals[n / 2]);
}
template <class Compile>
int run_benchmarks(Report& report, Compile& compile, bool& bench_build, const fs::path& build_root,
                   bool release, const std::string& filter, const fs::path& save_path,
                   const fs::path& ab_path, const std::optional<double>& max_ratio) {
    const auto& entry = report.graph->packages.at(report.graph->entry);
    const auto binary = build_root / (release ? "release" : "dev") / "bench" /
                        (entry.name + "-bench" + executable_suffix);
    bench_build = true;
    const int built = compile(*report.graph, binary);
    bench_build = false;
    if (built) {
        report.emit(built);
        return built;
    }
    if (!report.json && report.compiler) {
        relay(std::cout, report.compiler->out);
        relay(std::cerr, report.compiler->err);
    }
    report.compiler.reset();
    const auto all = list_bench_entries(binary);
    std::vector<BenchEntry> pending;
    for (const auto& e : all) {
        if (filter.empty() || (e.module + "::" + e.name).find(filter) != std::string::npos) {
            pending.push_back(e);
        }
    }
    std::vector<BenchEntry> ab_entries;
    if (!ab_path.empty()) {
        if (!fs::exists(ab_path)) {
            throw cp::Error("PKG0001", "--ab binary not found: " + ab_path.string());
        }
        ab_entries = list_bench_entries(ab_path);
    }
    report.bench_ran = true;
    bool ratio_exceeded = false;
    for (const auto& b : pending) {
        const auto run = run_bench_process(binary, b.index, 300, 25);
        std::vector<double> sorted = run.ns_per_iter;
        std::sort(sorted.begin(), sorted.end());
        const size_t n = sorted.size();
        const double med = (n % 2 == 1) ? sorted[n / 2] : 0.5 * (sorted[n / 2 - 1] + sorted[n / 2]);
        const size_t p95_idx = std::min(n - 1, (n * 95) / 100);
        const double p95 = sorted[p95_idx];
        const double min_v = sorted.front();
        std::vector<double> abs_dev;
        abs_dev.reserve(n);
        for (double x : sorted) {
            abs_dev.push_back(x >= med ? x - med : med - x);
        }
        const double mad = bench_median(std::move(abs_dev));
        const double cw = run.total_wall_ns > 0 ? static_cast<double>(run.total_cpu_ns) /
                                                      static_cast<double>(run.total_wall_ns)
                                                : 1.0;
        std::optional<double> mbps;
        if (run.bytes_per_iter > 0 && med > 0.0) {
            mbps = (static_cast<double>(run.bytes_per_iter) * 1000.0) / med;
        }
        BenchCaseResult row{b.module, b.name, n, run.iters, med, p95, min_v, mad, cw, mbps};
        if (cw < 0.9 && !report.json) {
            std::cerr << crux::invoked_brand_cli() << ": warning: bench " << b.module
                      << "::" << b.name << " cpu/wall = " << cw
                      << " (< 0.9, possible machine contention)\n";
        }
        if (!ab_path.empty()) {
            const BenchEntry* other = nullptr;
            for (const auto& candidate : ab_entries) {
                if (candidate.module == b.module && candidate.name == b.name) {
                    other = &candidate;
                    break;
                }
            }
            if (!other) {
                for (const auto& candidate : ab_entries) {
                    if (candidate.name == b.name) {
                        other = &candidate;
                        break;
                    }
                }
            }
            if (!other) {
                throw cp::Error("PKG0010", "--ab binary has no matching bench '" + b.module +
                                               "::" + b.name + "'");
            }
            constexpr size_t rounds = 10;
            std::vector<double> ratios;
            ratios.reserve(rounds);
            for (size_t r = 0; r < rounds; ++r) {
                BenchSampleRun sa, sb;
                if ((r & 1) == 0) {
                    sa = run_bench_process(binary, b.index, 80, 5);
                    sb = run_bench_process(ab_path, other->index, 80, 5);
                } else {
                    sb = run_bench_process(ab_path, other->index, 80, 5);
                    sa = run_bench_process(binary, b.index, 80, 5);
                }
                const double ma = bench_median(sa.ns_per_iter);
                const double mb = bench_median(sb.ns_per_iter);
                if (mb > 0.0) {
                    ratios.push_back(ma / mb);
                }
            }
            if (!ratios.empty()) {
                std::sort(ratios.begin(), ratios.end());
                row.ratio_min = ratios.front();
                row.ratio_max = ratios.back();
                const size_t rn = ratios.size();
                row.ratio_median =
                    (rn % 2 == 1) ? ratios[rn / 2] : 0.5 * (ratios[rn / 2 - 1] + ratios[rn / 2]);
                if (max_ratio && *row.ratio_median > *max_ratio) {
                    ratio_exceeded = true;
                }
            }
        }
        if (!report.json) {
            std::cout << "bench " << row.module << "::" << row.name << " ... " << row.median_ns
                      << " ns/iter (p95=" << row.p95_ns << ", min=" << row.min_ns
                      << ", mad=" << row.mad_ns << ", cpu/wall=" << row.cpu_wall_ratio << ")";
            if (row.mb_per_sec) {
                std::cout << " [" << *row.mb_per_sec << " MB/s]";
            }
            if (row.ratio_median) {
                std::cout << " [A/B median=" << *row.ratio_median << "x, range=" << *row.ratio_min
                          << ".." << *row.ratio_max << "x]";
            }
            std::cout << '\n';
        }
        report.bench_cases.push_back(std::move(row));
    }
    if (!save_path.empty()) {
        std::ostringstream saved;
        saved << "{\"bench_cases\":[";
        for (size_t i = 0; i < report.bench_cases.size(); ++i) {
            const auto& b = report.bench_cases[i];
            if (i) {
                saved << ',';
            }
            saved << "{\"module\":" << crux::json_string(b.module)
                  << ",\"name\":" << crux::json_string(b.name) << ",\"samples\":" << b.samples
                  << ",\"iters_per_sample\":" << b.iters_per_sample
                  << ",\"median_ns\":" << b.median_ns << ",\"p95_ns\":" << b.p95_ns
                  << ",\"min_ns\":" << b.min_ns << ",\"mad_ns\":" << b.mad_ns
                  << ",\"cpu_wall_ratio\":" << b.cpu_wall_ratio << '}';
        }
        saved << "]}\n";
        crux::write_file(save_path, saved.str());
    }
    if (ratio_exceeded) {
        report.emit(1, "PKG0010", "benchmark A/B median ratio exceeded --max-ratio");
        return 1;
    }
    report.emit(0);
    return 0;
}
double elapsed(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
}
std::string format_bytes(uintmax_t bytes) {
    if (bytes < 1024) {
        return std::to_string(bytes) + " B";
    }
    if (bytes < uintmax_t{1024} * 1024) {
        const auto tenths = (bytes * 10) / 1024;
        return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " KiB";
    }
    const auto tenths = (bytes * 10) / (uintmax_t{1024} * 1024);
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " MiB";
}
fs::path resolve_build_root(const fs::path& root, const std::string& cli_build_dir,
                            const std::optional<fs::path>& manifest_build_dir) {
    if (!cli_build_dir.empty()) {
        return fs::absolute(cli_build_dir).lexically_normal();
    }
    if (const auto env_build = crux::agni_env("BUILD_DIR"); env_build && !env_build->empty()) {
        return fs::absolute(*env_build).lexically_normal();
    }
    if (manifest_build_dir && !manifest_build_dir->empty()) {
        return *manifest_build_dir;
    }
    return root / cp::state_dir_name(root) / "build";
}
fs::path find_compiler_binary() {
    if (const auto configured = crux::agni_env("COMPILER"); configured && !configured->empty()) {
        // Keep the checked path when spawning. A bare executable name would
        // trigger a second search in CreateProcessW.
        const fs::path path = fs::absolute(*configured);
        if (fs::is_regular_file(path)) {
            return path;
        }
        throw cp::Error("PKG0002",
                        configured->c_str() + std::string(" is missing; check AGNI_COMPILER"));
    }
    const auto dir = crux::executable_path().parent_path();
    const bool legacy = crux::invoked_as_legacy_crux();
    fs::path primary = dir / (std::string(legacy ? "cruxc" : "agnic") + executable_suffix);
    if (fs::is_regular_file(primary)) {
        return primary;
    }
    const fs::path secondary = dir / (std::string(legacy ? "agnic" : "cruxc") + executable_suffix);
    if (fs::is_regular_file(secondary)) {
        return secondary;
    }
    throw cp::Error("PKG0002", std::string(crux::invoked_brand_compiler()) +
                                   " is missing; install both executables from the same " +
                                   (legacy ? "Crux" : "Agni") + " toolchain");
}
bool verified_sibling(const fs::path& compiler) {
    const auto dir = crux::executable_path().parent_path();
    return (crux::same_path(compiler, dir / (std::string("cruxc") + executable_suffix)) ||
            crux::same_path(compiler, dir / (std::string("agnic") + executable_suffix))) &&
           crux::compiler_has_identity(compiler, CRUX_BUILD_ID);
}
void warn_if_legacy_cli(bool json, bool quiet) {
    static std::atomic<bool> warned{false};
    if (!json && !quiet && crux::should_warn_legacy_binary() && !warned.exchange(true)) {
        std::cerr << "warning: 'crux' is deprecated; use 'agni' instead (run 'agni migrate' "
                     "to update project files; set AGNI_NO_DEPRECATION_WARNINGS=1 to silence)\n";
    }
}
int run_clean_command(const fs::path& manifest, const std::string& cli_build_dir,
                      const Report& report) {
    const auto root = cp::discover(manifest);
    size_t removed_files = 0;
    size_t removed_dirs = 0;
    uintmax_t removed_bytes = 0;
    const auto remove_dir_tree = [&](const fs::path& full) {
        std::error_code ec;
        for (const auto& entry : fs::recursive_directory_iterator(
                 full, fs::directory_options::skip_permission_denied, ec)) {
            if (ec) {
                break;
            }
            std::error_code f_ec;
            if (entry.is_regular_file(f_ec) && !f_ec) {
                ++removed_files;
                const auto sz = fs::file_size(entry.path(), f_ec);
                if (!f_ec) {
                    removed_bytes += sz;
                }
            }
        }
        std::error_code rm_ec;
        fs::remove_all(full, rm_ec);
        if (rm_ec) {
            throw cp::Error("PKG0002", "cannot remove " + full.string() + ": " + rm_ec.message());
        }
        ++removed_dirs;
    };
    const auto clean_dir = [&](const fs::path& rel) {
        std::error_code ec;
        const auto full = root / rel;
        const auto status = fs::symlink_status(full, ec);
        if (ec || status.type() == fs::file_type::not_found) {
            return;
        }
        if (rel.has_parent_path()) {
            crux::require_no_links(root, rel.parent_path(), "clean artifact parent");
        }
        if (status.type() != fs::file_type::directory) {
            return;
        }
        remove_dir_tree(full);
    };
    const auto env_build = crux::agni_env("BUILD_DIR");
    const bool cli_or_env_build = !cli_build_dir.empty() || (env_build && !env_build->empty());
    const auto state_dir = cp::state_dir_name(root);
    const auto effective_build_root = resolve_build_root(
        root, cli_build_dir, cli_or_env_build ? std::nullopt : cp::configured_build_dir(root));
    clean_dir(".agni");
    clean_dir(".crux");
    clean_dir(fs::path("target") / "fuzz");
    clean_dir(fs::path("build") / "doc");
    if (!crux::same_path(effective_build_root, root / state_dir / "build") &&
        !crux::same_path(effective_build_root, root / state_dir) &&
        !crux::same_path(effective_build_root, root / ".agni/build") &&
        !crux::same_path(effective_build_root, root / ".crux/build")) {
        std::error_code ec;
        const auto status = fs::symlink_status(effective_build_root, ec);
        if (!ec && status.type() != fs::file_type::not_found) {
            if (status.type() == fs::file_type::symlink) {
                throw cp::Error("PKG0003", "refusing to clean symlink build directory: " +
                                               effective_build_root.string());
            }
            if (status.type() == fs::file_type::directory) {
                std::error_code canon_ec;
                const auto canon_target = fs::weakly_canonical(effective_build_root, canon_ec);
                const auto rel_to_target = root.lexically_relative(canon_target);
                const bool is_ancestor_of_root = !rel_to_target.empty() &&
                                                 !rel_to_target.is_absolute() &&
                                                 *rel_to_target.begin() != "..";
                if (canon_ec || canon_target.empty() || crux::same_path(canon_target, root) ||
                    crux::same_path(canon_target, canon_target.root_path()) ||
                    crux::same_path(canon_target, root.root_path()) || is_ancestor_of_root) {
                    throw cp::Error("PKG0003", "refusing to clean unsafe build directory: " +
                                                   effective_build_root.string());
                }
                const auto inside = effective_build_root.lexically_relative(root);
                if (!inside.empty() && !inside.is_absolute() && *inside.begin() != "..") {
                    crux::require_no_links(root, inside, "clean build directory");
                }
                remove_dir_tree(effective_build_root);
            }
        }
    }
    for (const auto* parent : {"target", "build"}) {
        std::error_code ec;
        const auto p = root / parent;
        if (fs::symlink_status(p, ec).type() == fs::file_type::directory && fs::is_empty(p, ec) &&
            !ec) {
            fs::remove(p, ec);
        }
    }
    if (!report.json && !report.quiet) {
        const auto p = crux::ansi_palette(report.color);
        if (removed_files > 0 || removed_dirs > 0) {
            std::cerr << p.green_bold << "Cleaned" << p.reset << ' ' << removed_files
                      << " file(s) (" << format_bytes(removed_bytes) << ")\n";
        } else {
            std::cerr << "Nothing to clean\n";
        }
    }
    report.emit(0);
    return 0;
}
struct FixEdit {
    size_t start = 0;
    size_t end = 0;
    size_t line = 0;
    size_t column = 0;
    std::string replacement;
    std::string original_sha256;
    std::string code;
    std::string message;
    std::string rule;
    std::string migration_id;
    size_t fix_id = 0;
    size_t edit_index = 0;
};
crux::ProcessOutput invoke_fix_compiler_check(
    const fs::path& root, const cp::Graph& graph, const cp::FeatureSets& feature_sets,
    const std::vector<std::string>& profile_chain, const fs::path& custom_cache_root,
    bool custom_cache, const crux::TargetDescription& selected, bool release,
    const std::string& cpu, const std::vector<std::string>& target_features,
    const std::string& error_limit, const std::string& borrow_scale,
    const std::string& priority_flag, const char* diagnostics_version,
    const std::vector<std::pair<std::string, std::string>>& diag_environment,
    bool unit_tests = false) {
    const auto compiler = find_compiler_binary();
    const auto& entry = graph.packages.at(graph.entry);
    const auto state_dir = cp::state_dir_name(root);
    if (!custom_cache) {
        crux::require_no_links(root, fs::path(state_dir) / "compiler", "cache directory");
    }
    const auto cache_root = custom_cache ? custom_cache_root : (root / state_dir / "compiler");
    PlanFile plan(cp::source_plan(graph, feature_sets, profile_chain));
    std::optional<PlanFile> module_list;
    std::vector<std::string> cmd{compiler.string(),
                                 "check",
                                 entry.entry.string(),
                                 "--source-plan",
                                 plan.path.string(),
                                 "--cache-root",
                                 cache_root.string(),
                                 "--target",
                                 selected.name,
                                 "--lint",
                                 "--format",
                                 "json",
                                 "--diagnostics-version",
                                 diagnostics_version};
    if (unit_tests) {
        cmd.push_back("--test");
        const auto test_modules = test_module_names(entry);
        if (!test_modules.empty()) {
            std::string listed;
            for (const auto& name : test_modules) {
                listed += name + '\n';
            }
            module_list.emplace(listed);
            cmd.insert(cmd.end(), {"--test-modules", module_list->path.string()});
        }
    }
    if (release) {
        cmd.push_back("--release");
    }
    if (!cpu.empty()) {
        cmd.push_back("--cpu=" + cpu);
    }
    for (const auto& change : target_features) {
        cmd.push_back("--target-feature=" + change);
    }
    if (!error_limit.empty()) {
        cmd.insert(cmd.end(), {"--error-limit", error_limit});
    }
    if (!borrow_scale.empty()) {
        cmd.insert(cmd.end(), {"--borrow-work-scale", borrow_scale});
    }
    if (!priority_flag.empty()) {
        cmd.push_back("--priority=" + priority_flag);
    }
    return crux::capture_process(cmd, SIZE_MAX, false, 0, nullptr, nullptr, &diag_environment);
}
std::vector<fs::path> dependency_roots(const cp::Graph& graph, const fs::path& norm_root) {
    std::vector<fs::path> roots;
    for (const auto& [id, pkg] : graph.packages) {
        if (id == graph.entry || pkg.root.empty()) {
            continue;
        }
        std::error_code ec;
        const auto canon = fs::weakly_canonical(pkg.root, ec);
        if (ec || canon == norm_root) {
            continue;
        }
        const auto rel = canon.lexically_relative(norm_root);
        if (!rel.empty() && *rel.begin() != "..") {
            roots.push_back(canon);
        }
    }
    return roots;
}
std::optional<std::pair<fs::path, std::string>>
resolve_fix_target_path(const fs::path& root, const fs::path& norm_root_raw,
                        const fs::path& norm_root, const std::vector<fs::path>& excluded_roots,
                        const std::string& raw_file) {
    const fs::path input_path(raw_file);
    const fs::path raw_abs = fs::absolute(input_path).lexically_normal();
    const fs::path raw_rel_raw = raw_abs.lexically_relative(norm_root_raw);
    const fs::path raw_rel_canon = raw_abs.lexically_relative(norm_root);
    if (!raw_rel_raw.empty() && *raw_rel_raw.begin() != "..") {
        crux::require_no_links(root, raw_rel_raw, "fix target source");
    } else if (!raw_rel_canon.empty() && *raw_rel_canon.begin() != "..") {
        crux::require_no_links(root, raw_rel_canon, "fix target source");
    }
    std::error_code ec;
    const auto abs_file = fs::weakly_canonical(input_path, ec);
    if (ec) {
        return std::nullopt;
    }
    const auto rel = abs_file.lexically_relative(norm_root);
    if (rel.empty() || *rel.begin() == "..") {
        return std::nullopt;
    }
    for (const auto& dep_root : excluded_roots) {
        const auto dep_rel = abs_file.lexically_relative(dep_root);
        if (!dep_rel.empty() && *dep_rel.begin() != "..") {
            return std::nullopt;
        }
    }
    crux::require_no_links(root, rel, "fix target source");
    return std::pair<fs::path, std::string>{abs_file, rel.generic_string()};
}
void apply_empty_line_expansion(const std::string& text, std::vector<FixEdit>& kept) {
    for (size_t i = 0; i < kept.size(); ++i) {
        if (!kept[i].replacement.empty()) {
            continue;
        }
        size_t line_start = kept[i].start;
        while (line_start > 0 && text[line_start - 1] != '\n') {
            --line_start;
        }
        bool blank_before = true;
        for (size_t k = line_start; k < kept[i].start; ++k) {
            if (text[k] != ' ' && text[k] != '\t') {
                blank_before = false;
                break;
            }
        }
        size_t line_end_pos = kept[i].end;
        while (line_end_pos < text.size() &&
               (text[line_end_pos] == ' ' || text[line_end_pos] == '\t' ||
                text[line_end_pos] == '\r')) {
            ++line_end_pos;
        }
        const bool own_line_after = line_end_pos == text.size() || text[line_end_pos] == '\n';
        if (blank_before && own_line_after) {
            const size_t new_end = line_end_pos == text.size() ? line_end_pos : line_end_pos + 1;
            const bool ok_prev = i == 0 || line_start >= kept[i - 1].end;
            const bool ok_next = i + 1 == kept.size() || new_end <= kept[i + 1].start;
            if (ok_prev && ok_next) {
                kept[i].start = line_start;
                kept[i].end = new_end;
            }
        }
    }
}
std::string apply_edits_in_memory(std::string updated, const std::vector<FixEdit>& kept) {
    for (size_t i = kept.size(); i > 0; --i) {
        const auto& e = kept[i - 1];
        updated.replace(e.start, e.end - e.start, e.replacement);
    }
    return updated;
}
std::vector<std::pair<std::string_view, bool>> split_diff_lines(std::string_view text) {
    std::vector<std::pair<std::string_view, bool>> lines;
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos) {
            lines.emplace_back(text.substr(pos), false);
            break;
        }
        std::string_view line = text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        lines.emplace_back(line, true);
        pos = nl + 1;
    }
    return lines;
}
std::string build_unified_diff(std::string_view rel_path, std::string_view before,
                               std::string_view after) {
    if (before == after) {
        return {};
    }
    const auto old_lines = split_diff_lines(before);
    const auto new_lines = split_diff_lines(after);
    const size_t old_n = old_lines.size();
    const size_t new_n = new_lines.size();
    size_t prefix = 0;
    while (prefix < old_n && prefix < new_n && old_lines[prefix] == new_lines[prefix]) {
        ++prefix;
    }
    size_t suffix = 0;
    while (prefix + suffix < old_n && prefix + suffix < new_n &&
           old_lines[old_n - 1 - suffix] == new_lines[new_n - 1 - suffix]) {
        ++suffix;
    }
    struct DiffOp {
        char kind; // ' ', '-', '+'
        size_t old_idx;
        size_t new_idx;
    };
    std::vector<DiffOp> ops;
    ops.reserve(old_n + new_n);
    for (size_t i = 0; i < prefix; ++i) {
        ops.push_back({' ', i, i});
    }
    const size_t m = old_n - prefix - suffix;
    const size_t n = new_n - prefix - suffix;
    if (m > 0 || n > 0) {
        if ((m + 1) * (n + 1) <= 250000) {
            const size_t stride = n + 1;
            std::vector<uint32_t> dp((m + 1) * stride, 0);
            for (size_t i = m; i > 0; --i) {
                for (size_t j = n; j > 0; --j) {
                    if (old_lines[prefix + i - 1] == new_lines[prefix + j - 1]) {
                        dp[(i - 1) * stride + (j - 1)] = dp[i * stride + j] + 1;
                    } else {
                        dp[(i - 1) * stride + (j - 1)] =
                            std::max(dp[i * stride + (j - 1)], dp[(i - 1) * stride + j]);
                    }
                }
            }
            size_t i = 0, j = 0;
            while (i < m && j < n) {
                if (old_lines[prefix + i] == new_lines[prefix + j]) {
                    ops.push_back({' ', prefix + i, prefix + j});
                    ++i;
                    ++j;
                } else if (dp[(i + 1) * stride + j] >= dp[i * stride + (j + 1)]) {
                    ops.push_back({'-', prefix + i, prefix + j});
                    ++i;
                } else {
                    ops.push_back({'+', prefix + i, prefix + j});
                    ++j;
                }
            }
            while (i < m) {
                ops.push_back({'-', prefix + i, prefix + j});
                ++i;
            }
            while (j < n) {
                ops.push_back({'+', prefix + i, prefix + j});
                ++j;
            }
        } else {
            for (size_t i = 0; i < m; ++i) {
                ops.push_back({'-', prefix + i, prefix});
            }
            for (size_t j = 0; j < n; ++j) {
                ops.push_back({'+', prefix + m, prefix + j});
            }
        }
    }
    for (size_t k = 0; k < suffix; ++k) {
        ops.push_back({' ', old_n - suffix + k, new_n - suffix + k});
    }
    std::ostringstream out;
    out << "--- a/" << rel_path << "\n+++ b/" << rel_path << '\n';
    constexpr size_t context = 3;
    size_t idx = 0;
    while (idx < ops.size()) {
        while (idx < ops.size() && ops[idx].kind == ' ') {
            ++idx;
        }
        if (idx == ops.size()) {
            break;
        }
        const size_t hunk_start = idx > context ? idx - context : 0;
        size_t hunk_end = idx;
        size_t tail_ctx = 0;
        while (idx < ops.size()) {
            if (ops[idx].kind != ' ') {
                hunk_end = idx + 1;
                tail_ctx = 0;
            } else {
                ++tail_ctx;
                if (tail_ctx > context * 2) {
                    break;
                }
                if (tail_ctx <= context) {
                    hunk_end = idx + 1;
                }
            }
            ++idx;
        }
        size_t old_count = 0, new_count = 0;
        for (size_t k = hunk_start; k < hunk_end; ++k) {
            if (ops[k].kind != '+') {
                ++old_count;
            }
            if (ops[k].kind != '-') {
                ++new_count;
            }
        }
        const size_t old_start =
            old_count == 0 ? ops[hunk_start].old_idx : ops[hunk_start].old_idx + 1;
        const size_t new_start =
            new_count == 0 ? ops[hunk_start].new_idx : ops[hunk_start].new_idx + 1;
        out << "@@ -" << old_start << ',' << old_count << " +" << new_start << ',' << new_count
            << " @@\n";
        for (size_t k = hunk_start; k < hunk_end; ++k) {
            const auto& op = ops[k];
            const auto line = op.kind == '+' ? new_lines[op.new_idx] : old_lines[op.old_idx];
            out << op.kind << line.first << '\n';
            if (!line.second) {
                out << "\\ No newline at end of file\n";
            }
        }
    }
    return out.str();
}
std::string edit_label(const FixEdit& e) {
    std::string tag = !e.rule.empty() ? e.rule : e.code;
    if (tag.empty()) {
        tag = "fix";
    }
    return tag + "@" + std::to_string(e.start) + ".." + std::to_string(e.end);
}
// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct ParsedMigrationDiagnostics {
    std::map<fs::path, std::vector<FixEdit>> by_file;
    std::map<fs::path, std::string> rel_names;
    std::vector<DeferredMigrationItem> deferred;
    size_t machine_fix_groups = 0;
};
ParsedMigrationDiagnostics
collect_migration_diagnostics(const crux::lsp::Json& diagnostics, const fs::path& root,
                              const fs::path& norm_root, const fs::path& norm_root_raw,
                              const std::vector<fs::path>& excluded_roots,
                              std::string_view migrate_target) {
    ParsedMigrationDiagnostics out;
    size_t next_fix_id = 1;
    std::set<std::tuple<std::string, size_t, size_t, std::string, std::string>> seen_deferred;
    for (const auto& diag : diagnostics.items()) {
        const auto code = diag.string_at("code") ? *diag.string_at("code") : std::string();
        const auto severity =
            diag.string_at("severity") ? *diag.string_at("severity") : std::string();
        const auto msg = diag.string_at("message") ? *diag.string_at("message") : std::string();
        const auto rule = diag.string_at("rule") ? *diag.string_at("rule") : std::string();
        const auto* explicit_mig = diag.string_at("migration_id");
        const auto* guide = (explicit_mig && !explicit_mig->empty())
                                ? crux::diagnostic_rules::find_migration_guide(*explicit_mig)
                                : crux::diagnostic_rules::migration_guide_for(rule, code);
        const std::string diag_mig_id = (explicit_mig && !explicit_mig->empty())
                                            ? *explicit_mig
                                            : (guide ? guide->id() : std::string());
        if (migrate_target != "all" && diag_mig_id != migrate_target) {
            continue;
        }
        const auto* primary_span = diag.get("primary_span");
        const auto primary_file_raw = (primary_span && primary_span->string_at("file"))
                                          ? *primary_span->string_at("file")
                                          : std::string();
        const size_t primary_line = static_cast<size_t>(
            primary_span ? primary_span->integer_at("start_line").value_or(0) : 0);
        const size_t primary_col = static_cast<size_t>(
            primary_span ? primary_span->integer_at("start_column").value_or(0) : 0);

        const auto* fixes = diag.get("fixes");
        bool has_any_fix = false;
        bool has_review = false;
        if (fixes && fixes->is_array()) {
            for (const auto& fix : fixes->items()) {
                has_any_fix = true;
                const auto* applicability = fix.string_at("applicability");
                if (applicability && *applicability == "requires_review") {
                    has_review = true;
                    continue;
                }
                if (!applicability || *applicability != "machine_applicable") {
                    throw cp::Error(
                        "PKG0011",
                        "malformed diagnostic fix missing or unsupported applicability for " +
                            code);
                }
                const auto* edit_list = fix.get("edits");
                if (!edit_list || !edit_list->is_array() || edit_list->items().empty()) {
                    throw cp::Error("PKG0011",
                                    "malformed machine_applicable fix without edits for " + code);
                }
                const size_t fix_id = next_fix_id++;
                size_t edit_idx = 0;
                struct PendingResolvedEdit {
                    fs::path path;
                    std::string rel;
                    FixEdit edit;
                };
                std::vector<PendingResolvedEdit> pending_group;
                bool touched_workspace = false;
                bool skipped_external = false;
                for (const auto& edit : edit_list->items()) {
                    const auto* file = edit.string_at("file");
                    const auto* repl = edit.string_at("replacement");
                    const auto* orig_sha = edit.string_at("original_sha256");
                    const auto start = edit.integer_at("start_byte");
                    const auto end = edit.integer_at("end_byte");
                    if (!file || !repl || !start || !end || *start < 0 || *end < *start) {
                        throw cp::Error("PKG0011", "malformed diagnostic edit payload for " + code);
                    }
                    const auto resolved = resolve_fix_target_path(root, norm_root_raw, norm_root,
                                                                  excluded_roots, *file);
                    if (!resolved) {
                        skipped_external = true;
                        continue;
                    }
                    touched_workspace = true;
                    pending_group.push_back(
                        {resolved->first,
                         resolved->second,
                         {static_cast<size_t>(*start), static_cast<size_t>(*end), primary_line,
                          primary_col, *repl, orig_sha ? *orig_sha : std::string(), code, msg, rule,
                          diag_mig_id, fix_id, edit_idx++}});
                }
                if (touched_workspace && skipped_external) {
                    throw cp::Error(
                        "PKG0011",
                        "multi-edit fix for " + code +
                            " spans outside workspace boundary; refusing partial application");
                }
                if (touched_workspace) {
                    for (auto& item : pending_group) {
                        out.rel_names[item.path] = std::move(item.rel);
                        out.by_file[item.path].push_back(std::move(item.edit));
                    }
                    ++out.machine_fix_groups;
                }
            }
        }
        const bool should_defer =
            has_review || (!has_any_fix && (!diag_mig_id.empty() || severity == "error"));
        if (should_defer) {
            std::string display_file = primary_file_raw;
            if (!primary_file_raw.empty()) {
                std::error_code ec;
                const auto abs_primary = fs::weakly_canonical(fs::path(primary_file_raw), ec);
                if (!ec) {
                    const auto rel_primary = abs_primary.lexically_relative(norm_root);
                    if (!rel_primary.empty() && *rel_primary.begin() != "..") {
                        display_file = rel_primary.generic_string();
                    }
                }
            }
            const auto key = std::make_tuple(display_file, primary_line, primary_col, code, rule);
            if (seen_deferred.insert(key).second) {
                std::string guide_url = "docs/migration/language.md";
                if (guide && guide->anchor && *guide->anchor) {
                    guide_url += std::string("#") + guide->anchor;
                }
                out.deferred.push_back({std::move(display_file), primary_line, primary_col, code,
                                        rule, diag_mig_id, std::move(guide_url), msg});
            }
        }
    }
    return out;
}
int run_migrate_fix_command(
    const fs::path& root, const cp::Graph& graph, const cp::FeatureSets& feature_sets,
    const std::vector<std::string>& profile_chain, const fs::path& custom_cache_root,
    bool custom_cache, const crux::TargetDescription& selected, bool release,
    const std::string& cpu, const std::vector<std::string>& target_features,
    const std::string& error_limit, const std::string& borrow_scale,
    const std::string& priority_flag, const std::string& migrate_target, bool dry_run,
    const fs::path& diagnostics_json_path,
    const std::vector<std::pair<std::string, std::string>>& diag_environment, Report& report) {
    crux::lsp::Json parsed;
    if (!diagnostics_json_path.empty()) {
        const auto abs_diag = fs::absolute(diagnostics_json_path).lexically_normal();
        const auto read = crux::read_bounded(abs_diag, crux::source_size_limit());
        if (read.status != crux::BoundedRead::Ok) {
            throw cp::Error("PKG0002", "cannot read diagnostics json: " + abs_diag.string());
        }
        parsed = crux::lsp::parse_json(read.text);
    } else {
        auto checked = invoke_fix_compiler_check(root, graph, feature_sets, profile_chain,
                                                 custom_cache_root, custom_cache, selected, release,
                                                 cpu, target_features, error_limit, borrow_scale,
                                                 priority_flag, "1.2", diag_environment);
        report.compiler = std::move(checked);
        parsed = crux::lsp::parse_json(report.compiler->out);
    }
    const auto* diagnostics = parsed.get("diagnostics");
    if (!diagnostics || !diagnostics->is_array()) {
        if (!report.json) {
            report.compiler.reset();
        }
        report.emit(1, "PKG0002", "invalid compiler diagnostics JSON output");
        return 1;
    }

    const auto norm_root = fs::weakly_canonical(root);
    const auto norm_root_raw = fs::absolute(root).lexically_normal();
    const auto excluded_roots = dependency_roots(graph, norm_root);
    auto plan = collect_migration_diagnostics(*diagnostics, root, norm_root, norm_root_raw,
                                              excluded_roots, migrate_target);

    struct PlannedFile {
        fs::path file_path;
        std::string rel_path;
        std::string updated;
        std::string diff;
        size_t edit_count = 0;
    };
    std::vector<PlannedFile> planned_files;
    size_t total_edits = 0;
    std::string combined_diff;

    for (auto& [file_path, edits] : plan.by_file) {
        const auto& rel_str = plan.rel_names[file_path];
        const auto read = crux::read_bounded(file_path, crux::source_size_limit());
        if (read.status != crux::BoundedRead::Ok) {
            throw cp::Error("PKG0002", "cannot read fix target source: " + rel_str);
        }
        const std::string& text = read.text;
        const std::string file_sha = crux::sha256_hex(text);

        for (const auto& e : edits) {
            if (e.original_sha256.empty() || e.original_sha256 != file_sha) {
                std::string msg = "stale diagnostic edit for ";
                msg += rel_str;
                msg += ':';
                msg += std::to_string(e.line);
                msg += ':';
                msg += std::to_string(e.column);
                msg += " [";
                msg += edit_label(e);
                msg += "]: expected sha256 ";
                msg += e.original_sha256.empty() ? std::string_view("<missing>")
                                                 : std::string_view(e.original_sha256);
                msg += ", found ";
                msg += file_sha;
                throw cp::Error("PKG0011", msg);
            }
            if (e.end > text.size() || e.start > e.end) {
                throw cp::Error("PKG0011", "out-of-range diagnostic edit in " + rel_str + " [" +
                                               edit_label(e) + "]");
            }
        }

        std::sort(edits.begin(), edits.end(), [](const FixEdit& a, const FixEdit& b) {
            return std::tie(a.start, a.end, a.fix_id, a.edit_index) <
                   std::tie(b.start, b.end, b.fix_id, b.edit_index);
        });
        for (size_t i = 1; i < edits.size(); ++i) {
            const auto& prev = edits[i - 1];
            const auto& curr = edits[i];
            const bool overlaps = curr.start < prev.end;
            const bool same_insert =
                prev.start == prev.end && curr.start == curr.end && prev.start == curr.start;
            if (overlaps || same_insert) {
                throw cp::Error("PKG0011", "overlapping edits in " + rel_str + ": " +
                                               edit_label(prev) + " conflicts with " +
                                               edit_label(curr));
            }
        }

        auto expanded = edits;
        apply_empty_line_expansion(text, expanded);
        std::string updated = apply_edits_in_memory(text, expanded);
        if (updated != text) {
            std::string diff = build_unified_diff(rel_str, text, updated);
            total_edits += expanded.size();
            combined_diff += diff;
            planned_files.push_back(
                {file_path, rel_str, std::move(updated), std::move(diff), expanded.size()});
        }
    }

    if (!dry_run) {
        for (const auto& pf : planned_files) {
            crux::replace_file(pf.file_path, pf.updated);
        }
        if (diagnostics_json_path.empty()) {
            if (!planned_files.empty()) {
                auto recheck = invoke_fix_compiler_check(
                    root, graph, feature_sets, profile_chain, custom_cache_root, custom_cache,
                    selected, release, cpu, target_features, error_limit, borrow_scale,
                    priority_flag, "1.2", diag_environment);
                const auto recheck_parsed = crux::lsp::parse_json(recheck.out);
                const auto* recheck_diags = recheck_parsed.get("diagnostics");
                if (!recheck_diags || !recheck_diags->is_array()) {
                    throw cp::Error("PKG0011",
                                    "post-apply verification failed: invalid compiler report");
                }
                const auto second_plan = collect_migration_diagnostics(
                    *recheck_diags, root, norm_root, norm_root_raw, excluded_roots, migrate_target);
                if (!second_plan.by_file.empty()) {
                    throw cp::Error("PKG0011", "post-apply verification failed: " +
                                                   std::to_string(second_plan.machine_fix_groups) +
                                                   " mechanical fix(es) remain after apply");
                }
                plan.deferred = second_plan.deferred;
            }
            report.migration.verified_empty_second_diff = true;
        }
    }

    report.migration.active = true;
    report.migration.migrate_target = migrate_target;
    report.migration.dry_run = dry_run;
    report.migration.files_changed = planned_files.size();
    report.migration.edits_applied = total_edits;
    report.migration.unified_diff = std::move(combined_diff);
    report.migration.deferred = std::move(plan.deferred);

    if (!report.json) {
        report.compiler.reset();
        if (!report.quiet) {
            const auto p = crux::ansi_palette(report.color);
            if (dry_run) {
                std::cerr << p.cyan_bold << "Dry run (--migrate " << migrate_target
                          << "):" << p.reset << " would apply " << total_edits << " edit(s) in "
                          << planned_files.size() << " file(s)\n";
            } else if (total_edits > 0) {
                std::cerr << p.green_bold << "Migrated (--migrate " << migrate_target
                          << "):" << p.reset << " applied " << total_edits << " edit(s) in "
                          << planned_files.size() << " file(s)\n";
            } else {
                std::cerr << "No mechanical migration fixes needed for " << migrate_target << '\n';
            }
            if (!report.migration.deferred.empty()) {
                std::cerr << p.yellow_bold << "Deferred manual review items ("
                          << report.migration.deferred.size() << "):" << p.reset << '\n';
                for (const auto& item : report.migration.deferred) {
                    const std::string tag =
                        item.rule.empty() ? item.code : (item.code + "/" + item.rule);
                    std::cerr << "  " << item.file << ':' << item.line << ':' << item.column << " ["
                              << tag << "] -> see " << item.guide << '\n';
                }
            }
        }
    }
    report.emit(0);
    return 0;
}
int run_fix_command(const fs::path& root, const cp::Graph& graph,
                    const cp::FeatureSets& feature_sets,
                    const std::vector<std::string>& profile_chain,
                    const fs::path& custom_cache_root, bool custom_cache,
                    const crux::TargetDescription& selected, bool release, const std::string& cpu,
                    const std::vector<std::string>& target_features, const std::string& error_limit,
                    const std::string& borrow_scale, const std::string& priority_flag, bool dry_run,
                    const std::set<std::string>& code_filters, bool include_tests,
                    const std::vector<cp::Graph>& test_graphs,
                    const cp::FeatureSets& test_feature_sets,
                    const std::vector<std::pair<std::string, std::string>>& diag_environment,
                    Report& report) {
    const auto norm_root = fs::weakly_canonical(root);
    const auto norm_root_raw = fs::absolute(root).lexically_normal();
    const auto excluded_roots = dependency_roots(graph, norm_root);
    std::map<fs::path, std::vector<FixEdit>> by_file;
    auto collect_from_check = [&](const crux::ProcessOutput& checked) -> bool {
        report.compiler = checked;
        const auto parsed = crux::lsp::parse_json(checked.out);
        const auto* status = parsed.string_at("status");
        const auto* diagnostics = parsed.get("diagnostics");
        if (!status || *status != "success" || !diagnostics || !diagnostics->is_array()) {
            if (!report.json && diagnostics && diagnostics->is_array()) {
                const auto p = crux::ansi_palette(report.color);
                for (const auto& diag : diagnostics->items()) {
                    const auto* sev = diag.string_at("severity");
                    if (!sev || *sev != "error") {
                        continue;
                    }
                    const auto* code = diag.string_at("code");
                    const auto* msg = diag.string_at("message");
                    const auto* span = diag.get("primary_span");
                    const auto* file = span ? span->string_at("file") : nullptr;
                    const auto line = span ? span->integer_at("start_line").value_or(0) : 0;
                    const auto col = span ? span->integer_at("start_column").value_or(0) : 0;
                    std::cerr << (file ? *file : std::string()) << ':' << line << ':' << col << ": "
                              << p.red_bold << "error " << (code ? *code : std::string()) << p.reset
                              << ": " << (msg ? *msg : std::string()) << '\n';
                }
            }
            if (!report.json) {
                report.compiler.reset();
            }
            report.emit(1, "PKG0010", "cannot apply fixes while compilation errors exist");
            return false;
        }
        for (const auto& diag : diagnostics->items()) {
            const auto code = diag.string_at("code") ? *diag.string_at("code") : std::string();
            if (!code_filters.empty() && !code_filters.contains(code)) {
                continue;
            }
            const auto* fixes = diag.get("fixes");
            if (!fixes || !fixes->is_array()) {
                continue;
            }
            const auto msg = diag.string_at("message") ? *diag.string_at("message") : std::string();
            const auto* primary_span = diag.get("primary_span");
            const size_t primary_line = static_cast<size_t>(
                primary_span ? primary_span->integer_at("start_line").value_or(0) : 0);
            const size_t primary_col = static_cast<size_t>(
                primary_span ? primary_span->integer_at("start_column").value_or(0) : 0);
            for (const auto& fix : fixes->items()) {
                const auto* applicability = fix.string_at("applicability");
                if (!applicability || *applicability != "machine_applicable") {
                    continue;
                }
                const auto* edit_list = fix.get("edits");
                if (!edit_list || !edit_list->is_array()) {
                    continue;
                }
                for (const auto& edit : edit_list->items()) {
                    const auto* file = edit.string_at("file");
                    const auto* repl = edit.string_at("replacement");
                    const auto* orig_sha = edit.string_at("original_sha256");
                    const auto start = edit.integer_at("start_byte");
                    const auto end = edit.integer_at("end_byte");
                    if (!file || !repl || !start || !end || *start < 0 || *end < *start) {
                        continue;
                    }
                    const auto resolved = resolve_fix_target_path(root, norm_root_raw, norm_root,
                                                                  excluded_roots, *file);
                    if (!resolved) {
                        continue;
                    }
                    by_file[resolved->first].push_back({static_cast<size_t>(*start),
                                                        static_cast<size_t>(*end),
                                                        primary_line,
                                                        primary_col,
                                                        *repl,
                                                        orig_sha ? *orig_sha : std::string(),
                                                        code,
                                                        msg,
                                                        {},
                                                        {},
                                                        0,
                                                        0});
                }
            }
        }
        return true;
    };

    const auto checked = invoke_fix_compiler_check(
        root, graph, feature_sets, profile_chain, custom_cache_root, custom_cache, selected,
        release, cpu, target_features, error_limit, borrow_scale, priority_flag, "1.1",
        diag_environment, include_tests);
    if (!collect_from_check(checked)) {
        return 1;
    }
    if (include_tests) {
        for (const auto& test_graph : test_graphs) {
            const auto test_checked = invoke_fix_compiler_check(
                root, test_graph, test_feature_sets, profile_chain, custom_cache_root, custom_cache,
                selected, release, cpu, target_features, error_limit, borrow_scale, priority_flag,
                "1.1", diag_environment, false);
            if (!collect_from_check(test_checked)) {
                return 1;
            }
        }
    }

    size_t total_fixes = 0;
    size_t modified_files = 0;
    const auto p = crux::ansi_palette(report.color);
    for (auto& [file_path, edits] : by_file) {
        const auto read = crux::read_bounded(file_path, crux::source_size_limit());
        if (read.status != crux::BoundedRead::Ok) {
            continue;
        }
        const std::string& text = read.text;
        const std::string file_sha = crux::sha256_hex(text);
        std::sort(edits.begin(), edits.end(), [](const FixEdit& a, const FixEdit& b) {
            return std::tie(a.start, a.end, a.replacement, a.code) <
                   std::tie(b.start, b.end, b.replacement, b.code);
        });
        edits.erase(std::unique(edits.begin(), edits.end(),
                                [](const FixEdit& a, const FixEdit& b) {
                                    return a.start == b.start && a.end == b.end &&
                                           a.replacement == b.replacement && a.code == b.code &&
                                           a.original_sha256 == b.original_sha256;
                                }),
                    edits.end());
        std::vector<FixEdit> kept;
        size_t last_end = 0;
        for (const auto& e : edits) {
            if (!e.original_sha256.empty() && e.original_sha256 != file_sha) {
                continue;
            }
            const bool same_insert = !kept.empty() && e.start == e.end &&
                                     kept.back().start == kept.back().end &&
                                     e.start == kept.back().start;
            if (e.end > text.size() || e.start < last_end || same_insert) {
                continue;
            }
            kept.push_back(e);
            last_end = e.end;
        }
        if (kept.empty()) {
            continue;
        }
        apply_empty_line_expansion(text, kept);
        std::string updated = apply_edits_in_memory(text, kept);
        if (updated != text) {
            total_fixes += kept.size();
            ++modified_files;
            const auto rel_str = file_path.lexically_relative(norm_root).generic_string();
            if (dry_run) {
                if (!report.json && !report.quiet) {
                    for (const auto& e : kept) {
                        std::cerr << p.cyan_bold << "would fix" << p.reset << ' ' << rel_str << ':'
                                  << e.line << ':' << e.column << ": [" << e.code << "] "
                                  << e.message << '\n';
                    }
                }
            } else {
                crux::replace_file(file_path, updated);
            }
        }
    }

    if (!report.json) {
        report.compiler.reset();
        if (!report.quiet) {
            if (dry_run) {
                std::cerr << p.cyan_bold << "Dry run:" << p.reset << " would apply " << total_fixes
                          << " fix(es) in " << modified_files << " file(s)\n";
            } else if (total_fixes > 0) {
                std::cerr << p.green_bold << "Fixed" << p.reset << ' ' << total_fixes
                          << " issue(s) in " << modified_files << " file(s)\n";
            } else {
                std::cerr << "No fixable issues found\n";
            }
        }
    }
    report.emit(0);
    return 0;
}
void help() {
    const std::string cli(crux::invoked_brand_cli());
    const std::string cc(crux::invoked_brand_compiler());
    const std::string title = crux::invoked_as_legacy_crux() ? "Crux" : "Agni";
    std::cout
        << title << " project tool " CRUX_COMPILER_VERSION "\n"
        << "  " << cli << " new DIRECTORY [--lib]\n"
        << "  " << cli << " migrate [--dry-run] [--manifest-path PATH] [--format json]\n"
        << "  " << cli << " add PKG[@VER] [VER] [--registry R] | ALIAS --path DIR | --git URL ...\n"
        << "  " << cli << " update [ALIAS] [--manifest-path PATH] [--offline]\n"
        << "  " << cli << " login [--registry R] [--device | --token [TOK]]\n"
        << "  " << cli << " logout [--registry R]\n"
        << "  " << cli << " publish [--dry-run] [--allow-dirty] [--registry R]\n"
        << "  " << cli << " yank [--undo] PKG@VER [--reason R] [--registry R]\n"
        << "  " << cli << " owner (add|remove|list) PKG [LOGIN] [--registry R]\n"
        << "  " << cli
        << " upgrade [--check] [--version VER] [--force] [--repo OWNER/REPO] [--api-url URL]  "
           "(alias: self-update)\n"
        << "  " << cli
        << " fetch|check|build|run|test|plan [--manifest-path PATH] [--locked] [--offline]\n"
        << "  " << cli << " check [--lint] [--doc-check] [--test] [--deny-warnings]\n"
        << "  " << cli << " lint [--deny-warnings] [--test]\n"
        << "  " << cli
        << " fix [--dry-run] [--code CODE[,...]] [--test] [--migrate <ID|all> [--apply]] "
           "[--manifest-path PATH] [--profile NAME] [--features A,B] [--release]\n"
        << "  " << cli << " clean [--manifest-path PATH] [--build-dir PATH]\n"
        << "  " << cli
        << " build|run [--release] [-o PATH] [--timings PATH.json] [-j N]  (codegen "
           "threads)\n"
        << "  " << cli
        << " build|run|test|bench|fuzz|clean [--build-dir PATH]  (override .agni/build; "
        << (crux::invoked_as_legacy_crux()
                ? "env AGNI_BUILD_DIR / CRUX_BUILD_DIR, or [build] dir)\n"
                : "env AGNI_BUILD_DIR, or [build] dir)\n")
        << "  " << cli
        << " build|run [--copy-to PATH]  (copy built artifact and sidecars to DIR; or "
           "[build] copy_to)\n"
        << "  " << cli
        << " check|build|run [--deny-panic-from=SYM,..] [--panic-allowlist=FILE]  "
           "(export C fns that must not panic; default: [lib] deny-panic-from / "
           "panic-allowlist)\n"
        << "  " << cli
        << " check|build|run|test [--profile NAME] [--features A,B] "
           "[--no-default-features] [--all-features]  ([features], [profile.<name>] inherits)\n"
        << "  " << cli
        << " check|build|run|test [--error-limit N]  (per-file parser errors, 0 = "
           "unlimited)\n"
        << "  " << cli
        << " check|build|run|test [--borrow-work-scale N]  (borrow-check work budget per "
           "function x N, 0 = unlimited)\n"
        << "  " << cli
        << " build|run|test [--no-incremental]  (read no build cache: a clean-equivalent "
           "build; env AGNI_NO_INCREMENTAL=1)\n"
        << "  " << cli
        << " check|build|run|test|bench|fuzz|doc [--cache-dir PATH]  (override "
           ".agni/compiler and c-source cache root; "
        << (crux::invoked_as_legacy_crux() ? "env AGNI_CACHE_DIR / CRUX_CACHE_DIR)\n"
                                           : "env AGNI_CACHE_DIR)\n")
        << "  " << cli
        << " build|run|test [--verify-incremental]  (then a clean shadow build in a temp "
           "dir; a differing object / executable is an error with a repro dump)\n"
        << "  " << cli
        << " build|run|test [--explain-cache]  (print cache hit/miss reasons to stderr)\n"
        << "  " << cli
        << " build|run|test [--dev-shared-deps|--no-dev-shared-deps]  (opt-in O0 dev builds: "
           "cache unchanged stdlib + vendored C in a shared library; AGNI_DEV_SHARED_DEPS=1|0)\n"
        << "  " << cli
        << " test [FILTER] [--exclude FILTER]... [--tag TAG]... [--exclude-tag TAG]... "
           "[-j N] [--test-jobs N] [--fail-fast] [--separate-test-bins] [--release]  (`test` "
           "declarations run in "
           "parallel by default, then `@test::serial` tests and standalone tests/*.agni programs; "
           "zero means success; every test runs and each failure is summarized, --fail-fast "
           "stops at the first; FILTER / --exclude match a test's `module::name` or a program's "
           "file stem by substring, --tag skips the untagged programs)\n"
        << "  " << cli
        << " bench [FILTER] [--dev] [--ab OTHER_BIN] [--max-ratio R] [--save FILE] [--json]\n"
        << "  " << cli
        << " build|run|test [--debug[=none|lines|full]]  (debug info; bare = full; "
           "default: [profile.dev|release] debug, else dev full, release none)\n"
        << "  " << cli
        << " build|run|test [--opt-level=0|1|2|3]  (1 = fast-dev, 3 = O3; default: "
           "[profile.dev|release] opt-level, else dev 0, release 2)\n"
        << "  " << cli
        << " build|run|test [--lto=off|full]  (default: [profile.dev|release] lto, else off; "
           "thin = full alias)\n"
        << "  " << cli
        << " build|run|test [--sanitize=none|address]  (default: [profile.dev|release] "
           "sanitize, else none; "
        << cli << " capabilities lists the sets)\n"
        << "  " << cli
        << " fuzz MODULE::FN [--sanitize=fuzzer|address,fuzzer] [-- LIBFUZZER-ARGS]  "
           "(default address,fuzzer; corpus target/fuzz/MODULE.FN/corpus)\n"
        << "  " << cli
        << " bind-c --header H --module M --target T --out F  (C header -> Agni "
           "bindings; "
        << cli << " bind-c --help)\n"
        << "  " << cli
        << " bind-c --vendor [--manifest-path PATH] [--target T]  ([c-import.*] outputs "
           "-> vendor/c-import, builds then need no libclang)\n"
        << "  " << cli
        << " symbolize EXE [LOG]  (panic trace -> function at file:line; LOG default "
           "stdin)\n"
        << "  " << cli
        << " explain CODE [--color=auto|always|never]  (explain a diagnostic code, e.g. "
           "E0202)\n"
        << "  " << cli << " doc [--out DIR] [--open]  (API doc site, default build/doc)\n"
        << "  " << cli
        << " fmt [FILE|DIR|@LIST]... [--check] [--config PATH]  (no operand = package)\n"
        << "  " << cli << " fmt --stdin --stdin-filepath PATH\n"
        << "  " << cli << " lsp [--stdio]  (language server over stdio; analysis only)\n"
        << "  " << cli << " capabilities [--format json]\n"
        << "  " << cc << " check|build FILE.agni  (direct standalone compiler)\n"
        << "  -q, --quiet / -v, --verbose  (suppress status output / print resolved config and "
           "commands)\n"
        << "  --color=auto|always|never / --diagnostic-style=auto|short|plain|rich  (diagnostic "
           "output)\n"
        << "  --diagnostics-version 1.1|1.2  (check or build with --format json)\n"
        << "  --progress=auto|always|never  (build / run / test stage progress on stderr; default "
           "auto = a terminal only; AGNI_PROGRESS)\n"
        << "  --priority=below-normal|normal|high  (OS scheduling priority; default below-normal "
           "on >2 CPUs: clears EcoQoS and lowers workers/linker, never the programs run / "
           "tested / benchmarked; normal leaves OS defaults "
           "untouched; high opts out of OS EcoQoS without altering an inherited lower priority "
           "class; AGNI_PRIORITY)\n"
        << "Project machine reports embed compiler JSON as compiler_report_json; no human prose is "
           "parsed.\n";
}
// D70: the no-op check of `cruxc build` (src/noop.hpp, the same code cruxc runs first), run in
// this process with the request crux would pass: a hit spawns no compiler and reports what cruxc
// would have. Anything this cannot decide is a miss; cruxc then decides. Test-only:
// CRUX_INTERNAL_NOOP=spawn always spawns (the parity tests compare both decisions).
struct InProcessHit {
    crux::ProcessOutput output;
    fs::path executable;
};
std::optional<InProcessHit> noop_in_process(
    const fs::path& compiler, const std::string& plan_text, const fs::path& entry_source,
    const fs::path& cache_root, const fs::path& destination, const fs::path& timings_path,
    const std::string& option, const std::string& debug, const std::string& sanitize,
    const std::string& jobs, const std::string& borrow_scale, const crux::TargetDescription& target,
    bool json, crux::DiagnosticVersion version, const std::string& library,
    const std::string& header, const std::vector<std::string>& link_archives, bool link_cpp,
    const std::string& lto, const std::string& backend_key, bool dev_shared_deps,
    bool& checked_miss, bool explain_cache, std::string& explain_text) {
    checked_miss = false;
    explain_text.clear();
    try {
        if (crux::environment_value("CRUX_INTERNAL_NOOP") == std::optional<std::string>("spawn")) {
            return std::nullopt;
        }
        crux::NoopRequest request;
        request.toolchain = crux::noop_toolchain(compiler, CRUX_BUILD_ID);
        // As cruxc derives them from `build <entry> --source-plan P --cache-root C -o D`.
        request.source_path = fs::absolute(entry_source).lexically_normal().string();
        request.module_root = fs::path(request.source_path).parent_path();
        request.requested_output = fs::absolute(destination).lexically_normal();
        request.cache_root = cache_root;
        request.timings_path = timings_path;
        crux::Source diagnostics{"<source plan>", "", {}};
        const auto plan = crux::read_source_plan(diagnostics, "inputs.toml", &plan_text);
        request.source_plan = plan.get();
        request.target = &target;
        request.option = option;
        request.debug = debug;
        request.sanitize = sanitize;
        request.library = library;
        request.header = header;
        request.link_archives = link_archives;
        request.link_cpp = link_cpp;
        request.lto = lto;
        request.backend = backend_key;
        request.dev_shared_deps = dev_shared_deps;
        request.jobs = jobs.empty() ? 0 : crux::parse_count(jobs).value_or(0);
        if (!borrow_scale.empty()) {
            const auto scale = crux::parse_count(borrow_scale);
            if (!scale) {
                return std::nullopt;
            }
            request.borrow_work_scale = *scale;
        }
        if (!crux::noop_allowed(request)) {
            return std::nullopt;
        }
        crux::Timings timings;
        timings.origin = driver_start; // P2 a0: a hit's total_ms covers the driver too
        std::optional<crux::Digest> secret;
        std::optional<crux::BoundedRead> entry_read;
        const auto hit = crux::check_noop(request, timings, secret, entry_read,
                                          explain_cache ? &explain_text : nullptr);
        if (!hit) {
            checked_miss = true;
            return std::nullopt;
        }
        if (!timings_path.empty()) {
            crux::write_file(timings_path, timings.json(crux::llvm_library_mapped()));
        }
        auto [out, err] = crux::noop_hit_report(request, json, target.name, hit->output, version);
        if (explain_cache && !explain_text.empty()) {
            err += explain_text;
        }
#ifdef _WIN32
        // cruxc writes its report through text-mode stdout / stderr: captured, lines end CRLF.
        for (auto* text : {&out, &err}) {
            std::string translated;
            for (char c : *text) {
                if (c == '\n') {
                    translated += '\r';
                }
                translated += c;
            }
            *text = std::move(translated);
        }
#endif
        return InProcessHit{{0, std::move(out), std::move(err)}, hit->output};
    } catch (...) {
        return std::nullopt;
    }
}
} // namespace
int run_project(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "fmt") {
        return crux::run_formatter(argc - 1, argv + 1);
    }
    if (argc > 1 && std::string_view(argv[1]) == "explain") {
        return crux::run_explain(argc - 1, argv + 1);
    }
    if (argc > 1 && std::string_view(argv[1]) == "lsp") {
        return crux::lsp::run_language_server(argc - 1, argv + 1);
    }
    if (argc > 1 && std::string_view(argv[1]) == "bind-c" &&
        (argc < 3 || std::string_view(argv[2]) != "--vendor")) {
        // R6a.9 (D984): the only path that loads libclang (`--vendor` is a project command).
        return crux::bind_c::run_bind_c(argc - 1, argv + 1);
    }
    if (argc > 1 && std::string_view(argv[1]) == "symbolize") {
        // H1.6 (D85): `crux symbolize <exe> [<log>]` (log default stdin) -> symbolized log.
        if (argc < 3 || argc > 4) {
            std::cerr << "usage: " << crux::invoked_brand_cli() << " symbolize <exe> [<log>]\n";
            return 2;
        }
        try {
            // H1.6b (D524): the log is bounded (file or stdin), read in chunks up to the cap.
            // Bytes in, bytes out: non-frame lines (CRLF included) pass through unchanged.
#ifdef _WIN32
            _setmode(_fileno(stdin), _O_BINARY);
            _setmode(_fileno(stdout), _O_BINARY);
#endif
            std::string log;
            std::ifstream file;
            if (argc == 4) {
                file.open(argv[3], std::ios::binary);
                if (!file) {
                    throw std::runtime_error(std::string("cannot read ") + argv[3]);
                }
            }
            std::istream& in = argc == 4 ? static_cast<std::istream&>(file) : std::cin;
            std::array<char, 65536> chunk{};
            while (in) {
                in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
                log.append(chunk.data(), static_cast<size_t>(in.gcount()));
                if (log.size() > cp::symbolize_limits::log) {
                    throw std::runtime_error(
                        "log over " + std::to_string(cp::symbolize_limits::log >> 20) + " MiB");
                }
            }
            std::string warning;
            std::cout << cp::symbolize_log(fs::path(argv[2]), log, warning);
            std::cout.flush();
            if (!warning.empty()) {
                std::cerr << crux::invoked_brand_cli() << ": warning: " << warning << '\n';
            }
            return 0;
        } catch (const std::exception& error) {
            std::cerr << crux::invoked_brand_cli() << ": error: " << error.what() << '\n';
            return 1;
        }
    }
    if (argc >= 2 && std::string_view(argv[1]) == "daemon") {
        try {
            const std::string sub = argc >= 3 ? std::string(argv[2]) : std::string();
            if (sub != "status" && sub != "stop" && sub != "start") {
                std::cerr << "usage: " << crux::invoked_brand_cli()
                          << " daemon start [--idle-timeout=N] [--max-rss-mib=M] | status "
                             "[--format json] | stop\n";
                return 1;
            }
            const auto compiler = find_compiler_binary();
            const bool sibling = verified_sibling(compiler);
            if (sub == "status") {
                bool json = false;
                for (int i = 3; i < argc; ++i) {
                    const std::string_view arg(argv[i]);
                    if ((arg == "--format" && i + 1 < argc &&
                         std::string_view(argv[i + 1]) == "json") ||
                        arg == "--json") {
                        json = true;
                    }
                }
                if (sibling) {
                    const auto workers = crux::daemon_query_all_status(CRUX_BUILD_ID, compiler);
                    if (json) {
                        std::cout << crux::format_daemon_status_json(
                            workers, CRUX_BUILD_ID,
                            crux::daemon_endpoint_address(CRUX_BUILD_ID, compiler));
                    } else {
                        std::cout << crux::format_daemon_status_human(workers);
                    }
                    return workers.empty() ? 1 : 0;
                }
                std::vector<std::string> cmd{compiler.string(), "--daemon-status"};
                for (int i = 3; i < argc; ++i) {
                    cmd.emplace_back(argv[i]);
                }
                const auto res = crux::capture_process(cmd);
                relay(std::cout, res.out);
                relay(std::cerr, res.err);
                return res.exit_code;
            }
            if (sub == "stop") {
                if (sibling) {
                    const uint32_t stopped = crux::daemon_request_stop_all(CRUX_BUILD_ID, compiler);
                    if (stopped == 0) {
                        std::cout << "Daemon not running\n";
                    } else if (stopped == 1) {
                        std::cout << "Daemon stopped\n";
                    } else {
                        std::cout << "Daemon stopped (" << stopped << " workers)\n";
                    }
                    return 0;
                }
                const auto res = crux::capture_process({compiler.string(), "--daemon-stop"});
                relay(std::cout, res.out);
                relay(std::cerr, res.err);
                return res.exit_code;
            }
            // `crux daemon start [--idle-timeout=N] [--max-rss-mib=M]`
            std::optional<uint64_t> idle_secs;
            std::optional<uint64_t> max_rss_mib;
            for (int i = 3; i < argc; ++i) {
                const std::string_view arg(argv[i]);
                if (arg.starts_with("--idle-timeout=")) {
                    idle_secs = crux::parse_count(std::string(arg.substr(15)));
                    if (!idle_secs) {
                        std::cerr << crux::invoked_brand_cli()
                                  << ": error: --idle-timeout takes a positive integer\n";
                        return 1;
                    }
                } else if (arg.starts_with("--max-rss-mib=")) {
                    max_rss_mib = crux::parse_count(std::string(arg.substr(14)));
                    if (!max_rss_mib) {
                        std::cerr << crux::invoked_brand_cli()
                                  << ": error: --max-rss-mib takes a positive integer\n";
                        return 1;
                    }
                } else {
                    std::cerr << crux::invoked_brand_cli()
                              << ": error: unknown daemon start option: " << arg << '\n';
                    return 1;
                }
            }
            if (sibling) {
                if (!crux::daemon_start_detached(compiler, CRUX_BUILD_ID, idle_secs, max_rss_mib,
                                                 0)) {
                    std::cerr << crux::invoked_brand_cli()
                              << ": error: compiler daemon did not become ready in time\n";
                    return 1;
                }
                const auto workers = crux::daemon_query_all_status(CRUX_BUILD_ID, compiler);
                std::cout << crux::format_daemon_status_human(workers);
                return 0;
            }
            // Unverified pair: use the selected compiler's own management CLI.
            auto check_running = [&]() {
                return crux::capture_process({compiler.string(), "--daemon-status"});
            };
            if (auto st = check_running(); st.exit_code == 0) {
                relay(std::cout, st.out);
                return 0;
            }
            if (!crux::daemon_spawn_server_process(compiler, idle_secs, max_rss_mib, 0)) {
                std::cerr << crux::invoked_brand_cli()
                          << ": error: failed to start compiler daemon\n";
                return 1;
            }
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
            while (std::chrono::steady_clock::now() < deadline) {
                if (auto st = check_running(); st.exit_code == 0) {
                    relay(std::cout, st.out);
                    return 0;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            std::cerr << crux::invoked_brand_cli()
                      << ": error: compiler daemon did not become ready in time\n";
            return 1;
        } catch (const std::exception& error) {
            std::cerr << crux::invoked_brand_cli() << ": error: " << error.what() << '\n';
            return 1;
        }
    }
    const crux::progress::Session progress_session; // every exit clears the progress line
    Report report;
    report.command = argc > 1 ? argv[1] : "help";
    for (int i = 2; i < argc; ++i) {
        if ((i + 1 < argc && std::string_view(argv[i]) == "--format" &&
             std::string_view(argv[i + 1]) == "json") ||
            std::string_view(argv[i]) == "--json") {
            report.json = true;
        }
    }
    const bool is_lint_command = report.command == "lint";
    const bool check_or_lint = report.command == "check" || is_lint_command;
    const bool is_upgrade_command = report.command == "upgrade" || report.command == "self-update";
    try {
        fs::path manifest = fs::current_path(), output, path, timings, doc_out;
        std::vector<std::string> positional, fuzz_arguments;
        bool release = false, library = false, open_site = false, passthrough = false;
        bool lint_check = is_lint_command, doc_check = false, check_conventions = false,
             check_tests = false, deny_warnings = false, dry_run = false, apply_flag = false,
             has_migrate = false, quiet = false, verbose = false;
        std::string migrate_target;
        std::set<std::string> fix_codes;
        fs::path diagnostics_json_path;
        std::string color_flag, diagnostic_style_flag;
        std::optional<crux::DiagnosticVersion> diagnostics;
        // R6a.9e slice 3 (D792): `crux bind-c --vendor` generates every [c-import.*] of the
        // root package and commits the outputs under vendor/c-import.
        bool vendor = false;
        // H5.3a slice 1: build profile + root package feature selection.
        std::string profile;
        std::vector<std::string> requested_features;
        bool no_default_features = false, all_features = false;
        // P2 b8 (history.md#toolchain "Incremental builds"): passed to cruxc; either skips the
        // driver's own input-manifest no-op (CRUX_NO_INCREMENTAL is inherited and read by both).
        bool no_incremental = false;
        bool explain_cache = false;
        // `crux test --fail-fast`: stop at the first failing unit-test run or tests/*.cx program
        // (default: run them all, then summarize every failure).
        bool fail_fast = false;
        // `agni test --separate-test-bins` / `AGNI_SEPARATE_TEST_BINS=1`: opt out of bundling
        // compatible `tests/*.agni` / `tests/*.cx` programs into a single linked executable.
        bool separate_test_bins_flag = false;
        std::optional<bool> daemon_flag;
        // CRUX_VERIFY_INCREMENTAL is the flag's alias: it must also skip the in-process no-op, or
        // the stale no-op hit it exists to catch is never compared.
        const auto verify_environment = crux::agni_env("VERIFY_INCREMENTAL").value_or("");
        bool verify_incremental = !verify_environment.empty() && verify_environment != "0";
        std::string target = host, error_limit, jobs, test_jobs_str, borrow_scale, debug, sanitize,
                    cache_dir, build_dir, copy_to;
        std::vector<std::string> test_excludes, test_include_tags, test_exclude_tags;
        std::string opt_level; // P2 a6 (D-P2.35): `--opt-level=0|1|2|3`; wins over the manifest
        std::string lto;       // R10.3: `--lto=off|thin`; wins over the manifest
        std::string backend;   // Phase 5A: `--backend=auto|fast|llvm`
        std::optional<bool>
            dev_shared_deps_flag; // Phase 8B: `--dev-shared-deps|--no-dev-shared-deps`
        std::string git_url, git_rev, git_tag, git_branch, git_version, git_subdir, git_package;
        bool has_git_url = false, has_git_rev = false, has_git_tag = false, has_git_branch = false,
             has_git_version = false, has_git_subdir = false, has_git_package = false;
        std::string registry_opt, login_token_val, yank_reason, owner_add_login, owner_remove_login;
        bool has_login_device = false, has_login_token = false, allow_dirty = false,
             yank_undo = false, owner_list = false;
        std::string upgrade_repo, upgrade_api_url;
        bool upgrade_check = false, upgrade_force = false, has_upgrade_repo = false,
             has_upgrade_api_url = false;
        // RF2.d.5 (F-040): forwarded to cruxc; the flags win over `[lib]` deny-panic-from /
        // panic-allowlist.
        std::vector<std::string> deny_panic_from;
        fs::path panic_allowlist;
        // `--progress=auto|always|never` (progress.hpp): this driver's own line (`crux test`)
        // and, through CRUX_PROGRESS, cruxc's stages.
        std::string progress_flag;
        std::string priority_flag;
        fs::path bench_save, bench_ab;
        std::optional<double> bench_max_ratio;
        bool bench_dev = false;
        for (int i = 2; i < argc; ++i) {
            const std::string arg = argv[i];
            if (passthrough) {
                fuzz_arguments.push_back(arg);
                continue;
            }
            if (arg == "--") {
                // Slice 5e: the rest goes to the libFuzzer binary (`crux fuzz` only).
                passthrough = true;
                continue;
            }
            auto value = [&]() -> std::string {
                if (i + 1 == argc) {
                    throw cp::Error("PKG0001", "missing value after " + arg);
                }
                return argv[++i];
            };
            if (arg == "--format") {
                const auto format = value();
                if (format != "json" && format != "human") {
                    throw cp::Error("PKG0001", "supported formats are human and json");
                }
                report.json = format == "json";
            } else if (arg == "--diagnostics-version") {
                const auto requested = crux::diagnostic_version(value());
                if (!requested || diagnostics) {
                    throw cp::Error("PKG0001",
                                    "specify --diagnostics-version once with 1.1 or 1.2");
                }
                diagnostics = requested;
            } else if (arg == "--json") {
                report.json = true;
            } else if (arg == "--dev") {
                bench_dev = true;
            } else if (arg == "--save") {
                bench_save = value();
            } else if (arg == "--ab") {
                bench_ab = value();
            } else if (arg == "--max-ratio") {
                const auto s_val = value();
                try {
                    size_t pos = 0;
                    const double r = std::stod(s_val, &pos);
                    if (pos != s_val.size() || !(r > 0.0)) {
                        throw cp::Error("PKG0001", "--max-ratio takes a positive number");
                    }
                    bench_max_ratio = r;
                } catch (const cp::Error&) {
                    throw;
                } catch (...) {
                    throw cp::Error("PKG0001", "--max-ratio takes a positive number");
                }
            } else if (arg == "--manifest-path") {
                manifest = value();
            } else if (arg == "--locked") {
                report.locked = true;
            } else if (arg == "--offline") {
                report.offline = true;
            } else if (arg == "--release") {
                release = true;
            } else if (arg == "--profile") {
                // H5.3a: dev, release or a root [profile.<name>] (resolved once the graph loads).
                profile = value();
                if (!crux::valid_build_name(profile)) {
                    throw cp::Error("PKG0001", "--profile takes a profile name");
                }
                if (profile == "release") {
                    release = true;
                }
            } else if (arg == "--features") {
                // H5.3a: comma-separated root package features (validated against [features]).
                std::string list = value();
                for (size_t at = 0; at <= list.size();) {
                    const auto comma = std::min(list.find(',', at), list.size());
                    requested_features.push_back(list.substr(at, comma - at));
                    if (!crux::valid_build_name(requested_features.back()) ||
                        requested_features.size() > crux::max_build_features) {
                        throw cp::Error("PKG0001", "--features takes comma-separated feature "
                                                   "names");
                    }
                    at = comma + 1;
                }
            } else if (arg == "--no-default-features") {
                no_default_features = true;
            } else if (arg == "--all-features") {
                all_features = true;
            } else if (arg == "--debug" || arg.starts_with("--debug=")) {
                // H1.3a: `--debug` = full; the flag wins over the manifest profile.
                debug = arg == "--debug" ? "full" : arg.substr(8);
                if (debug != "none" && debug != "lines" && debug != "full") {
                    throw cp::Error("PKG0001", "--debug takes none, lines or full");
                }
            } else if (arg.starts_with("--opt-level=")) {
                opt_level = arg.substr(12);
                if (opt_level != "0" && opt_level != "1" && opt_level != "2" && opt_level != "3") {
                    throw cp::Error("PKG0001", "--opt-level takes 0, 1, 2 or 3");
                }
            } else if (arg.starts_with("--lto=")) {
                lto = arg.substr(6);
                if (lto != "off" && lto != "full" && lto != "thin") {
                    throw cp::Error("PKG0001", "--lto takes off, full or thin");
                }
            } else if (arg.starts_with("--backend=")) {
                backend = arg.substr(10);
                if (backend != "auto" && backend != "fast" && backend != "llvm") {
                    throw cp::Error("PKG0001", "--backend takes auto, fast or llvm");
                }
            } else if (arg.starts_with("--sanitize=")) {
                // H1.5 slice 5c (D515): a cruxc set name or `none` (off); wins over the
                // manifest profile. Which sets build is cruxc's call (E0816); value never echoed.
                const auto set = crux::sanitizer_set(std::string_view(arg).substr(11));
                if (!set && arg.substr(11) != "none") {
                    throw cp::Error("PKG0001",
                                    "--sanitize takes " + crux::sanitizer_choices(true, false));
                }
                sanitize = set ? *set : std::string("none");
            } else if (arg == "--vendor" && report.command == "bind-c" && i == 2) {
                vendor = true;
            } else if (arg.starts_with("--deny-panic-from=")) {
                for (size_t at = 18; at <= arg.size();) {
                    const auto comma = std::min(arg.find(',', at), arg.size());
                    auto symbol = arg.substr(at, comma - at);
                    at = comma + 1;
                    if (!cp::valid_c_symbol(symbol) ||
                        deny_panic_from.size() >= cp::max_panic_entries) {
                        throw cp::Error("PKG0001", "--deny-panic-from takes at most " +
                                                       std::to_string(cp::max_panic_entries) +
                                                       " comma-separated `export C fn` symbols");
                    }
                    if (std::find(deny_panic_from.begin(), deny_panic_from.end(), symbol) ==
                        deny_panic_from.end()) {
                        deny_panic_from.push_back(std::move(symbol));
                    }
                }
            } else if (arg.starts_with("--panic-allowlist=")) {
                if (arg.size() == 18) {
                    throw cp::Error("PKG0001", "--panic-allowlist takes a file");
                }
                panic_allowlist = fs::absolute(arg.substr(18));
            } else if (arg == "--lib") {
                library = true;
            } else if (arg == "--target") {
                target = value();
            } else if (arg == "--error-limit") {
                error_limit = value();
                if (!crux::parse_count(error_limit)) {
                    throw cp::Error("PKG0001",
                                    "--error-limit takes a decimal count (0 = unlimited)");
                }
            } else if (arg == "--no-incremental") {
                no_incremental = true;
            } else if (arg == "--explain-cache") {
                explain_cache = true;
            } else if (arg == "--fail-fast") {
                fail_fast = true;
            } else if (arg == "--separate-test-bins") {
                separate_test_bins_flag = true;
            } else if (arg == "--daemon") {
                daemon_flag = true;
            } else if (arg == "--no-daemon") {
                daemon_flag = false;
            } else if (arg == "--dev-shared-deps") {
                dev_shared_deps_flag = true;
            } else if (arg == "--no-dev-shared-deps") {
                dev_shared_deps_flag = false;
            } else if (arg == "--verify-incremental") {
                verify_incremental = true;
            } else if (arg == "--borrow-work-scale") {
                borrow_scale = value();
                if (!crux::parse_count(borrow_scale)) {
                    throw cp::Error(
                        "PKG0001",
                        "--borrow-work-scale takes a decimal multiplier (0 = unlimited)");
                }
            } else if (arg == "-j") {
                jobs = value();
                const auto count = crux::parse_count(jobs);
                if (!count || *count == 0) {
                    throw cp::Error("PKG0001", "-j takes a positive decimal thread count");
                }
            } else if (arg == "--test-jobs" || arg.starts_with("--test-jobs=")) {
                test_jobs_str = arg == "--test-jobs" ? value() : arg.substr(12);
                const auto count = crux::parse_count(test_jobs_str);
                if (!count || *count == 0) {
                    throw cp::Error("PKG0001", "--test-jobs takes a positive decimal thread count");
                }
            } else if (arg == "--exclude" || arg.starts_with("--exclude=")) {
                const auto excluded = arg == "--exclude" ? value() : arg.substr(10);
                if (excluded.empty()) {
                    throw cp::Error("PKG0001", "--exclude takes a non-empty filter");
                }
                test_excludes.push_back(excluded);
            } else if (arg == "--tag" || arg.starts_with("--tag=") || arg == "--exclude-tag" ||
                       arg.starts_with("--exclude-tag=")) {
                const bool excluding = arg == "--exclude-tag" || arg.starts_with("--exclude-tag=");
                const auto eq = arg.find('=');
                const std::string raw = eq == std::string::npos ? value() : arg.substr(eq + 1);
                if (!excluding && report.command == "add") {
                    git_tag = raw;
                    has_git_tag = true;
                    continue;
                }
                if (raw.empty()) {
                    throw cp::Error("PKG0001", std::string(excluding ? "--exclude-tag" : "--tag") +
                                                   " takes comma-separated tag names");
                }
                auto& dest = excluding ? test_exclude_tags : test_include_tags;
                for (size_t at = 0; at <= raw.size();) {
                    const auto comma = std::min(raw.find(',', at), raw.size());
                    const auto tag = raw.substr(at, comma - at);
                    if (!valid_test_tag(tag)) {
                        throw cp::Error(
                            "PKG0001",
                            std::string(excluding ? "--exclude-tag" : "--tag") +
                                " takes comma-separated tags (1-64 ASCII a-z, A-Z, 0-9, _, ., -)");
                    }
                    dest.push_back(tag);
                    at = comma + 1;
                }
            } else if (arg == "-o") {
                output = value();
            } else if (arg == "--cache-dir") {
                cache_dir = value();
                if (cache_dir.empty()) {
                    throw cp::Error("PKG0001", "--cache-dir takes a directory");
                }
            } else if (arg == "--build-dir" || arg.starts_with("--build-dir=")) {
                build_dir = arg == "--build-dir" ? value() : arg.substr(12);
                if (build_dir.empty()) {
                    throw cp::Error("PKG0001", "--build-dir takes a directory");
                }
            } else if (arg == "--copy-to" || arg.starts_with("--copy-to=")) {
                copy_to = arg == "--copy-to" ? value() : arg.substr(10);
                if (copy_to.empty()) {
                    throw cp::Error("PKG0001", "--copy-to takes a directory");
                }
            } else if (arg == "--timings") {
                timings = value();
            } else if (arg == "--path") {
                path = value();
            } else if (arg == "--git" || arg.starts_with("--git=")) {
                git_url = arg == "--git" ? value() : arg.substr(6);
                has_git_url = true;
            } else if (arg == "--rev" || arg.starts_with("--rev=")) {
                git_rev = arg == "--rev" ? value() : arg.substr(6);
                has_git_rev = true;
            } else if (arg == "--branch" || arg.starts_with("--branch=")) {
                git_branch = arg == "--branch" ? value() : arg.substr(9);
                has_git_branch = true;
            } else if (arg == "--version" || arg.starts_with("--version=")) {
                git_version = arg == "--version" ? value() : arg.substr(10);
                has_git_version = true;
            } else if (arg == "--subdir" || arg.starts_with("--subdir=")) {
                git_subdir = arg == "--subdir" ? value() : arg.substr(9);
                has_git_subdir = true;
            } else if (arg == "--package" || arg.starts_with("--package=")) {
                git_package = arg == "--package" ? value() : arg.substr(10);
                has_git_package = true;
            } else if (arg == "--out") {
                doc_out = value();
            } else if (arg == "--open") {
                open_site = true;
            } else if (arg == "--lint") {
                lint_check = true;
            } else if (arg == "--deny-warnings") {
                deny_warnings = true;
            } else if (arg == "--doc-check") {
                doc_check = true;
            } else if (arg == "--check-conventions") {
                check_conventions = true;
            } else if (arg == "--test") {
                check_tests = true;
            } else if (arg == "--dry-run") {
                dry_run = true;
            } else if (arg == "--allow-dirty") {
                allow_dirty = true;
            } else if (arg == "--registry" || arg.starts_with("--registry=")) {
                registry_opt = arg == "--registry" ? value() : arg.substr(11);
                if (registry_opt.empty()) {
                    throw cp::Error("PKG0001", "--registry takes a registry URL or name");
                }
            } else if (arg == "--device") {
                has_login_device = true;
            } else if (arg == "--token" || arg.starts_with("--token=")) {
                has_login_token = true;
                if (arg.starts_with("--token=")) {
                    login_token_val = arg.substr(8);
                } else if (i + 1 < argc && !std::string_view(argv[i + 1]).starts_with('-')) {
                    login_token_val = argv[++i];
                }
            } else if (arg == "--undo") {
                yank_undo = true;
            } else if (arg == "--reason" || arg.starts_with("--reason=")) {
                yank_reason = arg == "--reason" ? value() : arg.substr(9);
            } else if (arg == "--add" || arg.starts_with("--add=")) {
                owner_add_login = arg == "--add" ? value() : arg.substr(6);
            } else if (arg == "--remove" || arg.starts_with("--remove=")) {
                owner_remove_login = arg == "--remove" ? value() : arg.substr(9);
            } else if (arg == "--list") {
                owner_list = true;
            } else if (arg == "--check") {
                upgrade_check = true;
            } else if (arg == "--force") {
                upgrade_force = true;
            } else if (arg == "--repo" || arg.starts_with("--repo=")) {
                upgrade_repo = arg == "--repo" ? value() : arg.substr(7);
                has_upgrade_repo = true;
            } else if (arg == "--api-url" || arg.starts_with("--api-url=")) {
                upgrade_api_url = arg == "--api-url" ? value() : arg.substr(10);
                has_upgrade_api_url = true;
            } else if (arg == "--apply" || arg == "--no-dry-run") {
                apply_flag = true;
            } else if (arg == "--migrate" || arg.starts_with("--migrate=")) {
                has_migrate = true;
                migrate_target = arg == "--migrate" ? value() : arg.substr(10);
            } else if (arg == "--code" || arg.starts_with("--code=")) {
                const std::string raw = arg == "--code" ? value() : arg.substr(7);
                if (raw.empty()) {
                    throw cp::Error("PKG0001", "--code takes one or more diagnostic codes");
                }
                size_t pos = 0;
                while (true) {
                    const size_t comma = raw.find(',', pos);
                    const std::string_view part =
                        comma == std::string::npos ? std::string_view(raw).substr(pos)
                                                   : std::string_view(raw).substr(pos, comma - pos);
                    if (part.empty()) {
                        throw cp::Error("PKG0001", "empty diagnostic code in --code");
                    }
                    const auto explained = crux::explain_diagnostic(part);
                    if (!explained) {
                        throw cp::Error("PKG0001", "unknown diagnostic code '" + std::string(part) +
                                                       "' in --code");
                    }
                    fix_codes.insert(std::string(explained->code));
                    if (comma == std::string::npos) {
                        break;
                    }
                    pos = comma + 1;
                }
            } else if (arg == "--diagnostics-json" || arg.starts_with("--diagnostics-json=")) {
                diagnostics_json_path = arg == "--diagnostics-json" ? value() : arg.substr(19);
            } else if (arg == "-q" || arg == "--quiet") {
                quiet = true;
            } else if (arg == "-v" || arg == "--verbose") {
                verbose = true;
            } else if (arg.starts_with("--color=")) {
                color_flag = arg.substr(8);
                if (!crux::valid_color_value(color_flag)) {
                    throw cp::Error("PKG0001", "--color takes auto, always or never");
                }
            } else if (arg.starts_with("--diagnostic-style=")) {
                diagnostic_style_flag = arg.substr(19);
                if (!crux::valid_diagnostic_style(diagnostic_style_flag)) {
                    throw cp::Error("PKG0001",
                                    "--diagnostic-style takes auto, short, plain or rich");
                }
            } else if (arg.starts_with("--progress=")) {
                progress_flag = arg.substr(11);
                if (!crux::progress::valid_value(progress_flag)) {
                    throw cp::Error("PKG0001", "--progress takes auto, always or never");
                }
            } else if (arg.starts_with("--priority=")) {
                priority_flag = arg.substr(11);
                if (!crux::valid_process_priority(priority_flag)) {
                    throw cp::Error("PKG0001", "--priority takes below-normal, normal or high");
                }
            } else if (arg.starts_with('-')) {
                throw cp::Error("PKG0001", "unknown option: " + arg);
            } else {
                positional.push_back(arg);
            }
        }
        if (diagnostics && (!report.json || (!check_or_lint && report.command != "build"))) {
            throw cp::Error("PKG0001",
                            "--diagnostics-version needs check or build with --format json");
        }
        if (report.command == "help" || report.command == "--help" || report.command == "-h") {
            help();
            return 0;
        }
        if (quiet && verbose) {
            throw cp::Error("PKG0001", "--quiet and --verbose cannot be combined");
        }
        const bool use_color = crux::resolve_color(color_flag, report.json);
        const auto* style_name = crux::diagnostic_style_name(
            crux::resolve_diagnostic_style(diagnostic_style_flag, color_flag, report.json));
        report.color = use_color;
        report.quiet = quiet;
        if (report.command != "bench" || !priority_flag.empty()) {
            crux::set_process_priority(crux::resolve_process_priority(priority_flag));
        }
        warn_if_legacy_cli(report.json, report.quiet);
        // The terminal line is drawn on the console device: while a child runs, this
        // process's stderr points at the capture file (capture_process).
        const auto progress_mode = (quiet && progress_flag.empty())
                                       ? crux::progress::Mode::off
                                       : crux::progress::resolve(progress_flag, report.json)
                                             .value_or(crux::progress::Mode::off);
        if (!crux::progress::start(progress_mode, progress_mode == crux::progress::Mode::tty)) {
            crux::progress::start(crux::progress::Mode::off);
        }
        // Compiler child inherits the decision (its stderr is captured, so it cannot see the
        // terminal).
        const std::vector<std::pair<std::string, std::string>> progress_environment{
            {"AGNI_PROGRESS", crux::progress::enabled() ? "always" : "never"},
            {"CRUX_PROGRESS", crux::progress::enabled() ? "always" : "never"},
            {"CRUX_INTERNAL_PROGRESS_CONSOLE",
             crux::progress::mode() == crux::progress::Mode::tty ? "1" : ""}};
        const std::vector<std::pair<std::string, std::string>> diag_environment{
            {"AGNI_COLOR", use_color ? "always" : "never"},
            {"CRUX_COLOR", use_color ? "always" : "never"},
            {"AGNI_DIAGNOSTIC_STYLE", style_name},
            {"CRUX_DIAGNOSTIC_STYLE", style_name},
            {"AGNI_NO_DEPRECATION_WARNINGS", "1"}};
        if (report.command == "--version") {
            if (crux::invoked_as_legacy_crux()) {
                std::cout << "crux " CRUX_COMPILER_VERSION "\n";
            } else {
                std::cout << "agni " CRUX_COMPILER_VERSION "\n";
            }
            return 0;
        }
        const auto* selected = crux::find_target(target);
        if (!selected) {
            throw cp::Error("PKG0901", "unknown target profile: " + target);
        }
        report.target = selected;
        if (report.command == "capabilities") {
            std::cout << '{';
            crux::inventory::common(std::cout);
            std::cout << ',';
            crux::inventory::project(std::cout);
            std::cout << ",\"component\":\"" << crux::invoked_brand_cli()
                      << "\",\"tool_version\":\"" CRUX_COMPILER_VERSION
                         "\",\"compiler_version\":\"" CRUX_COMPILER_VERSION
                         "\",\"language_version\":\"" CRUX_LANGUAGE_VERSION
                         "\",\"syntax_addendum_version\":\"" CRUX_SYNTAX_ADDENDUM_VERSION
                         "\",\"host\":\""
                      << host << "\",\"compiler\":\"" << crux::invoked_brand_compiler()
                      << "\",\"formatter\":{\"engine\":\"shared_frontend\","
                         "\"syntax\":\"implemented_parser_subset\",\"semantic_checking\":false},"
                         "\"diagnostics_versions\":[\"1.1\",\"1.2\"],\"target_model\":"
                      << crux::target_description_json(*selected)
                      // H1.5 slice 5c: `--sanitize=` sets the paired cruxc builds for this target.
                      << ",\"sanitizers\":"
                      << crux::sanitizers_json(*selected)
                      // H1.7: the --debug= levels crux forwards (dev default full, D298).
                      << ",\"debug_info\":[\"none\",\"lines\",\"full\"]"
                      << ",\"cross_target_checking\":true,\"cross_compilation\":\"native_builds_"
                         "unsupported\"}\n";
            return 0;
        }
        const bool fuzz = report.command == "fuzz";
        const bool bench_cmd = report.command == "bench";
        if (bench_cmd && !bench_dev && profile.empty()) {
            release = true;
        }
        if ((report.command == "build" || report.command == "run" || report.command == "test" ||
             bench_cmd || fuzz) &&
            !crux::native_target_available(*selected)) {
            throw cp::Error("PKG0901",
                            "target is unavailable in this native host toolchain: " + target);
        }
        const bool executable_command = report.command == "build" || report.command == "run";
        const bool build_dir_command = executable_command || report.command == "test" ||
                                       bench_cmd || fuzz || report.command == "clean";
        if ((library && report.command != "new") ||
            ((!path.empty() || has_git_url || has_git_rev || has_git_tag || has_git_branch ||
              has_git_subdir || has_git_package) &&
             report.command != "add") ||
            (has_git_version && report.command != "add" && !is_upgrade_command) ||
            ((upgrade_check || upgrade_force || has_upgrade_repo || has_upgrade_api_url) &&
             !is_upgrade_command) ||
            (!output.empty() && !executable_command) ||
            (!timings.empty() && !executable_command && report.command != "check") ||
            (!build_dir.empty() && !build_dir_command) ||
            (!copy_to.empty() && !executable_command) ||
            ((!deny_panic_from.empty() || !panic_allowlist.empty()) && !executable_command &&
             !check_or_lint) ||
            (!panic_allowlist.empty() && deny_panic_from.empty()) ||
            ((lint_check || doc_check || deny_warnings) && !check_or_lint) ||
            (check_tests && !check_or_lint && report.command != "fix") ||
            (check_tests && has_migrate) ||
            (!fix_codes.empty() && (report.command != "fix" || has_migrate)) ||
            (check_conventions && report.command != "doc" && !check_or_lint) ||
            (dry_run && report.command != "fix" && report.command != "migrate" &&
             report.command != "publish") ||
            (dry_run && apply_flag) ||
            (!registry_opt.empty() && report.command != "login" && report.command != "logout" &&
             report.command != "publish" && report.command != "yank" && report.command != "owner" &&
             report.command != "add") ||
            ((has_login_device || has_login_token) && report.command != "login") ||
            (allow_dirty && report.command != "publish") ||
            ((yank_undo || !yank_reason.empty()) && report.command != "yank") ||
            ((!owner_add_login.empty() || !owner_remove_login.empty() || owner_list) &&
             report.command != "owner") ||
            ((has_migrate || apply_flag || !diagnostics_json_path.empty()) &&
             report.command != "fix") ||
            (!diagnostics_json_path.empty() && !has_migrate) ||
            (report.command == "migrate" &&
             (report.locked || report.offline || (!target.empty() && target != host) ||
              !error_limit.empty() || !borrow_scale.empty() || !jobs.empty() || no_incremental ||
              verify_incremental || !cache_dir.empty() || release || !profile.empty() ||
              !requested_features.empty() || no_default_features || all_features)) ||
            (report.command == "clean" &&
             (report.locked || report.offline || (!target.empty() && target != host) ||
              !error_limit.empty() || !borrow_scale.empty() || !jobs.empty() || no_incremental ||
              verify_incremental || !cache_dir.empty())) ||
            (report.command == "fix" && (no_incremental || verify_incremental || !jobs.empty())) ||
            // RF2.d.6 (F-043): `crux check --release` / `--profile release` checks as the
            // release build does (cruxc check --release; the panic gate sees release lowering).
            ((release && !check_or_lint && report.command != "fix" && !executable_command &&
              report.command != "test" && !bench_cmd && !fuzz) ||
             ((!profile.empty() || !requested_features.empty() || no_default_features ||
               all_features) &&
              report.command == "clean") ||
             ((!debug.empty() || !sanitize.empty() || !opt_level.empty() || !lto.empty() ||
               !backend.empty() || dev_shared_deps_flag.has_value()) &&
              !executable_command && report.command != "test" && !bench_cmd && !fuzz)) ||
            ((bench_dev || !bench_save.empty() || !bench_ab.empty() || bench_max_ratio) &&
             !bench_cmd) ||
            (bench_max_ratio && bench_ab.empty()) || (passthrough && !fuzz) ||
            ((!doc_out.empty() || open_site) && report.command != "doc") ||
            (!cache_dir.empty() && !executable_command && !check_or_lint &&
             report.command != "fix" && report.command != "test" && !bench_cmd && !fuzz &&
             report.command != "doc") ||
            ((!test_jobs_str.empty() || !test_excludes.empty() || !test_include_tags.empty() ||
              !test_exclude_tags.empty() || fail_fast || separate_test_bins_flag) &&
             report.command != "test") ||
            (explain_cache && !executable_command && report.command != "test" && !bench_cmd &&
             !fuzz)) {
            throw cp::Error("PKG0001", "option does not apply to the requested command");
        }
        if (report.offline &&
            (report.command == "login" || report.command == "yank" || report.command == "owner" ||
             is_upgrade_command || (report.command == "publish" && !dry_run))) {
            throw cp::Error("PKG0001",
                            "--offline cannot be used with `" + report.command + "`" +
                                (report.command == "publish" ? " (without --dry-run)" : ""));
        }
        std::string effective_cache_dir = cache_dir;
        if (effective_cache_dir.empty()) {
            if (const auto env_cache = crux::agni_env("CACHE_DIR");
                env_cache && !env_cache->empty()) {
                effective_cache_dir = *env_cache;
            }
        }
        const bool custom_cache = !effective_cache_dir.empty();
        const fs::path custom_cache_root =
            custom_cache ? fs::absolute(effective_cache_dir).lexically_normal() : fs::path();
        // Slice 5e (D518): a fuzzer build has no `main` (libFuzzer owns it) and needs a target,
        // so fuzzer sets build only through `crux fuzz`; `crux fuzz` takes only fuzzer sets.
        const bool fuzzer_flag = sanitize.find("fuzzer") != std::string::npos;
        if (fuzzer_flag && !fuzz) {
            throw cp::Error("PKG0001", "fuzzer sanitizer sets build only through `" +
                                           std::string(crux::invoked_brand_cli()) +
                                           " fuzz MODULE::FN`");
        }
        if (fuzz && !sanitize.empty() && !fuzzer_flag) {
            throw cp::Error("PKG0001", std::string(crux::invoked_brand_cli()) +
                                           " fuzz takes --sanitize=fuzzer or address,fuzzer");
        }
        std::string fuzz_target, fuzz_directory;
        if (fuzz) {
            // `<module>::<fn>` of identifier characters (it names a directory under target/fuzz).
            // The directory name spells each `::` as `.` (`:` is not a Windows file name char).
            const auto& name = positional.size() == 1 ? positional[0] : std::string();
            for (size_t k = 0; k < name.size(); ++k) {
                const bool scope = name.compare(k, 2, "::") == 0;
                fuzz_directory += scope ? '.' : name[k];
                k += scope ? 1 : 0;
            }
            bool valid = fuzz_directory.find('.') != std::string::npos &&
                         fuzz_directory.front() != '.' && fuzz_directory.back() != '.' &&
                         fuzz_directory.find("..") == std::string::npos;
            for (char c : fuzz_directory) {
                valid =
                    valid && (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.');
            }
            if (!valid) {
                throw cp::Error("PKG0001", "fuzz requires one target MODULE::FN");
            }
            fuzz_target = name;
            positional.clear();
        }
        if (report.command == "new") {
            if (positional.size() != 1 || report.locked) {
                throw cp::Error("PKG0001", "new requires one destination and cannot use --locked");
            }
            cp::create(fs::absolute(positional[0]).lexically_normal(), library,
                       !crux::invoked_as_legacy_crux());
            report.emit(0);
            return 0;
        }
        if (report.command == "migrate") {
            if (!positional.empty()) {
                throw cp::Error("PKG0001", "migrate takes no positional arguments");
            }
            const auto root = cp::discover(manifest);
            const auto migrated = cp::migrate(root, dry_run);
            if (report.json) {
                auto steps = crux::lsp::Json::array();
                for (const auto& step : migrated.steps) {
                    steps.push(crux::lsp::Json::object()
                                   .set("kind", crux::lsp::Json::string(step.kind))
                                   .set("from", crux::lsp::Json::string(step.from))
                                   .set("to", crux::lsp::Json::string(step.to))
                                   .set("note", crux::lsp::Json::string(step.note)));
                }
                auto warnings = crux::lsp::Json::array();
                for (const auto& w : migrated.warnings) {
                    warnings.push(crux::lsp::Json::string(w));
                }
                std::cout << crux::lsp::Json::object()
                                 .set("status", crux::lsp::Json::string("success"))
                                 .set("command", crux::lsp::Json::string("migrate"))
                                 .set("dry_run", crux::lsp::Json::boolean(migrated.dry_run))
                                 .set("root", crux::lsp::Json::string(migrated.root.string()))
                                 .set("steps", std::move(steps))
                                 .set("warnings", std::move(warnings))
                                 .dump()
                          << '\n';
            } else {
                for (const auto& w : migrated.warnings) {
                    std::cerr << "warning: " << w << '\n';
                }
                if (!report.quiet) {
                    const auto p = crux::ansi_palette(report.color);
                    if (migrated.steps.empty()) {
                        std::cerr << "Already migrated to Agni (" << migrated.root.string()
                                  << "; .cx files unchanged)\n";
                    } else {
                        for (const auto& step : migrated.steps) {
                            std::cout << (dry_run ? "[dry-run] " : "") << step.note << " ("
                                      << step.from << ")\n";
                        }
                        std::cerr << (dry_run ? p.cyan_bold : p.green_bold)
                                  << (dry_run ? "Dry run:" : "Migrated") << p.reset << ' '
                                  << migrated.steps.size() << " item(s) under "
                                  << migrated.root.string()
                                  << " (.cx files unchanged; CRUX_* env vars remain supported as "
                                     "fallback)\n";
                    }
                }
            }
            return 0;
        }
        if (report.command == "login") {
            if (!positional.empty() || (has_login_device && has_login_token)) {
                throw cp::Error("PKG0001",
                                "login takes [--registry R] and at most one of --device | --token");
            }
            const fs::path proj_root = try_discover_project_root(manifest);
            const auto cfg = cp::resolve_registry_config(proj_root, registry_opt, report.offline,
                                                         !report.offline);
            std::string who;
            if (has_login_token) {
                std::string tok = login_token_val;
                if (tok.empty()) {
                    std::getline(std::cin, tok);
                }
                while (!tok.empty() && (tok.back() == '\r' || tok.back() == '\n' ||
                                        tok.back() == ' ' || tok.back() == '\t')) {
                    tok.pop_back();
                }
                if (tok.empty()) {
                    throw cp::Error("PKG0001", "no token provided on --token or stdin");
                }
                who = cp::registry_whoami(cfg, tok);
                cp::save_registry_token(cfg, tok);
            } else if (has_login_device) {
                who = cp::registry_login_device(cfg);
            } else {
                who = cp::registry_login_browser(cfg);
            }
            if (!report.json && !report.quiet) {
                std::cout << "Logged in to " << cfg.canonical_url << " as " << who << "\n";
            }
            report.emit(0);
            return 0;
        }
        if (report.command == "logout") {
            if (!positional.empty()) {
                throw cp::Error("PKG0001", "logout takes [--registry R] with no positional args");
            }
            const fs::path proj_root = try_discover_project_root(manifest);
            const auto cfg = cp::resolve_registry_config(proj_root, registry_opt, true, false);
            const bool removed = cp::remove_registry_token(cfg);
            if (!report.json && !report.quiet) {
                std::cout << (removed ? "Removed credentials for " : "Not logged in to ")
                          << cfg.canonical_url << "\n";
            }
            report.emit(0);
            return 0;
        }
        if (report.command == "publish") {
            if (!positional.empty()) {
                throw cp::Error("PKG0001", "publish takes no positional arguments (use [--dry-run] "
                                           "[--allow-dirty] [--registry R])");
            }
            const auto root = cp::discover(manifest);
            auto summary = cp::registry_publish(root, registry_opt, dry_run, allow_dirty);
            if (!report.json && !report.quiet) {
                if (summary.dry_run) {
                    std::cout << "Dry-run publish " << summary.name << " " << summary.version
                              << " (" << summary.files.size() << " files, "
                              << summary.uncompressed_bytes << " bytes raw, "
                              << summary.compressed_bytes << " bytes .tar.gz)\n"
                              << "archive_sha256: " << summary.archive_sha256 << "\n"
                              << "tree_checksum:  " << summary.tree_blake3 << "\n";
                    for (const auto& f : summary.files) {
                        std::cout << "  " << f << "\n";
                    }
                } else {
                    std::cout << "Published " << summary.name << " " << summary.version << " to "
                              << summary.registry << " (" << summary.archive_sha256 << ")\n";
                }
            }
            report.publish_summary = std::move(summary);
            report.emit(0);
            return 0;
        }
        if (report.command == "yank") {
            if (positional.size() != 1) {
                throw cp::Error("PKG0001", "yank requires <PKG>@<VER> [--undo] [--reason R]");
            }
            const auto at = positional[0].find('@');
            if (at == std::string::npos || at == 0 || at + 1 >= positional[0].size()) {
                throw cp::Error("PKG0001", "yank target must be <PKG>@<VER>");
            }
            const std::string pkg_name = positional[0].substr(0, at);
            const std::string ver = positional[0].substr(at + 1);
            const fs::path proj_root = try_discover_project_root(manifest);
            const auto cfg = cp::resolve_registry_config(proj_root, registry_opt, report.offline,
                                                         !report.offline);
            cp::registry_yank(cfg, pkg_name, ver, yank_undo, yank_reason);
            if (!report.json && !report.quiet) {
                std::cout << (yank_undo ? "Unyanked " : "Yanked ") << pkg_name << "@" << ver
                          << " on " << cfg.canonical_url << "\n";
            }
            report.emit(0);
            return 0;
        }
        if (report.command == "owner") {
            std::string op;
            std::string pkg_name;
            std::string target_login;
            if (!owner_add_login.empty() || !owner_remove_login.empty() || owner_list) {
                if (positional.size() != 1 ||
                    (!owner_add_login.empty() && !owner_remove_login.empty()) ||
                    (owner_list && (!owner_add_login.empty() || !owner_remove_login.empty()))) {
                    throw cp::Error("PKG0001",
                                    "owner requires (--add LOGIN | --remove LOGIN | --list) PKG");
                }
                pkg_name = positional[0];
                if (!owner_add_login.empty()) {
                    op = "add";
                    target_login = owner_add_login;
                } else if (!owner_remove_login.empty()) {
                    op = "remove";
                    target_login = owner_remove_login;
                } else {
                    op = "list";
                }
            } else if (!positional.empty() &&
                       (positional[0] == "add" || positional[0] == "remove" ||
                        positional[0] == "list")) {
                op = positional[0];
                if (op == "list") {
                    if (positional.size() != 2) {
                        throw cp::Error("PKG0001", "owner list requires PKG");
                    }
                    pkg_name = positional[1];
                } else {
                    if (positional.size() != 3) {
                        throw cp::Error("PKG0001", "owner " + op + " requires PKG GITHUB_LOGIN");
                    }
                    pkg_name = positional[1];
                    target_login = positional[2];
                }
            } else {
                throw cp::Error(
                    "PKG0001",
                    "owner requires (add|remove|list) PKG [LOGIN] or (--add|--remove|--list) PKG");
            }
            const fs::path proj_root = try_discover_project_root(manifest);
            const auto cfg = cp::resolve_registry_config(proj_root, registry_opt, report.offline,
                                                         !report.offline);
            if (op == "list") {
                report.owners_list = cp::registry_owners(cfg, pkg_name);
                report.owners_listed = true;
                if (!report.json && !report.quiet) {
                    for (const auto& [login, added_at] : report.owners_list) {
                        std::cout << login << (added_at.empty() ? "" : " (" + added_at + ")")
                                  << "\n";
                    }
                }
            } else {
                cp::registry_owner_mutate(cfg, pkg_name, target_login, op == "add");
                if (!report.json && !report.quiet) {
                    std::cout << (op == "add" ? "Added owner " : "Removed owner ") << target_login
                              << " on " << pkg_name << "\n";
                }
            }
            report.emit(0);
            return 0;
        }
        if (is_upgrade_command) {
            if (!positional.empty()) {
                throw cp::Error("PKG0001", report.command + " takes no positional arguments");
            }
            if (has_git_version && git_version.empty()) {
                throw cp::Error("PKG0001",
                                "--version takes a version string (e.g. 0.5.0 or v0.5.0)");
            }
            if (has_upgrade_repo && upgrade_repo.empty()) {
                throw cp::Error("PKG0001", "--repo takes owner/repo");
            }
            if (has_upgrade_api_url && upgrade_api_url.empty()) {
                throw cp::Error("PKG0001", "--api-url takes a URL");
            }
            cp::UpgradeOptions opts;
            opts.check_only = upgrade_check;
            opts.force = upgrade_force;
            opts.quiet = report.quiet;
            opts.verbose = verbose;
            opts.json = report.json;
            opts.version = git_version;
            opts.repo = upgrade_repo;
            opts.api_url = upgrade_api_url;
            auto res = cp::run_upgrade(opts);
            if (!report.json && !report.quiet) {
                if (res.check_only) {
                    if (res.update_available) {
                        std::cout << "Update available: " << res.current_version << " -> "
                                  << res.target_version << " (" << res.asset_name << ")\n";
                    } else if (!opts.version.empty() && res.target_version != res.current_version) {
                        std::cout << "Release " << res.target_version
                                  << " is available (current: " << res.current_version
                                  << ", asset: " << res.asset_name << ")\n";
                    } else {
                        std::cout << crux::invoked_brand_cli() << " " << res.current_version
                                  << " is already up to date (latest: " << res.target_version
                                  << ")\n";
                    }
                } else if (!res.upgraded) {
                    std::cout << crux::invoked_brand_cli() << " " << res.current_version
                              << " is already up to date (use --force to reinstall)\n";
                } else {
                    std::cout << "Upgraded " << crux::invoked_brand_cli() << " from "
                              << res.current_version << " to " << res.target_version << " in "
                              << res.install_root << "\n";
                }
            }
            report.upgrade_result = std::move(res);
            report.emit(0);
            return 0;
        }
        if (report.command == "add") {
            const bool empty_git_arg =
                (has_git_url && git_url.empty()) || (has_git_rev && git_rev.empty()) ||
                (has_git_tag && git_tag.empty()) || (has_git_branch && git_branch.empty()) ||
                (has_git_version && git_version.empty()) ||
                (has_git_subdir && git_subdir.empty()) || (has_git_package && git_package.empty());
            const bool has_git_flags = has_git_rev || has_git_tag || has_git_branch ||
                                       has_git_version || has_git_subdir || has_git_package;
            if (empty_git_arg || (!path.empty() && has_git_url) ||
                (has_git_flags && !has_git_url) ||
                ((!path.empty() || has_git_url) &&
                 (!registry_opt.empty() || positional.size() != 1))) {
                throw cp::Error(
                    "PKG0001",
                    "add requires <PKG>[@<VER>] [--registry R], or ALIAS --path DIRECTORY | "
                    "--git URL [--rev H | --tag T | --branch B | --version V] [--subdir D | "
                    "--package P]");
            }
            fs::path logical_root;
            const auto root = cp::discover(manifest, &logical_root);
            if (path.empty() && !has_git_url) {
                if (positional.empty() || positional.size() > 2) {
                    throw cp::Error("PKG0001", "add registry package takes PKG[@VER] [VER]");
                }
                std::string pkg_spec = positional[0];
                std::string req_ver = positional.size() == 2 ? positional[1] : std::string{};
                if (const auto at = pkg_spec.find('@'); at != std::string::npos) {
                    if (!req_ver.empty() || at == 0 || at + 1 >= pkg_spec.size()) {
                        throw cp::Error("PKG0001", "add takes PKG@VER, not both @VER and VER");
                    }
                    req_ver = pkg_spec.substr(at + 1);
                    pkg_spec = pkg_spec.substr(0, at);
                }
                const std::string alias = cp::canonical_package_name(pkg_spec);
                cp::add_dependency(
                    root, alias,
                    {fs::path(), "", "", "", "", req_ver, "", pkg_spec, registry_opt, true},
                    report.locked, report.offline, logical_root);
            } else {
                cp::add_dependency(root, positional[0],
                                   {path, git_url, git_rev, git_tag, git_branch, git_version,
                                    git_subdir, git_package, "", false},
                                   report.locked, report.offline, logical_root);
            }
            report.graph = cp::resolve(root, report.locked, true, report.offline, logical_root);
            report.emit(0);
            return 0;
        }
        if (report.command == "update") {
            // D-B19: a lock rewrite by definition, so --locked contradicts it.
            if (positional.size() > 1 || report.locked) {
                throw cp::Error("PKG0001", "update takes at most one dependency alias and cannot "
                                           "use --locked");
            }
            fs::path logical_root;
            const auto root = cp::discover(manifest, &logical_root);
            report.graph = cp::update(root, positional.empty() ? std::string() : positional[0],
                                      report.offline, logical_root);
            if (!report.quiet && report.json) {
                for (const auto& w : report.graph->warnings) {
                    std::cerr << "warning: " << w << '\n';
                }
            }
            report.emit(0);
            return 0;
        }
        if (report.command == "clean") {
            if (!positional.empty()) {
                throw cp::Error("PKG0001", "clean takes no positional arguments");
            }
            return run_clean_command(manifest, build_dir, report);
        }
        static const std::set<std::string> graph_commands = {"fetch", "check", "lint", "fix",
                                                             "build", "run",   "test", "bench",
                                                             "plan",  "doc",   "fuzz"};
        if (report.command == "bind-c" && !vendor) {
            throw cp::Error("PKG0001",
                            std::string(crux::invoked_brand_cli()) + " bind-c project mode is " +
                                std::string(crux::invoked_brand_cli()) + " bind-c --vendor");
        }
        // L3 (D639): `agni test [FILTER]` runs the tests whose name contains FILTER.
        std::string test_filter;
        if ((report.command == "test" || report.command == "bench") && positional.size() == 1) {
            test_filter = positional[0];
            positional.clear();
        }
        if ((!graph_commands.contains(report.command) && !vendor) || !positional.empty()) {
            throw cp::Error("PKG0901", "command is not implemented; consult " +
                                           std::string(crux::invoked_brand_cli()) +
                                           " capabilities");
        }
        fs::path logical_root;
        const auto root = cp::discover(manifest, &logical_root);
        const bool prepare = report.command == "fetch" || report.command == "build" ||
                             report.command == "run" || report.command == "test" || bench_cmd ||
                             fuzz || vendor;
        // D-B20: a workspace root without [package] only fetches (the lock of every member);
        // refused before resolve, which would write crux.lock first.
        if (report.command != "fetch" && cp::virtual_workspace_root(root)) {
            throw cp::Error(
                "PKG0001",
                report.command +
                    " needs a package; run it in a workspace member "
                    "(--manifest-path MEMBER/" +
                    std::string(crux::invoked_as_legacy_crux() ? "crux.toml" : "agni.toml") + ")");
        }
        auto start = std::chrono::steady_clock::now();
        report.graph = cp::resolve(root, report.locked, prepare, report.offline, logical_root);
        // H5.3a: the root package's profile chain (custom profiles inherit dev / release,
        // D-H5.7) and every package's feature set (slice 2: dependents' requests + the CLI's
        // root choice, closed over [features] entries); both reach cruxc in plan v2.
        std::vector<std::string> profile_chain;
        cp::FeatureSets feature_sets;
        {
            const auto& own = report.graph->packages.at(report.graph->entry);
            if (!profile.empty() && profile != "dev" && profile != "release") {
                const auto found = own.profile_inherits.find(profile);
                if (found == own.profile_inherits.end()) {
                    throw cp::Error("PKG0001", "--profile names no profile of the root package");
                }
                release = found->second == "release";
                profile_chain = {profile, found->second};
            }
            feature_sets = cp::resolve_features(
                *report.graph, {requested_features, !no_default_features, all_features});
        }
        report.phases.push_back(
            {report.graph->reused_lock ? "locked_graph_validation" : "local_resolution",
             elapsed(start), report.graph->reused_lock});
        if (report.command == "fetch") {
            const auto cs_fetch = cp::prepare_c_sources(
                *report.graph, feature_sets, *selected,
                profile_chain.empty() ? (release ? "release" : "dev") : profile_chain.front(),
                release ? 2 : 0, release ? "none" : "full",
                report.offline ? cp::GitFetch::offline : cp::GitFetch::allowed, false);
            cp::record_c_source_lock(root, cs_fetch.lock_rows, report.locked);
            report.emit(0);
            return 0;
        }
        for (const auto& [id, package] : report.graph->packages) {
            if (id != report.graph->entry &&
                (!package.build_dir.empty() || !package.copy_to.empty())) {
                throw cp::Error("PKG0001", "[build] is root package only; dependency " +
                                               package.name + " sets it");
            }
        }
        const auto& entry_build_pkg = report.graph->packages.at(report.graph->entry);
        const fs::path effective_build_root =
            resolve_build_root(root, build_dir,
                               entry_build_pkg.build_dir_path.empty()
                                   ? std::nullopt
                                   : std::optional<fs::path>(entry_build_pkg.build_dir_path));
        const fs::path effective_copy_to = !copy_to.empty()
                                               ? fs::absolute(copy_to).lexically_normal()
                                               : entry_build_pkg.copy_to_path;
        if (report.command == "plan") {
            report.emit(0);
            return 0;
        }
        // VG G3a (PK.2): prepare active [c-source.*] entries across the package graph.
        const auto& cs_entry_pkg = report.graph->packages.at(report.graph->entry);
        const int cs_manifest_opt =
            release ? cs_entry_pkg.opt_level_release : cs_entry_pkg.opt_level_dev;
        const int cs_opt = !opt_level.empty()     ? (opt_level[0] - '0')
                           : cs_manifest_opt >= 0 ? cs_manifest_opt
                                                  : (release ? 2 : 0);
        const auto& cs_manifest_dbg = release ? cs_entry_pkg.debug_release : cs_entry_pkg.debug_dev;
        const std::string cs_dbg = !debug.empty()             ? debug
                                   : !cs_manifest_dbg.empty() ? cs_manifest_dbg
                                   : release                  ? "none"
                                                              : "full";
        const auto cs_build = cp::prepare_c_sources(
            *report.graph, feature_sets, *selected,
            profile_chain.empty() ? (release ? "release" : "dev") : profile_chain.front(), cs_opt,
            cs_dbg,
            !prepare         ? cp::GitFetch::unprepared
            : report.offline ? cp::GitFetch::offline
                             : cp::GitFetch::allowed,
            prepare, custom_cache ? &custom_cache_root : nullptr);
        if (prepare || !cs_build.lock_rows.empty()) {
            cp::record_c_source_lock(root, cs_build.lock_rows, report.locked);
        }
        // G0.3 Phase 2A: prepare `[c-interop]` headers + source-scanned `import c` / `@import_c`
        // across check (unless --locked), build, run, test, bench, fuzz, and vendor.
        std::vector<fs::path> interop_test_files;
        if (report.command == "test" || (check_or_lint && (check_tests || lint_check)) ||
            (report.command == "fix" && check_tests)) {
            const fs::path tests_dir = root / "tests";
            if (fs::is_directory(tests_dir)) {
                for (const auto& entry_it : fs::directory_iterator(tests_dir)) {
                    if (entry_it.is_regular_file() && (entry_it.path().extension() == ".agni" ||
                                                       entry_it.path().extension() == ".cx")) {
                        interop_test_files.push_back(entry_it.path());
                    }
                }
                std::sort(interop_test_files.begin(), interop_test_files.end());
            }
        }
        const auto exe_dir = crux::executable_path().parent_path();
        const bool allow_interop_generate = prepare || (check_or_lint && !report.locked);
        const std::vector<std::string> eff_profile_chain =
            profile_chain.empty() ? std::vector<std::string>{release ? "release" : "dev"}
                                  : profile_chain;
        const auto interop_build =
            prepare_c_interops(*report.graph, *selected, feature_sets, eff_profile_chain, root,
                               exe_dir, interop_test_files, allow_interop_generate, report.locked,
                               vendor, report.command == "test");
        std::vector<cp::CImport> combined_synthetic_imports = cs_build.synthetic_c_imports;
        combined_synthetic_imports.insert(combined_synthetic_imports.end(),
                                          interop_build.entry_c_imports.begin(),
                                          interop_build.entry_c_imports.end());
        // R6a.9e: build / run / test / fuzz run bind-c for each `[c-import.*]` (its manifest
        // cache makes an unchanged header a no-op that never loads libclang); check / doc only
        // read the cache.
        if (prepare) {
            generate_c_imports(report.graph->packages.at(report.graph->entry), *selected,
                               report.locked, vendor, cs_build.synthetic_c_imports,
                               interop_build.lock_names);
        } else if (report.locked) {
            check_c_import_lock(report.graph->packages.at(report.graph->entry), *selected,
                                interop_build.lock_names);
        }
        if ((prepare || report.locked) && !interop_build.lock_rows.empty()) {
            const auto& root_for_lock = report.graph->packages.at(report.graph->entry);
            auto all_lock_rows = cp::read_c_import_lock(root);
            std::vector<cp::CImportLock> target_rows;
            for (const auto& r : all_lock_rows) {
                if (r.target == selected->name && root_for_lock.c_imports.contains(r.name)) {
                    target_rows.push_back(r);
                }
            }
            for (const auto& r : interop_build.lock_rows) {
                target_rows.push_back(r);
            }
            cp::record_c_import_lock(root, root_for_lock, selected->name, target_rows,
                                     report.locked, interop_build.lock_names);
        }
        if (vendor) {
            report.emit(0);
            return 0;
        }
        cp::attach_c_imports(*report.graph, combined_synthetic_imports,
                             interop_build.per_pkg_c_imports);
        const auto compiler = find_compiler_binary();
        // RF1.h (F-002, D-B6): a library package (entry `lib.agni`, the `agni new --lib` layout)
        // has no `main`, so `build` checks it (no executable) instead of failing E0107.
        // RF2.a2 (history.md#library-output): a `[lib]` table makes `build` link that library
        // instead.
        const auto& root_package = report.graph->packages.at(report.graph->entry);
        const std::string& lib_kind = root_package.lib_kind;
        if (!lib_kind.empty() && (report.command == "run" || report.command == "fuzz")) {
            throw cp::Error("PKG0001", "a [lib] package builds a library: " +
                                           std::string(crux::invoked_brand_cli()) + " " +
                                           report.command + " has nothing to run");
        }
        const bool library_build =
            report.command == "build" && lib_kind.empty() && root_package.entry.stem() == "lib";
        if (library_build && (!output.empty() || !timings.empty() || !copy_to.empty())) {
            throw cp::Error("PKG0001", "a library package builds no executable (build checks it): "
                                       "-o / --timings / --copy-to do not apply");
        }
        // CI.2 (project-link-inputs.md): every package's `[target.<selected>] libraries`, split
        // into system names and project library files found in its own confined
        // `library-dirs`; resolved once, before any cruxc starts (PKG0001 spawns none), and
        // the files' digests recorded in / checked against the lock. Commands that link only:
        // check / fetch / a library package's check never read link inputs.
        cp::LinkInputs project_links;
        if (prepare && report.command != "fetch" && !library_build) {
            const auto links_state_dir = cp::state_dir_name(root);
            if (!custom_cache) {
                crux::require_no_links(root, fs::path(links_state_dir) / "compiler",
                                       "cache directory");
            }
            project_links = cp::resolve_link_inputs(
                *report.graph, *selected,
                custom_cache ? custom_cache_root : (root / links_state_dir / "compiler"));
            cp::record_link_library_lock(root, *report.graph, selected->name, project_links.files,
                                         report.locked);
            for (const auto& linked : project_links.files) {
                if (linked.dynamic_crt) {
                    // D-CI2-5: lld-link takes both CRTs without an error; say so, once.
                    std::cerr << "warning: [target." << selected->name << "] libraries "
                              << linked.name
                              << " was built for the dynamic C runtime (/MD, msvcrt) but "
                                 "programs link the static one (/MT, libcmt); the executable "
                                 "would carry both. Rebuild it /MT (Rust: -C "
                                 "target-feature=+crt-static)\n";
                }
            }
        }
        // L3 (D639): set while compile() builds or checks the `--test` or `--bench` binary.
        bool unit_tests = check_tests;
        bool bench_build = false;
        const auto root_state_dir = cp::state_dir_name(root);
        struct CompileResult {
            std::optional<crux::ProcessOutput> compiler;
            std::optional<crux::ProcessOutput> program;
            std::vector<Phase> phases;
            std::vector<std::string> copied_artifacts;
            int exit_code = 0;
        };
        std::mutex verbose_mu;
        const std::vector<std::pair<std::string, std::string>> suppressed_progress_environment{
            {"AGNI_PROGRESS", "never"},
            {"CRUX_PROGRESS", "never"},
            {"CRUX_INTERNAL_PROGRESS_CONSOLE", ""}};
        auto compile_into = [&](const cp::Graph& graph, fs::path destination,
                                const cp::FeatureSets& active_features, bool is_unit_tests,
                                bool is_bench_build, bool suppress_tty_progress, CompileResult& out,
                                uint32_t daemon_pool_slot = 0, bool skip_run = false) {
            out = CompileResult{};
            const bool checking = check_or_lint || library_build;
            const auto& entry = graph.packages.at(graph.entry);
            if (!custom_cache) {
                crux::require_no_links(root, fs::path(root_state_dir) / "compiler",
                                       "cache directory");
            }
            const auto plan_text = cp::source_plan(graph, active_features, profile_chain);
            const auto cache_root =
                custom_cache ? custom_cache_root : (root / root_state_dir / "compiler");
            auto guard_metadata = [&](const fs::path& written, const char* what) {
                for (const auto& [id, package] : graph.packages) {
                    (void)id;
                    if (crux::same_path(written, package.root / "agni.toml") ||
                        crux::same_path(written, package.root / "agni.lock") ||
                        crux::same_path(written, package.root / "crux.toml") ||
                        crux::same_path(written, package.root / "crux.lock")) {
                        throw cp::Error("PKG0003",
                                        std::string(what) +
                                            " must not overwrite package metadata or a linked "
                                            "alias of it");
                    }
                }
            };
            fs::path report_path;
            // Parallel `tests/*.cx` runs share `compile_into`; never pass a shared timings path
            // across `crux test` workers.
            if (!timings.empty() && report.command != "test") {
                report_path = fs::absolute(timings);
                guard_metadata(report_path, "timings report");
            }
            // RF2.a2: the root's `[lib]` kind on `crux build` (never the test/bench runners).
            const std::string library_kind =
                report.command == "build" && !is_unit_tests && !is_bench_build ? entry.lib_kind
                                                                               : std::string();
            if (library_kind == "reloadable" && release) {
                throw cp::Error("PKG0001",
                                "[lib] kind = \"reloadable\" is dev-only and cannot be built "
                                "with --release");
            }
            const bool windows_target = std::string_view(selected->os) == "windows";
            // RF2.b1: `[lib] header` (inside the package, project.cpp) -> `--emit-header`.
            std::string header;
            if (!library_kind.empty() && !entry.lib_header.empty()) {
                header = fs::absolute(entry.lib_header).lexically_normal().string();
                guard_metadata(header, "C header");
            }
            if (!checking) {
                if (destination.empty() && !library_kind.empty()) {
                    const auto& stem = entry.lib_name.empty() ? entry.name : entry.lib_name;
                    const bool shared = library_kind == "shared" || library_kind == "reloadable";
                    destination =
                        effective_build_root /
                        (profile_chain.empty() ? (release ? "release" : "dev")
                                               : profile_chain.front()) /
                        ((windows_target ? "" : "lib") + stem +
                         (windows_target ? (shared ? ".dll" : ".lib") : (shared ? ".so" : ".a")));
                } else if (destination.empty() && fuzz) {
                    destination = effective_build_root / (release ? "fuzz-release" : "fuzz-dev") /
                                  (fuzz_directory + executable_suffix);
                } else if (destination.empty()) {
                    // H5.3a slice 2: a custom profile builds into its own directory.
                    destination = effective_build_root /
                                  (profile_chain.empty() ? (release ? "release" : "dev")
                                                         : profile_chain.front()) /
                                  (entry.name + executable_suffix);
                }
                destination = fs::absolute(destination).lexically_normal();
                // Default (and test) products under state dir: refuse a planted link there before
                // compiler creates, locks or replaces anything through it.
                const auto inside = destination.lexically_relative(root);
                if (!inside.empty() && (*inside.begin() == ".agni" || *inside.begin() == ".crux")) {
                    crux::require_no_links(root, inside.parent_path(), "build output directory");
                }
                guard_metadata(destination, "output");
                if (!destination.parent_path().empty()) {
                    fs::create_directories(destination.parent_path());
                }
            }
            // H1.3a: the flag wins, else the root package's profile, else the profile default:
            // dev = full, release = none (D79, flipped at H1.4 once the budgets held: D298).
            const auto& profiles = report.graph->packages.at(report.graph->entry);
            const auto& manifest_debug = release ? profiles.debug_release : profiles.debug_dev;
            const std::string debug_level = !debug.empty()             ? debug
                                            : !manifest_debug.empty()  ? manifest_debug
                                            : release                  ? "none"
                                            : report.command == "test" ? "lines"
                                                                       : "full";
            // P2 a6 (D-P2.35): the same order for the optimization level: flag, else the
            // profile's opt-level, else dev 0 / release 2. The default forwards nothing (the
            // cruxc command line stays as before a6); `check` never forwards it.
            const int manifest_opt = release ? profiles.opt_level_release : profiles.opt_level_dev;
            const int default_opt = release ? 2 : 0;
            const int opt = !opt_level.empty()  ? opt_level[0] - '0'
                            : manifest_opt >= 0 ? manifest_opt
                                                : default_opt;
            const auto& manifest_lto = release ? profiles.lto_release : profiles.lto_dev;
            const std::string lto_mode = !lto.empty()            ? lto
                                         : !manifest_lto.empty() ? manifest_lto
                                                                 : "off";
            if (!checking && lto_mode == "thin" && !report.json && !quiet) {
                const std::lock_guard<std::mutex> lock(verbose_mu);
                const crux::progress::Hold quiet_progress;
                std::cerr << "warning: lto \"thin\" runs full LTO (alias for \"full\" until true "
                             "ThinLTO ships)\n";
            }
            const std::string effective_lto =
                ((lto_mode == "full" || lto_mode == "thin") && opt >= 1) ? "full" : std::string();
            // H1.5 slice 5c: the same order for the sanitizer set; default off. `check` never
            // forwards it (cruxc check: E0005), like a manifest debug level (D505).
            const auto& manifest_sanitize =
                release ? profiles.sanitize_release : profiles.sanitize_dev;
            std::string sanitize_set = !sanitize.empty() ? sanitize : manifest_sanitize;
            if (sanitize_set == "none" || checking) {
                sanitize_set.clear();
            }
            // Slice 5e (D518): `crux fuzz` = flag, else a fuzzer profile set, else
            // address,fuzzer; a profile fuzzer set never reaches build / run / test.
            const bool fuzzer_set = sanitize_set.find("fuzzer") != std::string::npos;
            if (fuzz && !fuzzer_set) {
                sanitize_set = "address,fuzzer";
            } else if (!fuzz && fuzzer_set) {
                throw cp::Error("PKG0001", "fuzzer sanitizer sets build only through `" +
                                               std::string(crux::invoked_brand_cli()) +
                                               " fuzz MODULE::FN`");
            }
            // The key cruxc derives for a fuzzer build (D516), for the in-process no-op check.
            std::string sanitize_key =
                fuzz ? sanitize_set + " target=" + fuzz_target : sanitize_set;
            std::vector<std::string> test_modules;
            if (is_unit_tests || is_bench_build) {
                const std::string tag = is_bench_build ? "bench" : "test";
                sanitize_key += sanitize_key.empty() ? tag : " " + tag;
                // Modules nothing imports still run their tests/benches: cruxc loads each as well.
                test_modules = test_module_names(entry);
                if (!test_modules.empty()) {
                    std::string joined;
                    for (const auto& name : test_modules) {
                        joined += name + '\n';
                    }
                    sanitize_key += ":" + crux::fingerprint(joined).substr(0, 16);
                }
            }
            // R6a.8 (D988): every package's `[target.<selected>] libraries`, each name once, go
            // to cruxc as `--link-lib=`; the list keys objects, no-op manifest and link (as cruxc
            // keys it), so editing it rebuilds. `check` links nothing.
            // CI.2: project_links (resolved once below the graph, before any cruxc) splits them
            // into system names and confined project library files.
            std::vector<std::string> link_libraries;
            if (!checking) {
                link_libraries = project_links.system;
                for (const auto& library : cs_build.link_libraries) {
                    if (std::find(link_libraries.begin(), link_libraries.end(), library) ==
                        link_libraries.end()) {
                        link_libraries.push_back(library);
                    }
                }
                for (const auto& library : interop_build.link_libraries) {
                    if (std::find(link_libraries.begin(), link_libraries.end(), library) ==
                        link_libraries.end()) {
                        link_libraries.push_back(library);
                    }
                }
                if (link_libraries.size() > crux::max_link_libraries) {
                    throw cp::Error("PKG0001", "the package graph names more than " +
                                                   std::to_string(crux::max_link_libraries) +
                                                   " libraries for target " + selected->name);
                }
                if (const auto key = crux::link_libraries_key(link_libraries); !key.empty()) {
                    sanitize_key += (sanitize_key.empty() ? "" : " ") + key;
                }
            }
            std::vector<std::string> link_archives;
            if (!checking) {
                for (const auto& archive : cs_build.archives) {
                    link_archives.push_back(archive.string());
                }
                // CI.2 (D-CI2-1): a project library goes on the link line as its canonical
                // path, the file resolve_link_inputs confined and digested; cruxc keys its
                // bytes (link identity + no-op manifest), so a rebuilt library relinks.
                for (const auto& library : project_links.files) {
                    link_archives.push_back(library.file.string());
                }
                for (const auto& archive : interop_build.link_archives) {
                    const std::string s = archive.string();
                    if (std::find(link_archives.begin(), link_archives.end(), s) ==
                        link_archives.end()) {
                        link_archives.push_back(s);
                    }
                }
                if (link_archives.size() > crux::max_link_archives) {
                    throw cp::Error("PKG0001",
                                    "more than " + std::to_string(crux::max_link_archives) +
                                        " [c-source] archives and project libraries to link");
                }
                if (cs_build.used_cpp) {
                    sanitize_key += (sanitize_key.empty() ? "" : " ") + std::string("cpp=1");
                }
            }
            // H5.2 (D-H5.3): the root package's `[target.<selected>] cpu` / `features` only.
            std::string cpu;
            std::vector<std::string> target_features;
            for (const auto& [id, package] : report.graph->packages) {
                const bool root_pkg = id == report.graph->entry;
                if (!root_pkg && (!package.cpus.empty() || !package.target_features.empty())) {
                    throw cp::Error("PKG0001", "[target.*] cpu / features are root package only; "
                                               "dependency " +
                                                   package.name + " sets them");
                }
                if (const auto found = package.cpus.find(selected->name);
                    root_pkg && found != package.cpus.end()) {
                    cpu = found->second;
                }
                if (const auto found = package.target_features.find(selected->name);
                    root_pkg && found != package.target_features.end()) {
                    target_features = found->second;
                }
            }
            // H5.2: the CPU / feature changes are keyed as cruxc keys them (H5.3a slice 2:
            // profiles + features travel in the plan, keyed per unit by condition_inputs).
            if (const auto key = crux::target_config_key(crux::build_config(
                    *selected, {}, release, {}, {}, false, cpu, target_features));
                !key.empty()) {
                sanitize_key += (sanitize_key.empty() ? "" : " ") + key;
            }
            // RF2.a2: keyed as cruxc --lib keys it (its side products: library_products_missing).
            if (!library_kind.empty()) {
                sanitize_key +=
                    (sanitize_key.empty() ? "" : " ") + crux::library_key(library_kind, header);
            }
            // D70: the no-op check cruxc would run first, run here: a hit spawns no compiler.
            // RF2.d.5: a gated build never takes the fast path (cruxc refuses it too): the
            // previous, ungated build never ran the gate.
            const bool panic_gated =
                !is_unit_tests && !is_bench_build && !fuzz &&
                !(deny_panic_from.empty() ? entry.lib_deny_panic_from : deny_panic_from).empty();
            if (verbose && !report.json) {
                const std::lock_guard<std::mutex> lock(verbose_mu);
                const crux::progress::Hold quiet_progress;
                const auto& effective_profile = profile_chain.empty()
                                                    ? std::string(release ? "release" : "dev")
                                                    : profile_chain.front();
                std::cerr << '[' << crux::invoked_brand_cli() << "] target=" << selected->name
                          << " profile=" << effective_profile << " opt=" << opt
                          << " debug=" << debug_level << " lto=" << lto_mode << '\n';
            }
            auto phase_start = std::chrono::steady_clock::now();
            bool noop_missed = false;
            std::string noop_explain;
            const std::string effective_backend_arg =
                !backend.empty() ? backend : crux::backend_from_environment();
            if (effective_backend_arg != "auto" && effective_backend_arg != "fast" &&
                effective_backend_arg != "llvm") {
                throw cp::Error("PKG0001", "--backend takes auto, fast or llvm");
            }
            const std::string effective_backend_key =
                crux::resolve_backend_key(effective_backend_arg, crux::opt_option(opt), debug_level,
                                          !sanitize_set.empty(), library_kind, *selected, false);
            const bool effective_dev_shared_deps =
                crux::resolve_dev_shared_deps(dev_shared_deps_flag, opt, library_kind, sanitize_set,
                                              no_incremental, verify_incremental, *selected);
            if (!checking && !panic_gated && !no_incremental && !verify_incremental &&
                verified_sibling(compiler)) {
                if (auto hit = noop_in_process(
                        compiler, plan_text, entry.entry, cache_root, destination, report_path,
                        crux::opt_option(opt), debug_level, sanitize_key, jobs, borrow_scale,
                        *selected, report.json, diagnostics.value_or(crux::DiagnosticVersion::v11),
                        library_kind, header, link_archives, cs_build.used_cpp, effective_lto,
                        effective_backend_key, effective_dev_shared_deps, noop_missed,
                        explain_cache, noop_explain);
                    hit && verified_sibling(compiler)) {
                    out.compiler = std::move(hit->output);
                    out.phases.push_back({"input_manifest", elapsed(phase_start), true});
                    destination = hit->executable;
                    if (verbose && !report.json) {
                        const std::lock_guard<std::mutex> lock(verbose_mu);
                        const crux::progress::Hold quiet_progress;
                        std::cerr << '[' << crux::invoked_brand_cli()
                                  << "] cache hit (no-op): " << destination.string() << '\n';
                    }
                }
            } else if (explain_cache && !checking) {
                noop_explain = no_incremental
                                   ? "[cache] noop skipped: --no-incremental\n"
                                   : "[cache] noop skipped: fast path disabled by build options\n";
            }
            if (!out.compiler) {
                PlanFile plan(plan_text);
                std::optional<PlanFile> module_list;
                std::vector<std::string> command{compiler.string(),    checking ? "check" : "build",
                                                 entry.entry.string(), "--source-plan",
                                                 plan.path.string(),   "--cache-root",
                                                 cache_root.string(),  "--target",
                                                 selected->name};
                if (report.json) {
                    command.insert(command.end(), {"--format", "json"});
                    if (diagnostics) {
                        command.insert(
                            command.end(),
                            {"--diagnostics-version",
                             *diagnostics == crux::DiagnosticVersion::v12 ? "1.2" : "1.1"});
                    }
                }
                if (checking && lint_check) {
                    command.push_back("--lint");
                }
                if (checking && deny_warnings) {
                    command.push_back("--deny-warnings");
                }
                if (checking && doc_check) {
                    command.push_back("--doc-check");
                }
                if (verbose && !report.json) {
                    command.push_back("--verbose");
                }
                if (release) {
                    command.push_back("--release");
                }
                if (opt != default_opt && !checking) {
                    command.push_back("--opt-level=" + std::to_string(opt));
                }
                if (!effective_lto.empty() && !checking) {
                    command.push_back("--lto=" + effective_lto);
                }
                if (!backend.empty() && !checking) {
                    command.push_back("--backend=" + backend);
                }
                if (dev_shared_deps_flag.has_value() && !checking) {
                    command.push_back(*dev_shared_deps_flag ? "--dev-shared-deps"
                                                            : "--no-dev-shared-deps");
                }
                if (!cpu.empty()) {
                    command.push_back("--cpu=" + cpu); // H5.2
                }
                for (const auto& change : target_features) {
                    command.push_back("--target-feature=" + change);
                }
                // Debug off forwards nothing: the cruxc command line stays as before H1.3.
                // The option gate rejects `check --debug`, but a manifest `[profile.dev] debug`
                // still reaches here on `crux check`: cruxc check takes no --debug (E0005).
                if (debug_level != "none" && !checking) {
                    command.push_back("--debug=" + debug_level);
                }
                // Sanitize off forwards nothing (the cruxc command line stays as before 5c).
                if (!sanitize_set.empty()) {
                    command.push_back("--sanitize=" + sanitize_set);
                }
                for (const auto& library : link_libraries) {
                    command.push_back("--link-lib=" + library); // R6a.8
                }
                for (const auto& archive : link_archives) {
                    command.push_back("--link-archive=" + archive); // VG G3a
                }
                if (!checking && cs_build.used_cpp) {
                    command.push_back("--link-cpp"); // VG G3b
                }
                if (fuzz) {
                    command.push_back("--fuzz-target=" + fuzz_target);
                }
                // RF2.d.5 (F-040): the panic gate, flags first, else the root's [lib] fields.
                if (!is_unit_tests && !is_bench_build && !fuzz) {
                    const bool flags = !deny_panic_from.empty();
                    const auto& entries = flags ? deny_panic_from : entry.lib_deny_panic_from;
                    if (!entries.empty()) {
                        std::string listed;
                        for (const auto& symbol : entries) {
                            listed += (listed.empty() ? "" : ",") + symbol;
                        }
                        command.push_back("--deny-panic-from=" + listed);
                        const auto& allowlist = flags ? panic_allowlist : entry.lib_panic_allowlist;
                        if (!allowlist.empty()) {
                            command.push_back("--panic-allowlist=" + allowlist.string());
                        }
                    }
                }
                if (!library_kind.empty()) {
                    command.insert(command.end(), {"--lib", library_kind}); // RF2.a2
                    if (!header.empty()) {
                        command.insert(command.end(), {"--emit-header", header}); // RF2.b1
                    }
                }
                if (is_unit_tests || is_bench_build) {
                    command.push_back(is_bench_build ? "--bench" : "--test");
                    if (!test_modules.empty()) {
                        std::string listed;
                        for (const auto& name : test_modules) {
                            listed += name + '\n';
                        }
                        module_list.emplace(listed);
                        command.insert(command.end(),
                                       {"--test-modules", module_list->path.string()});
                    }
                }
                if (!report_path.empty()) {
                    command.insert(command.end(), {"--timings", report_path.string()});
                }
                if (!error_limit.empty()) {
                    command.insert(command.end(), {"--error-limit", error_limit});
                }
                if (!borrow_scale.empty()) {
                    command.insert(command.end(), {"--borrow-work-scale", borrow_scale});
                }
                if (no_incremental && !checking) {
                    command.push_back("--no-incremental");
                }
                if (explain_cache && !checking) {
                    command.push_back("--explain-cache");
                }
                if (verify_incremental && !checking) {
                    command.push_back("--verify-incremental");
                }
                if (!jobs.empty() && !checking) {
                    command.insert(command.end(), {"-j", jobs});
                }
                if (!priority_flag.empty()) {
                    command.push_back("--priority=" + priority_flag);
                }
                // Re-read per invocation. A project can run multiple builds, and
                // even a replacement with identical metadata invalidates both shortcuts.
                const bool compiler_matches_toolchain = verified_sibling(compiler);
                if (!compiler_matches_toolchain) {
                    command.push_back("--no-daemon");
                    noop_missed = false;
                    noop_explain.clear();
                } else if (daemon_flag) {
                    command.push_back(*daemon_flag ? "--daemon" : "--no-daemon");
                }
                if (!checking) {
                    command.insert(command.end(), {"-o", destination.string()});
                }
                phase_start = std::chrono::steady_clock::now();
                // P2 a0: the timings report's clock starts at this driver's start; cruxc records
                // the driver's work so far as stage `driver` (the spawn lands in untimed_ms).
                std::vector<std::pair<std::string, std::string>> origin;
                if (!report_path.empty()) {
                    origin.emplace_back("CRUX_INTERNAL_TIMINGS_ORIGIN",
                                        crux::Timings::driver_origin(driver_start));
                }
                // P2 b1: the no-op check above ran to a miss on these inputs; cruxc skips its
                // own copy of it (a wrong hint only costs a rebuild, never a stale hit).
                if (noop_missed) {
                    origin.emplace_back("CRUX_INTERNAL_NOOP_CHECKED", "miss");
                }
                const auto& child_progress =
                    suppress_tty_progress ? suppressed_progress_environment : progress_environment;
                origin.insert(origin.end(), child_progress.begin(), child_progress.end());
                origin.insert(origin.end(), diag_environment.begin(), diag_environment.end());
                std::optional<crux::progress::Hold> compiler_draws;
                if (!suppress_tty_progress) {
                    compiler_draws.emplace(); // cruxc owns the line meanwhile
                }
                if (verbose && !report.json) {
                    const std::lock_guard<std::mutex> lock(verbose_mu);
                    const crux::progress::Hold quiet_progress;
                    std::cerr << '[' << crux::invoked_brand_cli() << "] running:";
                    for (const auto& part : command) {
                        std::cerr << ' ' << part;
                    }
                    std::cerr << '\n';
                }
                // Phase 6B: direct `crux -> daemon` IPC eliminates the middle `cruxc.exe` spawn.
                const bool want_daemon =
                    daemon_flag.value_or(crux::daemon_env_enabled().value_or(false));
                const bool try_direct_daemon = want_daemon && compiler_matches_toolchain &&
                                               !crux::daemon_should_bypass(command);
                bool used_direct_daemon = false;
                if (try_direct_daemon) {
                    std::vector<std::pair<std::string, std::string>> daemon_env = origin;
                    if (!suppress_tty_progress &&
                        crux::progress::mode() == crux::progress::Mode::tty) {
                        // A detached daemon has no attached console; suppress TTY progress lines
                        // rather than letting `\r` updates land in captured stderr.
                        for (auto& [k, v] : daemon_env) {
                            if (k == "AGNI_PROGRESS" || k == "CRUX_PROGRESS") {
                                v = "never";
                            } else if (k == "CRUX_INTERNAL_PROGRESS_CONSOLE") {
                                v.clear();
                            }
                        }
                    }
                    auto req = crux::build_daemon_compile_req(command, daemon_env, true);
                    crux::DaemonCompileResp resp;
                    if (crux::daemon_try_compile(CRUX_BUILD_ID, compiler, std::move(req), resp,
                                                 true, daemon_pool_slot)) {
                        out.compiler =
                            crux::ProcessOutput{resp.exit_code, std::move(resp.stdout_bytes),
                                                std::move(resp.stderr_bytes), false};
                        used_direct_daemon = true;
                    }
                }
                if (!used_direct_daemon) {
                    std::vector<std::string> fallback_command = command;
                    if (try_direct_daemon) {
                        // Direct IPC failed or timed out: pass `--no-daemon` so the fallback
                        // `cruxc` executes directly instead of double-attempting the daemon.
                        fallback_command.erase(std::remove(fallback_command.begin() + 1,
                                                           fallback_command.end(), "--daemon"),
                                               fallback_command.end());
                        fallback_command.push_back("--no-daemon");
                    }
                    const std::vector<std::string> drop_hint{"CRUX_INTERNAL_NOOP_CHECKED"};
                    out.compiler = crux::capture_process(
                        fallback_command, SIZE_MAX, false, 0, nullptr,
                        compiler_matches_toolchain ? nullptr : &drop_hint, &origin);
                }
                if (explain_cache && !noop_explain.empty()) {
#ifdef _WIN32
                    std::string translated;
                    for (char c : noop_explain) {
                        if (c == '\n') {
                            translated += '\r';
                        }
                        translated += c;
                    }
                    out.compiler->err = translated + out.compiler->err;
#else
                    out.compiler->err = noop_explain + out.compiler->err;
#endif
                }
                out.phases.push_back({checking ? "compiler_check" : "compiler_build_and_link",
                                      elapsed(phase_start), std::nullopt});
            }
            if (out.compiler->exit_code) {
                out.exit_code = out.compiler->exit_code;
                return out.exit_code;
            }
            if (is_unit_tests || is_bench_build || skip_run) {
                out.exit_code = 0;
                return 0; // L3 / G1b / test-bundle: caller drives the binary
            }
            if (executable_command && !checking && !fuzz && !effective_copy_to.empty()) {
                const auto inside_copy = effective_copy_to.lexically_relative(root);
                if (!inside_copy.empty() &&
                    (*inside_copy.begin() == ".agni" || *inside_copy.begin() == ".crux")) {
                    crux::require_no_links(root, inside_copy, "copy_to directory");
                }
                std::error_code dir_ec;
                fs::create_directories(effective_copy_to, dir_ec);
                if (dir_ec || !fs::is_directory(effective_copy_to, dir_ec)) {
                    throw cp::Error("PKG0002", "cannot create copy_to directory: " +
                                                   effective_copy_to.string());
                }
                const auto copy_artifact = [&](const fs::path& src, const char* what) {
                    std::error_code src_ec;
                    if (src.empty() || !fs::is_regular_file(src, src_ec) || src_ec) {
                        return;
                    }
                    const fs::path dst_file =
                        (effective_copy_to / src.filename()).lexically_normal();
                    if (crux::same_path(src, dst_file)) {
                        return;
                    }
                    guard_metadata(dst_file, what);
                    const fs::path staged =
                        effective_copy_to /
                        ("." + dst_file.filename().string() +
                         (crux::invoked_as_legacy_crux() ? ".crux-copy.tmp" : ".agni-copy.tmp"));
                    std::error_code copy_ec;
                    fs::copy_file(src, staged, fs::copy_options::overwrite_existing, copy_ec);
                    if (copy_ec) {
                        std::error_code ignored;
                        fs::remove(staged, ignored);
                        throw cp::Error("PKG0002", "cannot copy " + src.string() + " to " +
                                                       dst_file.string() + ": " +
                                                       copy_ec.message());
                    }
                    crux::publish_file(staged, dst_file);
                    out.copied_artifacts.push_back(dst_file.string());
                    if (verbose && !report.json) {
                        const std::lock_guard<std::mutex> lock(verbose_mu);
                        const crux::progress::Hold quiet_progress;
                        std::cerr << '[' << crux::invoked_brand_cli() << "] copied "
                                  << dst_file.string() << '\n';
                    }
                };
                out.copied_artifacts.clear();
                // Validate and stage any dev-shared-deps runtime BEFORE publishing `destination`
                // so a failed check never leaves an orphan EXE without its DLL, and verify the
                // digest on the staged temp file to close any check-then-use TOCTOU window.
                struct StagedDevDepsCopy {
                    fs::path staged;
                    fs::path dst_file;
                };
                std::optional<StagedDevDepsCopy> staged_dev_deps;
                if (effective_dev_shared_deps) {
                    const fs::path slot =
                        crux::cache_slot(fs::absolute(entry.entry).lexically_normal().string(),
                                         fs::absolute(destination).lexically_normal(),
                                         crux::opt_option(opt), false, sanitize_key, effective_lto);
                    const fs::path slot_dir = cache_root / slot;
                    crux::require_no_links(slot_dir, fs::path("dev-deps-sidecar"),
                                           "dev-deps sidecar");
                    const auto sc = crux::read_bounded(slot_dir / "dev-deps-sidecar", 512);
                    if (sc.status != crux::BoundedRead::Ok) {
                        throw cp::Error(
                            "PKG0002", "cannot copy dev-shared-deps runtime: missing or unreadable "
                                       "dev-deps-sidecar");
                    }
                    const auto secret = crux::cache_secret();
                    const auto parsed = crux::parse_dev_deps_sidecar(secret, sc.text);
                    if (!parsed) {
                        throw cp::Error("PKG0002",
                                        "cannot copy dev-shared-deps runtime: invalid or tampered "
                                        "dev-deps-sidecar");
                    }
                    if (parsed->has_runtime) {
                        const fs::path rt_src = destination.parent_path() / parsed->filename;
                        crux::require_no_links(destination.parent_path(),
                                               fs::path(parsed->filename),
                                               "dev-shared-deps runtime");
                        std::error_code src_ec;
                        if (!fs::is_regular_file(rt_src, src_ec) || src_ec) {
                            throw cp::Error(
                                "PKG0002",
                                "cannot copy dev-shared-deps runtime: missing adjacent runtime "
                                "library '" +
                                    parsed->filename + "'");
                        }
                        const fs::path rt_dst =
                            (effective_copy_to / rt_src.filename()).lexically_normal();
                        if (!crux::same_path(rt_src, rt_dst)) {
                            guard_metadata(rt_dst, "copy dev-shared-deps runtime");
                            const fs::path rt_staged =
                                effective_copy_to /
                                ("." + rt_dst.filename().string() +
                                 (crux::invoked_as_legacy_crux() ? ".crux-copy.tmp"
                                                                 : ".agni-copy.tmp"));
                            std::error_code copy_ec;
                            fs::copy_file(rt_src, rt_staged, fs::copy_options::overwrite_existing,
                                          copy_ec);
                            if (copy_ec) {
                                std::error_code ignored;
                                fs::remove(rt_staged, ignored);
                                throw cp::Error("PKG0002", "cannot copy " + rt_src.string() +
                                                               " to " + rt_dst.string() + ": " +
                                                               copy_ec.message());
                            }
                            constexpr uint64_t dev_deps_copy_max_bytes = uint64_t{512} << 20;
                            const auto actual = crux::file_product_digest(secret, rt_staged,
                                                                          dev_deps_copy_max_bytes);
                            if (!actual || actual->size != parsed->digest.size ||
                                !crux::digest_equal(actual->digest, parsed->digest.digest)) {
                                std::error_code ignored;
                                fs::remove(rt_staged, ignored);
                                throw cp::Error(
                                    "PKG0002",
                                    "cannot copy dev-shared-deps runtime: adjacent runtime "
                                    "library '" +
                                        parsed->filename + "' failed integrity verification");
                            }
                            staged_dev_deps = StagedDevDepsCopy{rt_staged, rt_dst};
                        } else {
                            constexpr uint64_t dev_deps_copy_max_bytes = uint64_t{512} << 20;
                            const auto actual =
                                crux::file_product_digest(secret, rt_src, dev_deps_copy_max_bytes);
                            if (!actual || actual->size != parsed->digest.size ||
                                !crux::digest_equal(actual->digest, parsed->digest.digest)) {
                                throw cp::Error(
                                    "PKG0002",
                                    "cannot copy dev-shared-deps runtime: adjacent runtime "
                                    "library '" +
                                        parsed->filename + "' failed integrity verification");
                            }
                        }
                    }
                }
                try {
                    copy_artifact(destination, "copy output");
                    if (!header.empty()) {
                        copy_artifact(fs::path(header), "copy C header");
                    }
                    const auto ext = destination.extension();
                    if (ext == ".dll") {
                        auto implib = destination;
                        implib.replace_extension(".lib");
                        copy_artifact(implib, "copy import library");
                    }
                    if (ext == ".exe" || ext == ".dll") {
                        auto pdb = destination;
                        pdb.replace_extension(".pdb");
                        copy_artifact(pdb, "copy PDB");
                    }
                    if (staged_dev_deps) {
                        crux::publish_file(staged_dev_deps->staged, staged_dev_deps->dst_file);
                        out.copied_artifacts.push_back(staged_dev_deps->dst_file.string());
                        if (verbose && !report.json) {
                            const std::lock_guard<std::mutex> lock(verbose_mu);
                            const crux::progress::Hold quiet_progress;
                            std::cerr << '[' << crux::invoked_brand_cli() << "] copied "
                                      << staged_dev_deps->dst_file.string() << '\n';
                        }
                    }
                } catch (...) {
                    if (staged_dev_deps) {
                        std::error_code ignored;
                        fs::remove(staged_dev_deps->staged, ignored);
                    }
                    throw;
                }
            }
            if (report.command == "run" || report.command == "test") {
                phase_start = std::chrono::steady_clock::now();
                out.program =
                    crux::capture_process({destination.string()}, program_output_limit, false, 0,
                                          nullptr, nullptr, nullptr, nullptr, false, true);
                out.phases.push_back({"execution", elapsed(phase_start), std::nullopt});
                // H1.6 (D85): a panic trace in stderr is symbolized against the exe just run.
                if (out.program->err.find("crux-frame ") != std::string::npos) {
                    std::string warning;
                    try {
                        out.program->err =
                            cp::symbolize_log(destination, out.program->err, warning);
                    } catch (const std::exception& error) {
                        warning = error.what();
                    }
                    if (!warning.empty()) {
                        out.program->err +=
                            std::string(crux::invoked_brand_cli()) + ": warning: " + warning + "\n";
                    }
                }
                out.exit_code = out.program->exit_code;
                return out.exit_code;
            }
            if (fuzz) {
                // Slice 5e (D518): libFuzzer keeps its corpus in target/fuzz/<M.F>/corpus and
                // writes findings (crash-<sha1>) to target/fuzz/<M.F>/artifacts/; a finding is a
                // non-zero exit. The user's `-- args` follow ours (libFuzzer: last flag wins).
                const auto base = root / "target" / "fuzz" / fuzz_directory;
                const auto inside = fs::path("target") / "fuzz" / fuzz_directory;
                crux::require_no_links(root, inside, "fuzz directory");
                fs::create_directories(base / "corpus");
                fs::create_directories(base / "artifacts");
                crux::require_no_links(root, inside / "corpus", "fuzz corpus directory");
                crux::require_no_links(root, inside / "artifacts", "fuzz artifact directory");
                std::vector<std::string> run{destination.string(),
                                             "-artifact_prefix=" +
                                                 ((base / "artifacts").string() + "/")};
                run.insert(run.end(), fuzz_arguments.begin(), fuzz_arguments.end());
                run.push_back((base / "corpus").string());
                phase_start = std::chrono::steady_clock::now();
                if (report.json) {
                    // The envelope carries the output; keep its tail (the final crash report).
                    out.program = crux::capture_process(run, program_output_limit, true, 0, nullptr,
                                                        nullptr, nullptr, nullptr, false, true);
                    out.phases.push_back({"execution", elapsed(phase_start), std::nullopt});
                    out.exit_code = out.program->exit_code;
                    return out.exit_code;
                }
                // Text: the fuzzer inherits stdout / stderr, so its progress shows live and
                // Ctrl-C loses nothing. The build output prints first, then is not re-emitted.
                relay(std::cout, out.compiler->out);
                relay(std::cerr, out.compiler->err);
                out.compiler.reset();
                std::cout.flush();
                std::cerr.flush();
                std::fflush(nullptr);
                InterruptGuard interrupt;
                const int code = crux::process(run);
                out.phases.push_back({"execution", elapsed(phase_start), std::nullopt});
                out.exit_code = code;
                return code;
            }
            out.exit_code = 0;
            return 0;
        };
        auto compile = [&](const cp::Graph& graph, fs::path destination) {
            CompileResult local;
            const int code = compile_into(graph, std::move(destination), feature_sets, unit_tests,
                                          bench_build, false, local);
            report.compiler = std::move(local.compiler);
            report.program = std::move(local.program);
            report.phases.insert(report.phases.end(), std::make_move_iterator(local.phases.begin()),
                                 std::make_move_iterator(local.phases.end()));
            if (executable_command) {
                report.copied_artifacts = std::move(local.copied_artifacts);
            }
            return code;
        };
        auto run_conventions = [&](const cp::Graph& graph, int& exit_code) -> bool {
            if (exit_code != 0 || !check_conventions) {
                return false;
            }
            const auto& entry_pkg = graph.packages.at(graph.entry);
            const std::string plan_text = cp::source_plan(graph, feature_sets, profile_chain);
            crux::Source src{entry_pkg.entry.string(), crux::read_file(entry_pkg.entry), {}};
            src.validate();
            const auto sp = crux::read_source_plan(src, fs::path(), &plan_text);
            auto tokens = crux::lex(src);
            auto mod = crux::parse(src, tokens);
            auto prog = crux::load_program(src, std::move(mod), entry_pkg.entry.parent_path(),
                                           sp.get(), *selected);
            crux::check(prog, false);
            uint64_t borrow_work = 0;
            crux::check_borrows(prog, borrow_work);
            const auto findings = crux::doc::check_conventions(prog);
            if (findings.empty()) {
                return false;
            }
            exit_code = 1;
            std::string first_msg;
            for (const auto& f : findings) {
                const std::string line_msg = "error[" + f.code + "]: " + f.message;
                if (first_msg.empty()) {
                    first_msg = line_msg;
                }
                if (!report.json && !quiet) {
                    std::cerr << line_msg << "\n";
                }
            }
            report.emit(1, "PKG0010",
                        std::to_string(findings.size()) + " convention violation(s): " + first_msg);
            return true;
        };
        if (report.command == "doc") {
            const auto& graph = *report.graph;
            const auto& entry = graph.packages.at(graph.entry);
            const auto doc_state_dir = cp::state_dir_name(root);
            if (!custom_cache) {
                crux::require_no_links(root, fs::path(doc_state_dir) / "compiler",
                                       "cache directory");
            }
            const auto cache_root =
                custom_cache ? custom_cache_root : (root / doc_state_dir / "compiler");
            const auto site = (doc_out.empty() ? root / "build" / "doc" : fs::absolute(doc_out))
                                  .lexically_normal();
            PlanFile plan(cp::source_plan(graph, feature_sets, profile_chain));
            std::vector<std::string> command{compiler.string(),
                                             "doc",
                                             entry.entry.string(),
                                             "--source-plan",
                                             plan.path.string(),
                                             "--cache-root",
                                             cache_root.string(),
                                             "--target",
                                             selected->name,
                                             "--format",
                                             "html",
                                             "--out",
                                             site.string()};
            if (!error_limit.empty()) {
                command.insert(command.end(), {"--error-limit", error_limit});
            }
            if (!priority_flag.empty()) {
                command.push_back("--priority=" + priority_flag);
            }
            start = std::chrono::steady_clock::now();
            report.compiler = crux::capture_process(command, SIZE_MAX, false, 0, nullptr, nullptr,
                                                    &diag_environment);
            report.phases.push_back({"compiler_doc", elapsed(start), std::nullopt});
            int code = report.compiler->exit_code;
            if (code == 0 && open_site) {
                // Hand index.html to the desktop's default browser, detached (never waited on).
#ifdef _WIN32
                const std::string opener = "explorer.exe";
#elif defined(__APPLE__)
                const std::string opener = "open";
#else
                const std::string opener = "xdg-open";
#endif
                // No desktop opener: the site is written; the path is in the report.
                (void)open_detached(opener, (site / "index.html").string());
            }
            if (run_conventions(graph, code)) {
                return code;
            }
            report.emit(code);
            return code;
        }
        auto collect_tests_cx = [&]() -> std::vector<fs::path> {
            std::vector<fs::path> found;
            if (fs::is_directory(root / "tests")) {
                for (const auto& entry_file : fs::directory_iterator(root / "tests")) {
                    if (entry_file.is_regular_file() && (entry_file.path().extension() == ".agni" ||
                                                         entry_file.path().extension() == ".cx")) {
                        found.push_back(entry_file.path());
                    }
                }
            }
            std::sort(found.begin(), found.end());
            return found;
        };
        auto package_test_alias = [&](const cp::Graph& base) -> std::pair<std::string, bool> {
            const std::string& package_name = base.packages.at(base.entry).name;
            std::string alias = package_name;
            std::replace(alias.begin(), alias.end(), '-', '_');
            return {alias, cp::valid_alias(alias)};
        };
        auto make_test_program_graph = [&](const cp::Graph& base, const fs::path& file,
                                           const std::string& alias,
                                           bool valid_alias) -> cp::Graph {
            cp::Graph test_graph = base;
            const auto& own = test_graph.packages.at(test_graph.entry);
            cp::Package program = own;
            program.id = own.id + "_tests";
            program.name = own.name + "-tests";
            program.entry = file;
            if (valid_alias && !own.dependencies.contains(alias)) {
                program.dependencies.emplace(alias, own.id);
            }
            test_graph.entry = program.id;
            test_graph.packages.emplace(program.id, std::move(program));
            return test_graph;
        };
        auto make_test_bundle_graph = [&](const cp::Graph& base, const fs::path& bundle_dir,
                                          const fs::path& entry_file, const std::string& alias,
                                          bool valid_alias) -> cp::Graph {
            cp::Graph test_graph = base;
            const auto& own = test_graph.packages.at(test_graph.entry);
            cp::Package program = own;
            program.id = own.id + "_tests";
            program.name = own.name + "-tests";
            program.root = bundle_dir;
            program.source_root = bundle_dir;
            program.entry = entry_file;
            if (valid_alias && !own.dependencies.contains(alias)) {
                program.dependencies.emplace(alias, own.id);
            }
            test_graph.entry = program.id;
            test_graph.packages.emplace(program.id, std::move(program));
            return test_graph;
        };
        if (report.command == "test") {
            const size_t test_workers = !test_jobs_str.empty()
                                            ? *crux::parse_count(test_jobs_str)
                                            : (!jobs.empty() ? *crux::parse_count(jobs) : 0);
            if (test_workers > 0) {
                crux::set_frontend_jobs(test_workers);
            }
            const UnitTestOptions test_options{test_filter,       test_excludes, test_include_tags,
                                               test_exclude_tags, test_workers,  fail_fast};
            // Unit-test failures (not a failed build) let the tests/*.cx programs run too, unless
            // `--fail-fast`; every failure is then reported once, at the end.
            size_t unit_failed = 0;
            if (const int code = run_unit_tests(report, compile, unit_tests, effective_build_root,
                                                release, test_options)) {
                if (fail_fast || !report.unit_ran) {
                    return code;
                }
                unit_failed = static_cast<size_t>(
                    std::count_if(report.unit_tests.begin(), report.unit_tests.end(),
                                  [](const auto& test) { return test.status == "fail"; }));
            }
            std::vector<fs::path> files = collect_tests_cx();
            // A program's test name is its file stem (`tests/smoke.cx` -> `smoke`): FILTER and
            // `--exclude` match it by substring like a unit test's `module::name`, and as it has
            // no tags, `--tag` leaves it out. Filtered programs are not built.
            const size_t programs_filtered =
                static_cast<size_t>(std::erase_if(files, [&](const fs::path& file) {
                    const std::string name = file.stem().string();
                    if (!test_include_tags.empty() || name.find(test_filter) == std::string::npos) {
                        return true;
                    }
                    return std::any_of(test_excludes.begin(), test_excludes.end(),
                                       [&](const std::string& excluded) {
                                           return name.find(excluded) != std::string::npos;
                                       });
                }));
            // The import alias of the package is its name with '-' read as '_' (`my-lib` ->
            // `my_lib`); a name that is no identifier even then (`2d`, a keyword) gets no alias.
            const auto [import_alias, valid_import_alias] = package_test_alias(*report.graph);
            const std::string& package_name = report.graph->packages.at(report.graph->entry).name;
            if (!valid_import_alias && !files.empty()) {
                std::cerr << crux::invoked_brand_cli() << ": warning: package name '"
                          << package_name
                          << "' is not an import alias, so tests/*.cx cannot import the package "
                             "by name\n";
            }
            if (!files.empty()) {
                report.compiler.reset();
                report.program.reset();
                cp::FeatureSets test_feature_sets = feature_sets;
                {
                    const auto& own = report.graph->packages.at(report.graph->entry);
                    if (const auto found = feature_sets.find(own.id); found != feature_sets.end()) {
                        test_feature_sets[own.id + "_tests"] = found->second;
                    }
                }
                const auto tests_dir =
                    fs::absolute(effective_build_root / (release ? "release" : "dev") / "tests")
                        .lexically_normal();
                const auto inside_tests = tests_dir.lexically_relative(root);
                if (!inside_tests.empty() &&
                    (*inside_tests.begin() == ".agni" || *inside_tests.begin() == ".crux")) {
                    crux::require_no_links(root, inside_tests, "build output directory");
                }
                fs::create_directories(tests_dir);
                const auto sep_env = crux::agni_env("SEPARATE_TEST_BINS").value_or("");
                const bool separate_test_bins =
                    separate_test_bins_flag || (!sep_env.empty() && sep_env != "0");
                std::vector<std::optional<size_t>> bundle_slots(files.size());
                fs::path bundle_exe;
                if (!separate_test_bins && files.size() >= 2) {
                    const auto& own = report.graph->packages.at(report.graph->entry);
                    crux::BuildConfig test_cfg;
                    test_cfg.target = selected;
                    test_cfg.profiles = profile_chain.empty()
                                            ? std::vector<std::string>{release ? "release" : "dev"}
                                            : profile_chain;
                    test_cfg.features_declared = true;
                    test_cfg.test_build = true;
                    for (const auto& [fname, unused_deps] : own.features) {
                        (void)unused_deps;
                        test_cfg.declared_features.push_back(fname);
                    }
                    if (const auto fit = feature_sets.find(own.id); fit != feature_sets.end()) {
                        test_cfg.features.assign(fit->second.begin(), fit->second.end());
                    }
                    struct BundleEntry {
                        size_t file_idx;
                        size_t slot;
                        std::string staged_source;
                    };
                    std::vector<BundleEntry> bundle_entries;
                    bundle_entries.reserve(files.size());
                    for (size_t idx = 0; idx < files.size(); ++idx) {
                        const size_t slot = bundle_entries.size();
                        if (auto staged = stage_test_program_for_bundle(
                                files[idx], slot, test_cfg, import_alias, valid_import_alias,
                                own.dependencies)) {
                            bundle_entries.push_back({idx, slot, std::move(staged->staged_source)});
                        }
                    }
                    if (bundle_entries.size() >= 2) {
                        const fs::path bundle_dir = tests_dir / "_agni_test_bundle";
                        const auto inside_bundle = bundle_dir.lexically_relative(root);
                        if (!inside_bundle.empty() && (*inside_bundle.begin() == ".agni" ||
                                                       *inside_bundle.begin() == ".crux")) {
                            crux::require_no_links(root, inside_bundle, "test bundle directory");
                        }
                        fs::create_directories(bundle_dir);
                        for (const auto& entry : bundle_entries) {
                            write_file_if_changed(bundle_dir /
                                                      ("p" + std::to_string(entry.slot) + ".agni"),
                                                  entry.staged_source);
                        }
                        // Remove stale staged modules from earlier runs with more tests.
                        std::error_code dir_ec;
                        for (fs::directory_iterator it(bundle_dir, dir_ec), end;
                             !dir_ec && it != end; it.increment(dir_ec)) {
                            const std::string fname = it->path().filename().string();
                            if (fname.size() > 6 && fname[0] == 'p' && fname.ends_with(".agni")) {
                                const std::string num_str = fname.substr(1, fname.size() - 6);
                                if (const auto parsed = crux::parse_count(num_str);
                                    parsed && *parsed >= bundle_entries.size()) {
                                    std::error_code rm_ec;
                                    fs::remove(it->path(), rm_ec);
                                }
                            }
                        }
                        std::string dispatcher;
                        dispatcher.reserve(256 + bundle_entries.size() * 96);
                        dispatcher += "module main;\n\n";
                        dispatcher += "import std::env;\n";
                        dispatcher += "import std::io;\n";
                        for (const auto& entry : bundle_entries) {
                            dispatcher += "import p" + std::to_string(entry.slot) + ";\n";
                        }
                        dispatcher += "\nfn main(): i32 {\n";
                        dispatcher += "    let args = env::args();\n";
                        dispatcher += "    if (args.len() < 2) {\n";
                        dispatcher += "        discard io::eprintln(\"agni test bundle: missing "
                                      "--agni-run-prog=<idx>\");\n";
                        dispatcher += "        return 2;\n";
                        dispatcher += "    }\n";
                        dispatcher += "    let arg = args[1].to_string_lossy();\n";
                        for (const auto& entry : bundle_entries) {
                            const std::string s = std::to_string(entry.slot);
                            dispatcher += "    if (arg == \"--agni-run-prog=";
                            dispatcher += s;
                            dispatcher += "\") { return p";
                            dispatcher += s;
                            dispatcher += "::__agni_prog_main_";
                            dispatcher += s;
                            dispatcher += "(); }\n";
                        }
                        dispatcher += "    discard io::eprintln(\"agni test bundle: unknown test "
                                      "program argument\");\n";
                        dispatcher += "    return 2;\n";
                        dispatcher += "}\n";
                        const fs::path main_cx = bundle_dir / "main.agni";
                        write_file_if_changed(main_cx, dispatcher);

                        bundle_exe =
                            tests_dir / (package_name + "-prog-bundle" + executable_suffix);
                        auto bundle_graph = make_test_bundle_graph(
                            *report.graph, bundle_dir, main_cx, import_alias, valid_import_alias);
                        CompileResult bundle_res;
                        const int bundle_code =
                            compile_into(bundle_graph, bundle_exe, test_feature_sets, false, false,
                                         false, bundle_res, 0U, true);
                        if (bundle_code == 0) {
                            report.phases.insert(report.phases.end(),
                                                 std::make_move_iterator(bundle_res.phases.begin()),
                                                 std::make_move_iterator(bundle_res.phases.end()));
                            for (const auto& entry : bundle_entries) {
                                bundle_slots[entry.file_idx] = entry.slot;
                            }
                        } else {
                            bundle_exe.clear();
                            if (verbose && !report.json) {
                                const std::lock_guard<std::mutex> lock(verbose_mu);
                                const crux::progress::Hold quiet_progress;
                                std::cerr << '[' << crux::invoked_brand_cli()
                                          << "] test bundle build failed (exit " << bundle_code
                                          << "); falling back to separate test binaries\n";
                                if (bundle_res.compiler) {
                                    relay(std::cerr, bundle_res.compiler->out);
                                    relay(std::cerr, bundle_res.compiler->err);
                                }
                            }
                        }
                    }
                }
                const size_t integration_workers =
                    test_workers > 0 ? std::min(test_workers, std::max<size_t>(1, files.size()))
                                     : crux::default_workers(files.size());
                const bool parallel_integration = files.size() > 1 && integration_workers > 1;
                const uint32_t daemon_pool_size =
                    parallel_integration
                        ? std::min<uint32_t>(crux::resolve_daemon_max_workers(),
                                             static_cast<uint32_t>(std::min<size_t>(
                                                 integration_workers, files.size())))
                        : 1U;
                const bool tty_progress =
                    parallel_integration && crux::progress::mode() == crux::progress::Mode::tty;
                struct IntegrationOutcome {
                    bool completed = false;
                    CompileResult result;
                    std::string rel_path;
                };
                std::vector<IntegrationOutcome> outcomes(files.size());
                std::vector<std::string> labels;
                std::optional<crux::progress::Scope> stage;
                if (tty_progress) {
                    labels.reserve(files.size());
                    for (const auto& file : files) {
                        labels.push_back(fs::relative(file, root).generic_string());
                    }
                    stage.emplace(crux::progress::Stage::tests, files.size());
                }
                std::mutex flush_mu;
                size_t next_to_flush = 0;
                bool stopped_at_failure = false;
                const auto flush_ordered = [&] {
                    if (report.json) {
                        return;
                    }
                    while (!stopped_at_failure && next_to_flush < files.size() &&
                           outcomes[next_to_flush].completed) {
                        const auto& res = outcomes[next_to_flush].result;
                        {
                            const std::lock_guard<std::mutex> io_lock(verbose_mu);
                            const crux::progress::Hold hold;
                            if (res.compiler) {
                                if (!report.quiet || res.exit_code != 0) {
                                    relay(std::cout, res.compiler->out);
                                }
                                relay(std::cerr, res.compiler->err);
                            }
                            if (res.program) {
                                relay(std::cout, res.program->out);
                                relay(std::cerr, res.program->err);
                            }
                            // One status line per program, like `test module::name ... ok`.
                            if (res.exit_code != 0 || !report.quiet) {
                                const auto p = crux::ansi_palette(report.color);
                                std::cout << "program " << outcomes[next_to_flush].rel_path
                                          << " ... ";
                                if (res.exit_code == 0) {
                                    std::cout << p.green_bold << "ok" << p.reset << '\n';
                                } else {
                                    std::cout
                                        << p.red_bold << "FAILED" << p.reset
                                        << (res.program
                                                ? " (exit " + std::to_string(res.exit_code) + ")"
                                                : std::string(" (build)"))
                                        << '\n';
                                }
                            }
                            std::cout.flush();
                            std::cerr.flush();
                        }
                        ++next_to_flush;
                        if (res.exit_code != 0 && fail_fast) {
                            stopped_at_failure = true;
                        }
                    }
                };
                const auto escaped =
                    crux::run_pool(integration_workers, files.size(), [&](size_t idx) {
                        const auto& file = files[idx];
                        if (tty_progress) {
                            crux::progress::working_on(&labels[idx]);
                        }
                        auto& outcome = outcomes[idx];
                        int code = 0;
                        if (bundle_slots[idx].has_value()) {
                            const auto phase_start = std::chrono::steady_clock::now();
                            outcome.result.program = crux::capture_process(
                                {bundle_exe.string(),
                                 "--agni-run-prog=" + std::to_string(*bundle_slots[idx])},
                                program_output_limit, false, 0, nullptr, nullptr, nullptr, nullptr,
                                false, true);
                            outcome.result.phases.push_back(
                                {"execution", elapsed(phase_start), std::nullopt});
                            if (outcome.result.program->err.find("crux-frame ") !=
                                std::string::npos) {
                                std::string warning;
                                try {
                                    outcome.result.program->err = cp::symbolize_log(
                                        bundle_exe, outcome.result.program->err, warning);
                                } catch (const std::exception& error) {
                                    warning = error.what();
                                }
                                if (!warning.empty()) {
                                    outcome.result.program->err +=
                                        std::string(crux::invoked_brand_cli()) +
                                        ": warning: " + warning + "\n";
                                }
                            }
                            outcome.result.exit_code = outcome.result.program->exit_code;
                            code = outcome.result.exit_code;
                        } else {
                            // RF1.h (F-001, D-B6): each tests/*.cx program is the entry of its own
                            // package, a copy of the root package (source root, profiles,
                            // libraries, features kept) that also depends on the root package under
                            // its package name, so a test imports the library by name (`import
                            // rhift;`) like a downstream consumer.
                            auto graph = make_test_program_graph(*report.graph, file, import_alias,
                                                                 valid_import_alias);
                            const auto destination =
                                tests_dir / (file.stem().string() + executable_suffix);
                            const uint32_t pool_slot =
                                daemon_pool_size > 1 ? static_cast<uint32_t>(idx % daemon_pool_size)
                                                     : 0U;
                            code = compile_into(graph, destination, test_feature_sets, false, false,
                                                tty_progress, outcome.result, pool_slot);
                        }
                        outcome.rel_path = fs::relative(file, root).generic_string();
                        {
                            const std::lock_guard<std::mutex> lock(flush_mu);
                            outcome.completed = true;
                            if (tty_progress) {
                                if (code != 0) {
                                    crux::progress::add(crux::progress::state.failed);
                                }
                                crux::progress::advance();
                            }
                            flush_ordered();
                        }
                        // A failed program stops the pool (no higher index starts) only with
                        // `--fail-fast`; by default every program runs and is reported.
                        return code == 0 || !fail_fast;
                    });
                stage.reset();
                // (index, exit code) of each failed program, in file order.
                std::vector<std::pair<size_t, int>> failures;
                for (size_t idx = 0; idx < files.size(); ++idx) {
                    if (escaped[idx]) {
                        std::rethrow_exception(escaped[idx]);
                    }
                    auto& outcome = outcomes[idx];
                    auto& res = outcome.result;
                    report.phases.insert(report.phases.end(),
                                         std::make_move_iterator(res.phases.begin()),
                                         std::make_move_iterator(res.phases.end()));
                    report.tests.push_back(
                        {outcome.rel_path, res.exit_code, res.compiler ? res.compiler->out : "",
                         res.program ? res.program->out : "", res.program ? res.program->err : "",
                         res.program && res.program->truncated});
                    // JSON: the report's own compiler / program are the first failure's (else
                    // the last program's).
                    if (report.json && failures.empty()) {
                        report.compiler = std::move(res.compiler);
                        report.program = std::move(res.program);
                    }
                    if (res.exit_code != 0) {
                        if (fail_fast) {
                            report.emit(res.exit_code, "PKG0010",
                                        "test failed: " + files[idx].filename().string());
                            return res.exit_code;
                        }
                        failures.emplace_back(idx, res.exit_code);
                    }
                }
                if (!report.json) {
                    const auto p = crux::ansi_palette(report.color);
                    std::cout << "program result: "
                              << (failures.empty() ? std::string(p.green_bold) + "ok"
                                                   : std::string(p.red_bold) + "FAILED")
                              << p.reset << ". " << files.size() - failures.size() << " passed; "
                              << failures.size() << " failed; " << programs_filtered
                              << " filtered out\n";
                    for (const auto& [idx, code] : failures) {
                        std::cout << "  failed: " << outcomes[idx].rel_path << " (exit " << code
                                  << ")\n";
                    }
                }
                if (!failures.empty() || unit_failed) {
                    // Exit code: 1 for failed unit tests (as before), else the first failed
                    // program's own nonzero exit code.
                    const int code = unit_failed ? 1 : failures.front().second;
                    std::string message;
                    if (unit_failed) {
                        message = std::to_string(unit_failed) + " test(s) failed";
                    }
                    if (failures.size() == 1) {
                        message += (message.empty() ? "" : "; ") + std::string("test failed: ") +
                                   files[failures.front().first].filename().string();
                    } else if (!failures.empty()) {
                        message += (message.empty() ? "" : "; ") + std::to_string(failures.size()) +
                                   " test programs failed:";
                        for (size_t i = 0; i < failures.size(); ++i) {
                            message +=
                                (i ? ", " : " ") + files[failures[i].first].filename().string();
                        }
                    }
                    report.emit(code, "PKG0010", message);
                    return code;
                }
            } else if (programs_filtered && !report.json) {
                std::cout << "program result: ok. 0 passed; 0 failed; " << programs_filtered
                          << " filtered out\n";
            }
            if (unit_failed) {
                report.emit(1, "PKG0010", std::to_string(unit_failed) + " test(s) failed");
                return 1;
            }
            report.emit(0);
            return 0;
        }
        if (report.command == "bench") {
            return run_benchmarks(
                report, compile, bench_build, effective_build_root, release, test_filter,
                bench_save.empty() ? fs::path() : fs::absolute(bench_save),
                bench_ab.empty() ? fs::path() : fs::absolute(bench_ab), bench_max_ratio);
        }
        if (report.command == "fix") {
            std::string fix_cpu;
            std::vector<std::string> fix_target_features;
            for (const auto& [id, package] : report.graph->packages) {
                const bool root_pkg = id == report.graph->entry;
                if (!root_pkg && (!package.cpus.empty() || !package.target_features.empty())) {
                    throw cp::Error("PKG0001", "[target.*] cpu / features are root package only; "
                                               "dependency " +
                                                   package.name + " sets them");
                }
                if (const auto found = package.cpus.find(selected->name);
                    root_pkg && found != package.cpus.end()) {
                    fix_cpu = found->second;
                }
                if (const auto found = package.target_features.find(selected->name);
                    root_pkg && found != package.target_features.end()) {
                    fix_target_features = found->second;
                }
            }
            if (has_migrate) {
                if (migrate_target.empty() ||
                    !crux::diagnostic_rules::is_valid_migration_target(migrate_target)) {
                    throw cp::Error("PKG0001",
                                    "unknown migration id '" + migrate_target + "'; valid ids: " +
                                        crux::diagnostic_rules::valid_migration_targets_list());
                }
                return run_migrate_fix_command(
                    root, *report.graph, feature_sets, profile_chain, custom_cache_root,
                    custom_cache, *selected, release, fix_cpu, fix_target_features, error_limit,
                    borrow_scale, priority_flag, migrate_target, !apply_flag, diagnostics_json_path,
                    diag_environment, report);
            }
            std::vector<cp::Graph> fix_test_graphs;
            cp::FeatureSets fix_test_feature_sets = feature_sets;
            if (check_tests) {
                const auto test_files = collect_tests_cx();
                if (!test_files.empty()) {
                    const auto [import_alias, valid_import_alias] =
                        package_test_alias(*report.graph);
                    const auto& own = report.graph->packages.at(report.graph->entry);
                    if (const auto found = feature_sets.find(own.id); found != feature_sets.end()) {
                        fix_test_feature_sets[own.id + "_tests"] = found->second;
                    }
                    for (const auto& file : test_files) {
                        fix_test_graphs.push_back(make_test_program_graph(
                            *report.graph, file, import_alias, valid_import_alias));
                    }
                }
            }
            return run_fix_command(root, *report.graph, feature_sets, profile_chain,
                                   custom_cache_root, custom_cache, *selected, release, fix_cpu,
                                   fix_target_features, error_limit, borrow_scale, priority_flag,
                                   dry_run, fix_codes, check_tests, fix_test_graphs,
                                   fix_test_feature_sets, diag_environment, report);
        }
        int code = compile(*report.graph, output);
        std::string check_fail_diag, check_fail_msg;
        if (code == 0 && check_or_lint && (check_tests || lint_check)) {
            const auto test_files = collect_tests_cx();
            if (!test_files.empty()) {
                const auto [import_alias, valid_import_alias] = package_test_alias(*report.graph);
                cp::FeatureSets test_feature_sets = feature_sets;
                {
                    const auto& own = report.graph->packages.at(report.graph->entry);
                    if (const auto found = feature_sets.find(own.id); found != feature_sets.end()) {
                        test_feature_sets[own.id + "_tests"] = found->second;
                    }
                }
                if (!report.json && report.compiler) {
                    relay(std::cout, report.compiler->out);
                    relay(std::cerr, report.compiler->err);
                    report.compiler.reset();
                }
                for (const auto& file : test_files) {
                    auto test_graph = make_test_program_graph(*report.graph, file, import_alias,
                                                              valid_import_alias);
                    CompileResult res;
                    const int test_code = compile_into(test_graph, fs::path(), test_feature_sets,
                                                       false, false, false, res);
                    const std::string rel_path = fs::relative(file, root).generic_string();
                    if (!report.json && res.compiler) {
                        relay(std::cout, res.compiler->out);
                        relay(std::cerr, res.compiler->err);
                    }
                    report.phases.insert(report.phases.end(),
                                         std::make_move_iterator(res.phases.begin()),
                                         std::make_move_iterator(res.phases.end()));
                    report.tests.push_back({rel_path, test_code,
                                            res.compiler ? res.compiler->out : "", "",
                                            res.compiler ? res.compiler->err : "",
                                            res.compiler && res.compiler->truncated});
                    if (test_code != 0 && code == 0) {
                        code = test_code;
                        check_fail_diag = "PKG0010";
                        check_fail_msg = "test check failed: " + file.filename().string();
                        if (report.json && res.compiler) {
                            report.compiler = std::move(res.compiler);
                        }
                    }
                }
            }
        }
        if (run_conventions(*report.graph, code)) {
            return code;
        }
        report.emit(code, check_fail_diag, check_fail_msg);
        return code;
    } catch (const cp::Error& error) {
        report.emit(1, error.code, error.what());
        return 1;
    } catch (const std::exception& error) {
        report.emit(1, "PKG0002", error.what());
        return 1;
    } catch (...) {
        report.emit(1, "PKG0002", "unexpected project-tool failure");
        return 1;
    }
}

int main(int argc, char** argv) {
    try {
        crux::set_invoked_program(argc > 0 ? argv[0] : "");
        driver_start = std::chrono::steady_clock::now();
        crux::tune_process();
        cp::cleanup_stale_upgrade_files();
        // `crux fmt` parses in process: run every command on the frontend stack (stack.hpp).
        return crux::run_on_frontend_stack([&] { return run_project(argc, argv); });
    } catch (const std::exception& error) {
        const std::string_view brand = crux::invoked_brand_cli();
        std::fprintf(stderr, "%.*s: fatal error: %s\n", static_cast<int>(brand.size()),
                     brand.empty() ? "" : brand.data(), error.what());
    } catch (...) {
        const std::string_view brand = crux::invoked_brand_cli();
        std::fprintf(stderr, "%.*s: unknown fatal error\n", static_cast<int>(brand.size()),
                     brand.empty() ? "" : brand.data());
    }
    return 1;
}
