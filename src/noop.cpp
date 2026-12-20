#include "noop.hpp"

#include "base/concurrency/worker_limits.h"
#include "base/concurrency/worker_pool.h"
#include "config.hpp"
#include "native_tools.hpp"
#include "platform/environment.h"
#include "platform/file_lock.h"
#include "platform/files.h"
#include "platform/o1_pipeline.h"
#include "support/json_escape/JsonEscape.hpp"
#include "source/filesystem_probe.h"
#include "source/package_plan.h"
#include "source/source_file.h"
#include "base/digest.h"
#include "cache/input_manifest.h"
#include "cache/manifest.h"
#include "cache/products.h"
#include "cache/stat_index.h"
#include "base/hash.h"
#include "platform/file_stat.h"
#include "support/fingerprint.h"
#include "cache/key_file.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdlib>
#include <exception>
#include <expected>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
// clang-format off
#include <windows.h>
#include <psapi.h>
// clang-format on
#else
#include <cstdio>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace crux {
void Counters::count_ir(const std::string& ir) {
    bool body = false;
    for (size_t at = 0; at < ir.size();) {
        auto end = ir.find('\n', at);
        if (end == std::string::npos) {
            end = ir.size();
        }
        const std::string_view line(ir.data() + at, end - at);
        if (line.starts_with("define ")) {
            ++functions_lowered;
            body = true;
        } else if (line == "}") {
            body = false;
        } else if (body && line.starts_with("  ") && !line.starts_with("  ;")) {
            ++ir_instructions;
        }
        at = end + 1;
    }
}

std::string Counters::explain_objects() const {
    return "[cache] object_bytes_reused=" + std::to_string(object_bytes_reused) +
           " object_digest_hits=" + std::to_string(object_digest_hits) +
           " object_bytes_streamed=" + std::to_string(object_bytes_streamed) + '\n';
}

ProcessMemorySample sample_process_memory() {
    ProcessMemorySample sample;
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc{};
    if (::GetProcessMemoryInfo(::GetCurrentProcess(), &pmc, sizeof(pmc))) {
        sample.peak_rss_bytes = static_cast<uint64_t>(pmc.PeakWorkingSetSize);
        sample.working_set_bytes = static_cast<uint64_t>(pmc.WorkingSetSize);
    }
#else
#ifdef __linux__
    if (std::FILE* statm = std::fopen("/proc/self/statm", "r")) {
        unsigned long long size_pages = 0;
        unsigned long long resident_pages = 0;
        if (std::fscanf(statm, "%llu %llu", &size_pages, &resident_pages) == 2) {
            const long page_size = ::sysconf(_SC_PAGESIZE);
            if (page_size > 0) {
                sample.working_set_bytes =
                    static_cast<uint64_t>(resident_pages) * static_cast<uint64_t>(page_size);
            }
        }
        std::fclose(statm);
    }
#endif
    struct rusage ru{};
    if (::getrusage(RUSAGE_SELF, &ru) == 0 && ru.ru_maxrss > 0) {
#ifdef __APPLE__
        sample.peak_rss_bytes = static_cast<uint64_t>(ru.ru_maxrss);
#else
        sample.peak_rss_bytes = static_cast<uint64_t>(ru.ru_maxrss) * 1024ULL;
#endif
    }
    if (sample.working_set_bytes == 0) {
        sample.working_set_bytes = sample.peak_rss_bytes;
    }
#endif
    if (sample.peak_rss_bytes < sample.working_set_bytes) {
        sample.peak_rss_bytes = sample.working_set_bytes;
    }
    return sample;
}

std::string Timings::json(bool llvm_loaded) const {
    std::ostringstream out;
    const double total =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - origin)
            .count();
    double timed = 0;
    out << "{\"schema_version\":\"0.2\",\"cache_hit\":" << (hit ? "true" : "false")
        << ",\"llvm_loaded\":" << (llvm_loaded ? "true" : "false") << ",\"milliseconds\":{";
    size_t i = 0;
    std::string nested;
    for (const auto& [name, ms] : stages) {
        out << (i++ ? "," : "") << Agni::Support::JsonString(name) << ':' << ms;
        if (nested_stage(name)) {
            // Listed so readers sum the top-level stages without copying nested_stage().
            nested += (nested.empty() ? "" : ",") + Agni::Support::JsonString(name);
        } else {
            timed += ms;
        }
    }
    const auto& c = counters;
    out << "},\"nested_stages\":[" << nested << "],\"total_ms\":" << total
        << ",\"untimed_ms\":" << std::max(0.0, total - timed)
        << ",\"counters\":{\"functions_lowered\":" << c.functions_lowered
        << ",\"ir_instructions\":" << c.ir_instructions << ",\"cgus_built\":" << c.cgus_built
        << ",\"cgus_reused\":" << c.cgus_reused << ",\"processes_spawned\":" << c.processes_spawned
        << ",\"bytes_hashed\":" << c.bytes_hashed << ",\"borrow_work\":" << c.borrow_work
        << ",\"instances\":" << c.instances << ",\"modules_checked\":" << c.modules_checked
        << ",\"object_bytes_reused\":" << c.object_bytes_reused
        << ",\"object_digest_hits\":" << c.object_digest_hits
        << ",\"object_bytes_streamed\":" << c.object_bytes_streamed
        << ",\"link_input_bytes\":" << c.link_input_bytes
        << ",\"units_summarized\":" << c.units_summarized
        << ",\"units_tainted\":" << c.units_tainted << ",\"fns_tainted\":" << c.fns_tainted
        << ",\"bodies_unparsed\":" << c.bodies_unparsed
        << ",\"instances_placed\":" << c.instances_placed << ",\"fast_cgus\":" << c.fast_cgus
        << ",\"llvm_cgus\":" << c.llvm_cgus << ",\"std_snapshot_hit\":" << c.std_snapshot_hit
        << ",\"daemon_program_hit\":" << c.daemon_program_hit
        << ",\"instance_verdict_hits\":" << c.instance_verdict_hits
        << ",\"instance_verdict_misses\":" << c.instance_verdict_misses
        << ",\"split_surface_cutoffs\":" << c.split_surface_cutoffs
        << ",\"split_surface_invalidations\":" << c.split_surface_invalidations
        << ",\"summary_view_edges\":" << c.summary_view_edges
        << ",\"parallel_body_tasks\":" << c.parallel_body_tasks
        << ",\"parallel_body_workers\":" << c.parallel_body_workers
        << ",\"parallel_body_fallbacks\":" << c.parallel_body_fallbacks
        << ",\"pkg_snapshot_hits\":" << c.pkg_snapshot_hits
        << ",\"pkg_snapshot_misses\":" << c.pkg_snapshot_misses
        << ",\"pkg_snapshot_hydrated_modules\":" << c.pkg_snapshot_hydrated_modules;
    const auto write_work = [&](std::string_view name, uint64_t OriginWork::* field) {
        const auto user = c.work.user.*field;
        const auto standard = c.work.standard.*field;
        out << ",\"" << name << "\":" << user + standard << ",\"user_" << name << "\":" << user
            << ",\"std_" << name << "\":" << standard;
    };
    write_work("bodies_checked", &OriginWork::bodies_checked);
    write_work("borrow_runs", &OriginWork::borrow_runs);
    write_work("instances_requested", &OriginWork::instances_requested);
    write_work("instances_created", &OriginWork::instances_created);
    write_work("partition_keys_recomputed", &OriginWork::partition_keys_recomputed);
    const auto mem = sample_process_memory();
    out << "},\"summary\":" << (summary_json.empty() ? "{}" : summary_json)
        << ",\"memory\":{\"peak_rss_bytes\":" << mem.peak_rss_bytes
        << ",\"working_set_bytes\":" << mem.working_set_bytes << "}}\n";
    return out.str();
}

bool Timings::nested_stage(const std::string& name) {
    return name.find('.') != std::string::npos || name == "llvm_ir" ||
           name == "object_generation" || name == "llvm_passes" || name == "llvm_mc_emit" ||
           name == "fast_x64" || name == "sink_check" || name == "summary_write";
}

std::string Timings::driver_origin(std::chrono::steady_clock::time_point start) {
    const auto now = std::chrono::steady_clock::now();
    const auto ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count();
    return std::to_string(ns) + ':' +
           std::to_string(std::chrono::duration<double, std::milli>(now - start).count());
}

void Timings::adopt_driver_origin() {
    const auto value = TryEnvironmentValue("AGNI_INTERNAL_TIMINGS_ORIGIN");
    if (!value || !*value) {
        return;
    }
    // The origin is for this compiler request only: drop it so linkers / tools it spawns never
    // inherit it.
#ifdef _WIN32
    _putenv_s("AGNI_INTERNAL_TIMINGS_ORIGIN", ""); // an empty value removes it
#else
    ::unsetenv("AGNI_INTERNAL_TIMINGS_ORIGIN");
#endif
    // steady_clock is one system-wide monotonic clock on both hosts (QPC, CLOCK_MONOTONIC), so a
    // parent's reading is comparable here. Malformed or future values are ignored.
    const auto colon = (*value)->find(':');
    if (colon == std::string::npos) {
        return;
    }
    // A hand-set bad value only loses the driver split.
    const std::string& text = **value;
    long long ns = 0;
    double driver_ms = 0;
    const char* const begin = text.c_str();
    const char* const end = begin + text.size();
    const auto parsed_ns = std::from_chars(begin, begin + colon, ns);
    const auto parsed_ms = std::from_chars(begin + colon + 1, end, driver_ms);
    if (parsed_ns.ec != std::errc() || parsed_ns.ptr != begin + colon ||
        parsed_ms.ec != std::errc() || parsed_ms.ptr != end) {
        return;
    }
    const std::chrono::steady_clock::time_point start{
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::nanoseconds(ns))};
    if (start > origin || driver_ms < 0) {
        return;
    }
    origin = start;
    stages["driver"] += driver_ms;
}

NoopToolchain noop_toolchain(const fs::path& compiler, std::string_view build_id) {
    NoopToolchain result;
    result.build_id = build_id;
    const auto missing = TryEnvironmentValue("AGNI_INTERNAL_MISSING_TOOL").value_or(std::nullopt);
    // Code generation runs in process (fast-builds P1b 11a): the configured LLVM library is the
    // code generator. Its path, size and mtime identify it without loading it (a cache hit never
    // maps LLVM, D19), so the key names the configured version, not LLVMGetVersion; a loaded
    // library of another major version fails on first use.
    const fs::path llvm_library = native_tools::library(false);
    std::error_code unreadable;
    const auto llvm_size = fs::file_size(llvm_library, unreadable);
    const auto llvm_time =
        unreadable ? fs::file_time_type{} : fs::last_write_time(llvm_library, unreadable);
    result.llvm_missing = static_cast<bool>(unreadable) || missing == "llvm";
    result.llvm = std::string(CRUX_LLVM_VERSION) + "\n" + llvm_library.string() + "\n" +
                  std::to_string(llvm_size) + "\n" +
                  std::to_string(llvm_time.time_since_epoch().count());
    std::string environment;
    for (const auto* name :
         {"CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH", "COMPILER_PATH",
          "GCC_EXEC_PREFIX", "LIBRARY_PATH", "LIB", "LIBPATH", "INCLUDE", "CL", "_CL_",
          // lld-link reads extra options from these, like cl.exe from CL / _CL_.
          "LINK", "_LINK_"}) {
        auto value = TryEnvironmentValue(name).value_or(std::nullopt);
        environment += std::string(name) + '=' + (value ? fingerprint(*value) : "unset") + '\n';
    }
    const auto linker = native_tools::linker();
    const auto clang = native_tools::clang();
    const auto archive = native_tools::archiver();
    environment += "clang=" + native_tools::identity(clang) + "\n";
    environment += "archive=" + native_tools::identity(archive) + "\n";
    environment += native_tools::use_captured_sdk() ? "sdk=captured\n" : "sdk=host\n";
#ifdef _WIN32
    if (!native_tools::use_captured_sdk() &&
        TryEnvironmentValue("LIB").value_or(std::nullopt).value_or("").empty()) {
        for (const auto& path : native_tools::installed_windows_sdk().libraries) {
            environment += "host-lib=" + path.string() + "\n";
        }
    }
#endif
    result.environment = fingerprint(environment);
    result.linker_missing = linker.empty() || missing == "linker" ||
                            (!native_tools::use_captured_sdk() && clang.empty());
    if (!result.linker_missing) {
        result.linker = native_tools::identity(linker);
    }
    // Keep the resolved executable metadata as well as its verified build ID.
    // The resolved file: a symlinked Agni executable retargeted to another build must not keep the
    // old identity just because the link path stayed.
    std::error_code compiler_error;
    auto path = fs::canonical(compiler, compiler_error);
    if (compiler_error) {
        compiler_error.clear();
        path = fs::absolute(compiler, compiler_error).lexically_normal();
    }
    const auto size = compiler_error ? 0 : fs::file_size(path, compiler_error);
    const auto time =
        compiler_error ? fs::file_time_type{} : fs::last_write_time(path, compiler_error);
    if (!compiler_error) {
        result.compiler = path.string() + '\n' + std::to_string(size) + '\n' +
                          std::to_string(time.time_since_epoch().count());
    }
    return result;
}

std::string NoopToolchain::identity() const {
    return "crux-noop-toolchain-2\nbuild_id=" + build_id + "\nllvm=" + llvm +
           "\ncompiler=" + compiler + "\nenvironment=" + environment + "\nlinker=" + linker;
}

std::string opt_option(int level) {
    std::string option = "-O" + std::to_string(level);
    if (level == 1) {
        if (auto recipe = O1PipelineOverride(); !recipe.empty()) {
            // A refused recipe never builds (EmitObject: malformed), so its fixed spelling
            // keys nothing a valid recipe could reuse, and no newline reaches a fingerprint.
            option += O1PipelineValid(recipe) ? "[" + recipe + "]" : std::string("[!malformed]");
        }
    }
    return option;
}

fs::path cache_slot(const std::string& source_path, const fs::path& destination,
                    const std::string& option, bool trace, const std::string& sanitize,
                    const std::string& lto) {
    // H1.5 (D509): a sanitizer set gets its own slot; off keeps the slot name it always had.
    // R10.3: `--lto=thin` gets its own slot and ThinLTO cache dir.
    return fs::path("cache") /
           fingerprint("crux-cache-5\n" + source_path + '\n' + destination.string() + '\n' +
                       option + "\ntrace=" + (trace ? "1" : "0") +
                       (sanitize.empty() ? std::string() : "\nsanitize=" + sanitize) +
                       (lto.empty() ? std::string() : "\nlto=" + lto));
}

// The default cache root is relative to the working directory, possibly an untrusted checkout
// that ships `.crux` (or anything below it) as a link: staging is emptied with remove_all and
// artifacts are renamed into the slot, so a link anywhere on the way would delete or write
// outside the tree, and a linked slot would be read as a cache. Refuse before anything is
// created, read or removed there. A relative root is checked from its first component; an
// absolute (user-chosen) root from its own last component. The slot's ir/ directory
// (--emit-llvm, D35) and the object store `objects/` (D40) are written through the same way.
namespace {
std::expected<void, std::string> try_check_cache_links(const fs::path& cache_root,
                                                       const fs::path& slot) {
    for (const auto& leaf :
         {slot / "staging", slot / "ir", slot / "thinlto-cache", slot / "dev-deps-sidecar",
          fs::path("objects"), fs::path("bundles"), fs::path("dev-deps"),
          fs::path("embedded-runtime"), fs::path("stat-index.v1")}) {
        auto root = cache_root.lexically_normal();
        if (!root.has_filename() && root.has_relative_path()) {
            root = root.parent_path(); // "dir/" -> "dir"
        }
        std::expected<void, std::string> ok;
        if (root.is_relative()) {
            ok = TryRequireNoLinks({}, root / leaf, "cache directory");
        } else if (root.has_relative_path()) {
            ok = TryRequireNoLinks(root.parent_path(), root.filename() / leaf, "cache directory");
        } else {
            ok = TryRequireNoLinks(root, leaf, "cache directory");
        }
        if (!ok) {
            return ok;
        }
    }
    return {};
}
} // namespace
void check_cache_links(const fs::path& cache_root, const fs::path& slot) {
    for (const auto& leaf :
         {slot / "staging", slot / "ir", slot / "thinlto-cache", slot / "dev-deps-sidecar",
          fs::path("objects"), fs::path("bundles"), fs::path("dev-deps"),
          fs::path("embedded-runtime"), fs::path("stat-index.v1")}) {
        auto root = cache_root.lexically_normal();
        if (!root.has_filename() && root.has_relative_path()) {
            root = root.parent_path(); // "dir/" -> "dir"
        }
        std::expected<void, std::string> res;
        if (root.is_relative()) {
            res = TryRequireNoLinks({}, root / leaf, "cache directory");
        } else if (root.has_relative_path()) {
            res = TryRequireNoLinks(root.parent_path(), root.filename() / leaf, "cache directory");
        } else {
            res = TryRequireNoLinks(root, leaf, "cache directory");
        }
        if (!res) {
            throw std::runtime_error(res.error());
        }
    }
}

// Everything outside the sources that shapes the build: toolchain (compiler, LLVM, environment,
// linker), target, options, the source plan as resolved, roots.
namespace {
std::optional<std::vector<std::string>> build_noop_context_fields(
    const NoopRequest& request, StatIndex* stat_index, std::error_code* out_ec) {
    const auto& output = request.requested_output;
    auto abs_path = [&](const fs::path& p) {
        return out_ec ? fs::absolute(p, *out_ec) : fs::absolute(p);
    };
    const auto module_root_abs = abs_path(request.module_root);
    if (out_ec && *out_ec) {
        return std::nullopt;
    }
    const auto cwd =
        output.empty() ? (out_ec ? fs::current_path(*out_ec) : fs::current_path()) : fs::path();
    if (out_ec && *out_ec) {
        return std::nullopt;
    }
    const auto cache_root_abs = abs_path(request.cache_root);
    if (out_ec && *out_ec) {
        return std::nullopt;
    }
    // crux-input-3 (H1.3a): + debug level + remap pairs, so a build of one level never takes
    // the executable another level recorded. crux-input-4 (H5.3a slice 2): + `conditions=`
    // (CGU keys stopped carrying the profile / feature key; the plan identity carries it).
    // crux-input-5 (VG G3a): + link_archives + link_cpp.
    std::vector<std::string> fields{"crux-input-5",
                                    "conditions=" + request.conditions,
                                    "debug=" + request.debug,
                                    request.remap,
                                    request.toolchain.identity(),
                                    request.target->llvm_triple,
                                    target_description_json(*request.target),
                                    request.option,
                                    request.trace ? "trace" : "",
                                    "borrow-work-scale=" +
                                        std::to_string(request.borrow_work_scale),
                                    request.source_path,
                                    module_root_abs.lexically_normal().string(),
                                    output.string(),
                                    output.empty() ? cwd.string() : std::string(),
                                    cache_root_abs.lexically_normal().string()};
    for (const auto* name :
         {"AGNI_INTERNAL_SOURCE_LIMIT", "AGNI_INTERNAL_METADATA_LIMIT", "AGNI_INTERNAL_EMBED_LIMIT",
          "AGNI_INTERNAL_LINK_RSP_THRESHOLD", "AGNI_INTERNAL_MANIFEST_ENTRY_LIMIT",
          // The frontend stack (stack.hpp): a smaller one may fail a build that passed.
          "AGNI_INTERNAL_STACK_SIZE", "AGNI_INTERNAL_STACK_THREAD"}) {
        fields.push_back(TryEnvironmentValue(name).value_or(std::nullopt).value_or("\x01unset"));
    }
    if (!request.sanitize.empty()) {
        // H1.5 (D509): appended only when set, so sanitize-off manifests stay valid.
        fields.push_back("sanitize=" + request.sanitize);
    }
    if (!request.unsafe_checks.empty()) {
        // H2.4a (D581): appended only when not the default, so existing manifests stay valid.
        fields.push_back("unsafe-checks=" + request.unsafe_checks);
    }
    // D-C37: the test-only vendored metadata / root overrides change the link; appended only
    // when set, so manifests written without them stay valid.
    for (const char* name : {"AGNI_INTERNAL_VENDOR_LINKS", "AGNI_INTERNAL_VENDOR_ROOT"}) {
        if (const auto value = TryEnvironmentValue(name).value_or(std::nullopt);
            value && !value->empty()) {
            fields.push_back(std::string(name) + "=" + *value);
        }
    }
    for (const auto& archive : request.link_archives) {
        std::error_code ec;
        const auto abs = fs::weakly_canonical(fs::path(archive), ec);
        std::string digest = "missing";
        if (!ec && fs::is_regular_file(abs, ec)) {
            if (stat_index) {
                digest = stat_index->RawFingerprintOf(abs).value_or("missing");
            } else {
                digest = try_file_fingerprint(abs).value_or("missing");
            }
        }
        fields.push_back(std::string("archive=").append(archive).append(":").append(digest));
    }
    if (request.link_cpp) {
        fields.push_back("cpp=1");
    }
    if (!request.lto.empty()) {
        fields.push_back("lto=" + request.lto);
    }
    if (!request.backend.empty()) {
        fields.push_back("backend=" + request.backend);
    }
    if (request.dev_shared_deps) {
        fields.push_back("dev-shared-deps=1");
    }
    if (const auto* plan = request.source_plan) {
        fields.push_back(plan->identity);
        fields.push_back(plan->entry_package);
        for (const auto& [id, package] : plan->packages) {
            fields.push_back(id);
            fields.push_back(package.root.string());
            fields.push_back(package.source_root.string());
            fields.push_back(package.entry.string());
            fields.push_back(package.label);
            for (const auto& [alias, target_id] : package.dependencies) {
                std::string dependency = alias;
                dependency += '=';
                dependency += target_id;
                fields.push_back(std::move(dependency));
            }
            fields.push_back("\x01end");
        }
    } else {
        fields.push_back("\x01no plan");
    }
    return fields;
}

std::optional<fs::path> try_noop_manifest_file(const NoopRequest& request) {
    std::error_code ec;
    auto path = fs::absolute(request.cache_root /
                                 cache_slot(request.source_path, request.requested_output,
                                            request.option, request.trace, request.sanitize,
                                            request.lto) /
                                 "input-manifest",
                             ec);
    if (ec) {
        return std::nullopt;
    }
    return path;
}
} // namespace

std::vector<std::string> noop_context_fields(const NoopRequest& request, StatIndex* stat_index) {
    return *build_noop_context_fields(request, stat_index, nullptr);
}

fs::path noop_manifest_file(const NoopRequest& request) {
    return fs::absolute(request.cache_root /
                        cache_slot(request.source_path, request.requested_output, request.option,
                                   request.trace, request.sanitize, request.lto) /
                        "input-manifest");
}

bool debug_pdb_missing(const TargetDescription& target, const std::string& debug,
                       const fs::path& output) {
    if (debug == "none" || std::string_view(target.os) != "windows") {
        return false;
    }
    auto pdb = output;
    pdb.replace_extension(".pdb");
    std::error_code ignored;
    return !fs::is_regular_file(pdb, ignored);
}

std::string library_key(const std::string& kind, const std::string& header) {
    return "library=" + kind + (header.empty() ? "" : " header=" + header);
}

bool library_products_missing(const TargetDescription& target, const std::string& library,
                              const std::string& header, const std::string& debug,
                              const fs::path& output) {
    if (!header.empty()) {
        std::error_code ignored;
        if (!fs::is_regular_file(header, ignored)) {
            return true;
        }
    }
    if (library == "static") {
        return false;
    }
    if ((library == "shared" || library == "reloadable") &&
        std::string_view(target.os) == "windows") {
        auto implib = output;
        implib.replace_extension(".lib");
        std::error_code ignored;
        if (!fs::is_regular_file(implib, ignored)) {
            return true;
        }
    }
    if (library == "reloadable") {
        std::error_code ignored;
        return !fs::is_regular_file(fs::path(output.string() + ".reload"), ignored);
    }
    return debug_pdb_missing(target, debug, output);
}

bool sanitize_key_has_address(std::string_view sanitize) {
    // The key starts with the raw set (`address,fuzzer`), then ` `-separated parts (`target=`,
    // `test`, `libs=a,b`, ...) whose names are user text: only the set's own members count.
    // With no set the first part is one of those (`libs=x,address`), never a set: a set
    // spelling is lowercase letters and commas only.
    auto set = sanitize.substr(0, sanitize.find(' '));
    if (set.find_first_not_of("abcdefghijklmnopqrstuvwxyz,") != std::string_view::npos) {
        return false;
    }
    while (!set.empty()) {
        const auto comma = set.find(',');
        if (set.substr(0, comma) == "address") {
            return true;
        }
        set = comma == std::string_view::npos ? std::string_view() : set.substr(comma + 1);
    }
    return false;
}

bool sanitizer_runtime_missing(const TargetDescription& target, const std::string& sanitize,
                               const fs::path& output) {
    if (!sanitize_key_has_address(sanitize) || std::string_view(target.os) != "windows") {
        return false;
    }
    const auto configured = native_tools::runtime_file(CRUX_ASAN_DLL);
    std::error_code error;
    const auto copy = output.parent_path() / configured.filename();
    const auto size = fs::file_size(copy, error);
    if (error || !fs::is_regular_file(copy, error)) {
        return true;
    }
    const auto expected = fs::file_size(configured, error);
    return error || size != expected;
}

const std::vector<std::string_view>& sanitizer_names() {
    static const std::vector<std::string_view> names = {"address", "fuzzer", "address,fuzzer",
                                                        "thread"};
    return names;
}

std::string sanitizer_choices(bool with_none, bool quote) {
    std::vector<std::string_view> names;
    if (with_none) {
        names.push_back("none");
    }
    names.insert(names.end(), sanitizer_names().begin(), sanitizer_names().end());
    std::string text;
    for (size_t i = 0; i < names.size(); ++i) {
        text += i == 0 ? "" : i + 1 == names.size() ? " or " : ", ";
        text += quote ? "\"" + std::string(names[i]) + "\"" : std::string(names[i]);
    }
    return text;
}

std::optional<std::string> sanitizer_set(std::string_view spelling) {
    if (spelling == "fuzzer,address") {
        return std::string("address,fuzzer");
    }
    for (const auto name : sanitizer_names()) {
        if (spelling == name) {
            return std::string(spelling);
        }
    }
    return std::nullopt;
}

std::vector<std::string> buildable_sanitizers(const TargetDescription& target) {
    static const char* const address[] = {CRUX_LINK_ASAN_ARGUMENTS nullptr};
    static const char* const fuzzer[] = {CRUX_LINK_FUZZER_ARGUMENTS nullptr};
    static const char* const both[] = {CRUX_LINK_ASAN_FUZZER_ARGUMENTS nullptr};
    static const char* const thread[] = {CRUX_LINK_TSAN_ARGUMENTS nullptr};
    const std::string_view os = target.os;
    // The link lines are the host's: a target this host cannot build natively has none.
    // Windows ASan sets also need the runtime DLL (D510); Linux links static runtimes (D512).
    std::vector<std::string> sets;
    if (!native_target_available(target) || (os != "windows" && os != "linux")) {
        return sets;
    }
    const bool dll = os != "windows" || !native_tools::runtime_file(CRUX_ASAN_DLL).empty();
    if (native_tools::sanitizer_available(address) && dll) {
        sets.emplace_back("address");
    }
    if (native_tools::sanitizer_available(fuzzer)) {
        sets.emplace_back("fuzzer");
    }
    if (native_tools::sanitizer_available(both) && dll) {
        sets.emplace_back("address,fuzzer");
    }
    // R8.2 (D-R8.11): TSan only on Linux (static runtime archive, like ASan's D512).
    if (native_tools::sanitizer_available(thread) && os == "linux") {
        sets.emplace_back("thread");
    }
    return sets;
}

std::string sanitizers_json(const TargetDescription& target) {
    std::string json = "[";
    for (const auto& set : buildable_sanitizers(target)) {
        json += (json.size() > 1 ? "," : "") + Agni::Support::JsonString(set);
    }
    return json + "]";
}

std::string backend_from_environment() {
    auto value = TryAgniEnv("BACKEND").value_or(std::nullopt);
    return value && !value->empty() ? *value : std::string("auto");
}

bool dev_shared_deps_from_environment() {
    const auto value = TryAgniEnv("DEV_SHARED_DEPS").value_or(std::nullopt).value_or("");
    if (value.empty() || value == "0") {
        return false;
    }
    std::string lower;
    lower.reserve(value.size());
    for (const char c : value) {
        const auto u = static_cast<unsigned char>(c);
        lower.push_back((u >= 'A' && u <= 'Z') ? static_cast<char>(u + ('a' - 'A'))
                                               : static_cast<char>(u));
    }
    return lower == "1" || lower == "on" || lower == "true";
}

bool shared_link_configured() {
    static const char* const captured[] = {CRUX_LINK_SHARED_ARGUMENTS nullptr};
    return captured[0] != nullptr;
}

bool resolve_dev_shared_deps(std::optional<bool> cli_flag, int opt_level,
                             std::string_view library_kind, std::string_view sanitize,
                             bool no_incremental, bool verify_incremental,
                             const TargetDescription& target) {
    if (!shared_link_configured() || opt_level != 0 || !library_kind.empty() || !sanitize.empty() ||
        no_incremental || incremental_disabled_by_environment() || verify_incremental) {
        return false;
    }
    if (TryEnvironmentValue("AGNI_INTERNAL_VERIFY_INCREMENTAL").value_or(std::nullopt) ==
            std::optional<std::string>("1") ||
        TryEnvironmentValue("AGNI_INTERNAL_DISABLE_DEV_SHARED_DEPS").value_or(std::nullopt) ==
            std::optional<std::string>("1")) {
        return false;
    }
    const std::string_view os(target.os);
    if (os != "windows" && os != "linux") {
        return false;
    }
    return cli_flag.value_or(dev_shared_deps_from_environment());
}

namespace {
constexpr std::string_view sidecar_header = "crux-dev-deps-sidecar-1\n";
constexpr std::size_t sidecar_max_bytes = 512;
constexpr std::uint64_t sidecar_max_runtime_bytes = std::uint64_t{256} << 20U;

Digest sidecar_mac(const Digest& secret, std::string_view body) {
    Hasher h(secret);
    h.Update("crux-dev-deps-sidecar-mac-1\n");
    h.Update(body);
    return h.GetDigest();
}

std::optional<Digest> parse_sidecar_hex64(std::string_view text) {
    if (text.size() != kHashSize * 2U) {
        return std::nullopt;
    }
    Digest out{};
    for (std::size_t i = 0; i < kHashSize; ++i) {
        auto nib = [](char c) -> int {
            if (c >= '0' && c <= '9') {
                return c - '0';
            }
            if (c >= 'a' && c <= 'f') {
                return 10 + (c - 'a');
            }
            return -1;
        };
        const int hi = nib(text[2U * i]);
        const int lo = nib(text[2U * i + 1U]);
        if (hi < 0 || lo < 0) {
            return std::nullopt;
        }
        out[i] = static_cast<unsigned char>((hi << 4) | lo);
    }
    return out;
}

bool valid_sidecar_filename(std::string_view name) {
    if (name.empty() || name.size() > 128 || name == "." || name == "..") {
        return false;
    }
    for (const char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (u <= 0x20U || u >= 0x7FU || c == '/' || c == '\\' || c == ':') {
            return false;
        }
    }
    return true;
}
} // namespace

std::string format_dev_deps_sidecar(const Digest& secret, std::string_view filename,
                                    const FileDigest& digest) {
    const std::string body = "file " + std::string(filename) + "\nsize " +
                             std::to_string(digest.size) + "\nproduct " + ToHex(digest.digest) +
                             '\n';
    return std::string(sidecar_header) + "mac " + ToHex(sidecar_mac(secret, body)) + '\n' + body;
}

std::string format_dev_deps_sidecar_none(const Digest& secret) {
    constexpr std::string_view body = "none\n";
    return std::string(sidecar_header) + "mac " + ToHex(sidecar_mac(secret, body)) + '\n' +
           std::string(body);
}

std::optional<DevDepsSidecar> parse_dev_deps_sidecar(const Digest& secret, std::string_view bytes) {
    if (bytes.size() > sidecar_max_bytes || !bytes.starts_with(sidecar_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(sidecar_header.size());
    constexpr std::string_view mac_tag = "mac ";
    constexpr std::size_t hex_len = kHashSize * 2U;
    if (bytes.size() < mac_tag.size() + hex_len + 1U || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + hex_len] != '\n') {
        return std::nullopt;
    }
    const auto recorded_mac = parse_sidecar_hex64(bytes.substr(mac_tag.size(), hex_len));
    if (!recorded_mac) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + hex_len + 1U);
    if (!DigestEqual(*recorded_mac, sidecar_mac(secret, bytes))) {
        return std::nullopt;
    }
    if (bytes == "none\n") {
        return DevDepsSidecar{false, {}, {}};
    }
    auto next_line = [&]() -> std::optional<std::string_view> {
        const auto nl = bytes.find('\n');
        if (nl == std::string_view::npos) {
            return std::nullopt;
        }
        const std::string_view line = bytes.substr(0, nl);
        bytes.remove_prefix(nl + 1U);
        return line;
    };
    const auto l1 = next_line();
    const auto l2 = next_line();
    const auto l3 = next_line();
    if (!l1 || !l2 || !l3 || !bytes.empty()) {
        return std::nullopt;
    }
    if (!l1->starts_with("file ") || !l2->starts_with("size ") || !l3->starts_with("product ")) {
        return std::nullopt;
    }
    const std::string_view fname = l1->substr(5);
    const std::string_view sz_text = l2->substr(5);
    const std::string_view prod_text = l3->substr(8);
    if (!valid_sidecar_filename(fname) || sz_text.empty() || sz_text.size() > 20 ||
        (sz_text.size() > 1 && sz_text[0] == '0')) {
        return std::nullopt;
    }
    std::uint64_t size = 0;
    const auto [ptr, ec] = std::from_chars(sz_text.data(), sz_text.data() + sz_text.size(), size);
    if (ec != std::errc{} || ptr != sz_text.data() + sz_text.size() || size == 0 ||
        size > sidecar_max_runtime_bytes) {
        return std::nullopt;
    }
    const auto prod = parse_sidecar_hex64(prod_text);
    if (!prod) {
        return std::nullopt;
    }
    return DevDepsSidecar{true, std::string(fname), FileDigest{*prod, size}};
}

std::string resolve_backend_key(std::string_view backend, const std::string& option,
                                std::string_view debug, bool sanitized, std::string_view library,
                                const TargetDescription& target, bool emit_llvm) {
    if (backend == "llvm" || option != "-O0" || (debug != "none" && debug != "lines") ||
        sanitized || emit_llvm) {
        return "llvm";
    }
    if (std::string_view(target.arch) != "x86_64") {
        return "llvm";
    }
    const std::string_view os(target.os);
    if (os != "windows" && os != "linux") {
        return "llvm";
    }
    if (library == "shared" || library == "reloadable") {
        return "llvm";
    }
    return "fast";
}

bool incremental_disabled_by_environment() {
    const auto value = TryAgniEnv("NO_INCREMENTAL").value_or(std::nullopt).value_or("");
    return !value.empty() && value != "0";
}

bool noop_allowed(const NoopRequest& request) {
    // Fault-injected builds never use the store (D41), nor this; neither does a build that
    // will fail for a missing LLVM / linker (reported by the slow path), nor one whose compiler
    // cannot be identified. Instance recheck is default-on inside partition() via `.iver` verdict
    // cache; explicit `AGNI_INTERNAL_RECHECK_INSTANCES` `"1"` / `"fault"` forces partition/recheck
    // and disables whole-build noop hits.
    const auto recheck =
        TryEnvironmentValue("AGNI_INTERNAL_RECHECK_INSTANCES").value_or(std::nullopt).value_or("");
    return !TryEnvironmentValue("AGNI_INTERNAL_IR_FAULT").value_or(std::nullopt) &&
           recheck != "1" && recheck != "fault" &&
           !TryEnvironmentValue("AGNI_INTERNAL_IR_FAULT_CGU").value_or(std::nullopt) &&
           !TryEnvironmentValue("AGNI_INTERNAL_CACHE_FAULT").value_or(std::nullopt) &&
           !incremental_disabled_by_environment() && !request.toolchain.llvm_missing &&
           !request.toolchain.linker_missing && !request.toolchain.compiler.empty();
}

namespace {
uint64_t input_file_size_limit(std::string_view path) {
    if (path.ends_with(".agni") || path.ends_with(".THIRD_PARTY_NOTICES.txt")) {
        return source_size_limit();
    }
    if (path.ends_with(".a") || path.ends_with(".lib")) {
        return kObjectSizeLimit;
    }
    if (path.ends_with(".dll") || path.ends_with(".so")) {
        return std::max<uint64_t>(kObjectSizeLimit, uint64_t{256} << 20U);
    }
    return std::min<uint64_t>(kObjectSizeLimit,
                              std::max<uint64_t>(source_size_limit(), embed_size_limit()));
}

std::optional<NoopHit> check(const NoopRequest& request, Timings& timings,
                             std::optional<Digest>& secret_value,
                             std::optional<BoundedRead>& entry_read, std::string* explain) {
    auto note = [&](std::string_view message) {
        if (explain) {
            *explain += "[cache] ";
            *explain += message;
            *explain += '\n';
        }
    };
    auto loaded_secret = LoadOrCreateCacheSecret();
    if (!loaded_secret) {
        note("noop check failed: " + loaded_secret.error());
        return std::nullopt;
    }
    secret_value = *loaded_secret;
    const auto& secret = *secret_value;
    const auto request_slot =
        cache_slot(request.source_path, request.requested_output, request.option, request.trace,
                   request.sanitize, request.lto);
    if (const auto links_ok = try_check_cache_links(request.cache_root, request_slot); !links_ok) {
        note("noop check failed: " + links_ok.error());
        return std::nullopt;
    }
    const auto manifest_path = try_noop_manifest_file(request);
    if (!manifest_path) {
        note("noop check failed: cannot resolve input manifest path");
        return std::nullopt;
    }
    const auto recorded = ReadInputManifest(secret, *manifest_path, InputManifestSizeBound());
    if (!recorded) {
        std::error_code ec;
        note(fs::exists(*manifest_path, ec) && !ec ? "input manifest unreadable or invalid"
                                                   : "no input manifest");
        return std::nullopt;
    }
    std::error_code stat_ec;
    const auto stat_index_path = fs::absolute(request.cache_root / "stat-index.v1", stat_ec);
    if (stat_ec) {
        note("noop check failed: cannot resolve stat index path: " + stat_ec.message());
        return std::nullopt;
    }
    StatIndex stat_index(secret, stat_index_path, StatIndexBypassed());
    struct SaveStatIndex {
        const StatIndex& index;
        ~SaveStatIndex() {
            index.Save();
        }
    } save_stat_index{stat_index};
    std::error_code context_ec;
    const auto context_fields = build_noop_context_fields(request, &stat_index, &context_ec);
    if (!context_fields) {
        note("noop check failed: cannot resolve build context paths");
        return std::nullopt;
    }
    if (!DigestEqual(recorded->context, InputContext(secret, *context_fields))) {
        note("request context changed");
        return std::nullopt;
    }
    const fs::path recorded_output(recorded->output);
    if (request.requested_output.empty()) {
        // The default output (named after the entry module, whose bytes are checked below):
        // refuse a planted link as the slow path does.
        if (const auto build_ok =
                TryRequireNoLinks({}, fs::path(".agni") / "build", "build output directory");
            !build_ok) {
            note("noop check failed: " + build_ok.error());
            return std::nullopt;
        }
    } else if (recorded_output != request.requested_output) {
        note("requested output changed: " + recorded_output.string() + " -> " +
             request.requested_output.string());
        return std::nullopt;
    }
    // Inputs: validate entry source via clean stat-index lookup when available (zero re-hash),
    // otherwise read_bounded once and seed stat-index when outside the racily-clean window.
    const auto& first = recorded->files.front();
    uint64_t entry_streamed = 0;
    bool entry_matched = false;
    std::optional<FileStatMeta> entry_stat_before;
    if (first.path == request.source_path) {
        if (const auto cached_entry = stat_index.CachedProductDigest(
                request.source_path, source_size_limit(), &entry_stat_before)) {
            if (cached_entry->size == first.size &&
                DigestEqual(cached_entry->digest, first.digest)) {
                entry_matched = true;
            }
        }
    }
    if (!entry_matched) {
        entry_read = ReadBounded(request.source_path, source_size_limit());
        if (entry_read->status != BoundedRead::kOk || first.path != request.source_path ||
            first.size != entry_read->text.size() ||
            !DigestEqual(first.digest, ProductDigest(secret, entry_read->text))) {
            note("source/vendor file changed or exceeded limit: " + request.source_path);
            return std::nullopt;
        }
        entry_streamed = entry_read->text.size();
        stat_index.SeedIfClean(request.source_path, entry_stat_before, entry_read->text,
                                 first.digest);
    }
    // The other sources and the probes are independent reads: checked on the worker pool (-j),
    // stopping at the first difference (100k: ~1400 probes, ~200 files).
    const size_t other_files = recorded->files.size() - 1;
    const size_t items = other_files + recorded->probes.size();
    std::atomic<bool> unchanged{true};
    std::atomic<uint64_t> other_bytes_streamed{0};
    std::mutex explain_mu;
    size_t first_mismatch = items;
    std::string mismatch_reason;
    const auto escaped = RunPool(
        request.jobs ? std::min(request.jobs, items) : DefaultWorkers(items), items,
        [&](size_t item) {
            bool equal = false;
            if (item < other_files) {
                const auto& file = recorded->files[item + 1];
                uint64_t file_streamed = 0;
                const auto now = stat_index.ProductDigestOf(
                    file.path, input_file_size_limit(file.path), nullptr, &file_streamed);
                if (file_streamed > 0) {
                    other_bytes_streamed.fetch_add(file_streamed, std::memory_order_relaxed);
                }
                equal = now && now->size == file.size && DigestEqual(now->digest, file.digest);
                if (!equal && explain) {
                    const std::lock_guard<std::mutex> lock(explain_mu);
                    if (item < first_mismatch) {
                        first_mismatch = item;
                        mismatch_reason =
                            "source/vendor file changed or exceeded limit: " + file.path;
                    }
                }
            } else {
                const auto& probe = recorded->probes[item - other_files];
                equal = EvaluateProbe(probe) == probe.result;
                if (!equal && explain) {
                    const std::lock_guard<std::mutex> lock(explain_mu);
                    if (item < first_mismatch) {
                        first_mismatch = item;
                        mismatch_reason = "probe changed: " + probe.path;
                    }
                }
            }
            if (!equal) {
                unchanged = false;
            }
            return equal;
        });
    if (!unchanged || std::any_of(escaped.begin(), escaped.end(),
                                  [](const auto& error) { return error != nullptr; })) {
        if (explain) {
            note(mismatch_reason.empty() ? "input check failed" : mismatch_reason);
        }
        return std::nullopt;
    }
    // The destinations this build would refuse (the slow path reports them). A recorded source
    // is unchanged (checked above), so it can be the timings file only when their sizes match:
    // same_path (several file-system calls) runs for those alone, not per recorded file.
    auto check_side_path = [&](const fs::path& dest, std::string_view label) -> bool {
        if (dest.empty()) {
            return true;
        }
        if (!request.source_plan_path.empty() && SamePath(dest, request.source_plan_path)) {
            note(std::string(label) +
                 " path conflicts with build input or output: " + dest.string());
            return false;
        }
        if (request.source_plan) {
            for (const auto& [id, package] : request.source_plan->packages) {
                (void)id;
                if (!package.entry.empty() && SamePath(dest, package.entry)) {
                    note(std::string(label) +
                         " path conflicts with build input or output: " + dest.string());
                    return false;
                }
            }
        }
        std::error_code absent;
        const auto dest_size = fs::file_size(dest, absent);
        if (!absent) {
            for (const auto& file : recorded->files) {
                if (file.size == dest_size && SamePath(dest, file.path)) {
                    note(std::string(label) +
                         " path conflicts with build input or output: " + dest.string());
                    return false;
                }
            }
        } else {
            std::error_code exists_ec;
            if (fs::exists(dest, exists_ec) || exists_ec) {
                // Not a regular file (a directory, a broken link, or unreadable): let the slow path
                // decide.
                note(std::string(label) + " path is not a regular file: " + dest.string());
                return false;
            }
        }
        if (SamePath(recorded_output, dest)) {
            note(std::string(label) +
                 " path conflicts with build input or output: " + dest.string());
            return false;
        }
        return true;
    };
    if (!check_side_path(request.timings_path, "timings") ||
        !check_side_path(request.emit_deps_path, "emit-deps")) {
        return std::nullopt;
    }
    // Products, under the output lock: the executable and the CGU manifest it was linked under
    // are the ones this manifest vouches for.
    auto output_lock =
        FileLock::TryAcquire(recorded_output.parent_path() /
                             ("." + recorded_output.filename().string() + ".agni-lock"));
    if (!output_lock) {
        note("noop check failed: " + output_lock.error());
        return std::nullopt;
    }
    const auto executable = stat_index.ProductDigestOf(recorded_output, UINT64_MAX);
    if (!executable || !DigestEqual(executable->digest, recorded->executable)) {
        note("output binary modified/missing: " + recorded_output.string());
        return std::nullopt;
    }
    if (library_products_missing(*request.target, request.library, request.header, request.debug,
                                 recorded_output) ||
        sanitizer_runtime_missing(*request.target, request.sanitize, recorded_output)) {
        note("output side product missing for: " + recorded_output.string());
        return std::nullopt;
    }
    const auto slot_now = cache_slot(request.source_path, recorded_output, request.option,
                                     request.trace, request.sanitize, request.lto);
    if (const auto links_ok = try_check_cache_links(request.cache_root, slot_now); !links_ok) {
        note("noop check failed: " + links_ok.error());
        return std::nullopt;
    }
    std::error_code manifest_ec;
    const fs::path cgu_manifest_path =
        fs::absolute(request.cache_root / slot_now / "manifest", manifest_ec);
    if (manifest_ec) {
        note("noop check failed: cannot resolve cgu manifest path: " + manifest_ec.message());
        return std::nullopt;
    }
    const auto cgu_manifest_digest = stat_index.ProductDigestOf(
        cgu_manifest_path, ManifestSizeBound(ManifestReadEntries(recorded->cgu_count)));
    if (!cgu_manifest_digest ||
        !DigestEqual(cgu_manifest_digest->digest, recorded->cgu_manifest)) {
        note("cgu manifest mismatch");
        return std::nullopt;
    }
    // A hit is never an --emit-llvm build (D59): IR an earlier one left describes another build.
    std::error_code stale_ir;
    const auto ir_path = fs::absolute(request.cache_root / slot_now / "ir", stale_ir);
    if (!stale_ir) {
        fs::remove_all(ir_path, stale_ir);
    }
    // Count only source/vendor bytes actually streamed for BLAKE3 validation (stat-index hits
    // read 0 source bytes).
    timings.counters.bytes_hashed +=
        entry_streamed + other_bytes_streamed.load(std::memory_order_relaxed);
    timings.counters.cgus_reused += recorded->cgu_count;
    timings.hit = true;
    note("noop manifest hit (" + std::to_string(recorded->files.size()) + " inputs verified)");
    if (explain) {
        *explain += timings.counters.explain_objects();
    }
    std::vector<std::string> dep_inputs;
    dep_inputs.reserve(recorded->files.size() + request.link_archives.size() + 2);
    const std::string notices_file =
        (recorded_output.parent_path() /
         (recorded_output.filename().string() + ".THIRD_PARTY_NOTICES.txt"))
            .string();
    for (const auto& file : recorded->files) {
        if (file.path != notices_file) {
            dep_inputs.push_back(file.path);
        }
    }
    if (!request.source_plan_path.empty()) {
        std::error_code plan_ec;
        const auto plan_abs = fs::absolute(request.source_plan_path, plan_ec);
        if (plan_ec) {
            note("noop check failed: cannot resolve source plan path: " + plan_ec.message());
            return std::nullopt;
        }
        dep_inputs.push_back(plan_abs.lexically_normal().string());
    }
    for (const auto& archive : request.link_archives) {
        dep_inputs.push_back(archive);
    }
    return NoopHit{recorded_output, recorded->cgu_count, std::move(dep_inputs)};
}
} // namespace

namespace {
std::string escape_depfile_path(std::string_view path, bool is_target) {
    std::string out;
    out.reserve(path.size() + 8);
    size_t backslashes = 0;
    auto flush_bs = [&](size_t mult) {
        for (size_t k = 0; k < backslashes * mult; ++k) {
            out.push_back('\\');
        }
        backslashes = 0;
    };
    for (size_t i = 0; i < path.size(); ++i) {
        const char c = path[i];
        if (c == '\\') {
            ++backslashes;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '#') {
            flush_bs(2);
            out.push_back('\\');
            out.push_back(c);
        } else if (c == ':' && is_target) {
            const bool win_drive =
                (i == 1 && backslashes == 0 &&
                 ((path[0] >= 'a' && path[0] <= 'z') || (path[0] >= 'A' && path[0] <= 'Z')) &&
                 i + 1 < path.size() && (path[i + 1] == '/' || path[i + 1] == '\\'));
            if (win_drive) {
                flush_bs(1);
                out.push_back(':');
            } else {
                flush_bs(2);
                out.push_back('\\');
                out.push_back(':');
            }
        } else if (c == '$') {
            flush_bs(1);
            out.append("$$");
        } else {
            flush_bs(1);
            out.push_back(c);
        }
    }
    flush_bs(2);
    return out;
}
} // namespace

std::string format_depfile(std::string_view target, const std::vector<std::string>& deps) {
    std::string out = escape_depfile_path(target, true);
    out.push_back(':');
    std::vector<std::string_view> seen;
    seen.reserve(deps.size());
    for (const auto& dep : deps) {
        if (dep.empty() || std::find(seen.begin(), seen.end(), dep) != seen.end()) {
            continue;
        }
        seen.push_back(dep);
        out.append(" \\\n  ");
        out.append(escape_depfile_path(dep, false));
    }
    out.push_back('\n');
    return out;
}

std::optional<NoopHit> check_noop(const NoopRequest& request, Timings& timings,
                                  std::optional<Digest>& secret,
                                  std::optional<BoundedRead>& entry_read, std::string* explain) {
    return timings.measure("input_manifest", [&]() -> std::optional<NoopHit> {
        return check(request, timings, secret, entry_read, explain);
    });
}

std::pair<std::string, std::string> noop_hit_report(const NoopRequest& request, bool json,
                                                    const std::string& target,
                                                    const fs::path& output,
                                                    DiagnosticVersion version) {
    // D42: nothing ran, nothing is rewritten (metadata.json untouched, LLVM never loaded);
    // every check passed when the manifest was written and its inputs are equal.
    std::map<std::string, std::string> checks;
    for (const auto* name : {"syntax", "types", "ownership", "code_generation", "link"}) {
        checks[name] = "passed";
    }
    const Source source{request.source_path, "", {}};
    std::ostringstream out, err;
    source.report(json, checks, "build", target, out, err, false, version);
    if (!json) {
        out << "Built " << output.string() << " (cache hit)\n";
    }
    return {out.str(), err.str()};
}
} // namespace crux
