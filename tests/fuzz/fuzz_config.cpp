// Project metadata harness (HX1.7, debt L504): agni.toml, agni.lock, the formatter configuration
// (agni-fmt.toml) and the compiler source plan are all TOML read from a checkout that may be
// untrusted. Every input is fed to each reader in turn:
//   - as agni.toml of a scratch package (no lock): cp::TryResolve(root, unlocked, no prepare);
//   - as agni.lock beside a valid manifest: cp::TryResolve(root, --locked) + TryReadCImportLock;
//   - as an explicit formatter configuration: format_configuration;
//   - as source-plan bytes: read_source_plan (in memory).
// Contract: a refusal is the reader's own named error (cp::Error, FormatError, a source-plan
// diagnostic); anything else escaping (filesystem_error, bad_alloc, toml++ asserts) is a crash.
// An accepted formatter configuration stays inside its documented bounds.
//
// With CRUX_LIBFUZZER this is a libFuzzer target (Linux, scripts/build-linux.sh --fuzz). Without
// it a replay main runs every file of the given directories (ctest fuzz-replay-config over
// tests/fuzz/toml/ and tests/fuzz/config/). `crux-fuzz-config --write-seeds <dir>` writes the
// valid manifest / lock / plan / formatter seeds the scratch package produces.

#include "diagnostics/stop.h"
#include "format/formatter.h"
#include "modules/SourcePlan.hpp"
#include "platform/files.h"
#include "package/c_imports.h"
#include "package/discovery.h"
#include "package/error.h"
#include "package/features.h"
#include "package/resolve.h"
#include "source/source_file.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#if defined(__cpp_exceptions)
#include <exception>
#endif
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>

#ifdef _WIN32
#include <process.h>
#define crux_fuzz_pid _getpid
#else
#include <unistd.h>
#define crux_fuzz_pid getpid
#endif

namespace {
namespace fs = std::filesystem;
namespace cp = crux::project;

[[noreturn]] void fail(const char* stage, const char* what) {
    std::fprintf(stderr, "fuzz_config: %s: %s\n", stage, what);
#ifdef CRUX_LIBFUZZER
    std::abort(); // libFuzzer writes the crash-* reproducer
#else
    std::fflush(stderr);
    std::_Exit(1); // replay: a Windows Debug abort() would open a modal dialog
#endif
}

struct Scratch {
    fs::path base, root;
    fs::path manifest_file, lock_file; // agni.toml / agni.lock (`agni new` names them)
    std::string manifest, lock;
};

// A per-process package (`agni new` shape) with its lock, built once.
const Scratch& scratch() {
    static const Scratch made = [] {
        Scratch result;
        result.base =
            fs::temp_directory_path() / ("crux-fuzz-config-" + std::to_string(crux_fuzz_pid()));
        fs::remove_all(result.base);
        fs::create_directories(result.base);
        result.root = result.base / "app";
        const auto created = cp::TryCreateProject(result.root, false);
        if (!created) {
            fail("scratch", created.error().what());
        }
        result.root = fs::canonical(result.root);
        result.manifest_file = cp::FindManifestFile(result.root).value();
        result.lock_file = cp::LockPath(result.root);
        const auto manifest = crux::TryReadWholeFile(result.manifest_file);
        if (!manifest) {
            fail("scratch", manifest.error().c_str());
        }
        const auto lock = crux::TryReadWholeFile(result.lock_file);
        if (!lock) {
            fail("scratch", lock.error().c_str());
        }
        result.manifest = *manifest;
        result.lock = *lock;
        return result;
    }();
    return made;
}

// Stage refusals (a named project / formatter error): the expected outcome for most inputs.
size_t refusals = 0;

template <class Body> void guarded(const char* stage, const Body& body) {
#if defined(__cpp_exceptions)
    // Wave R6g-final: auto-eliminated under -fno-exceptions
    try {
        body();
    } catch (const cp::Error&) {
        ++refusals;
    } catch (const std::exception& error) {
        fail(stage, error.what());
    } catch (...) {
        fail(stage, "non-standard exception");
    }
#else
    (void)stage;
    body();
#endif
}

void exercise(std::string_view bytes) {
    const auto& s = scratch();
    const auto& manifest = s.manifest_file;
    const auto& lock = s.lock_file;
    // crux.toml, no lock: parse + declaration checks (path dependencies are read, not prepared).
    guarded("manifest", [&] {
        std::error_code ignored;
        fs::remove(lock, ignored);
        if (const auto wrote = crux::TryWriteWholeFile(manifest, bytes); !wrote) {
            fail("manifest", wrote.error().c_str());
        }
        if (!cp::TryResolve(s.root, false, false)) {
            ++refusals;
        }
    });
    // crux.lock beside the valid manifest: every entry validated before anything loads.
    guarded("lock", [&] {
        if (const auto wrote = crux::TryWriteWholeFile(manifest, s.manifest); !wrote) {
            fail("lock", wrote.error().c_str());
        }
        if (const auto wrote = crux::TryWriteWholeFile(lock, bytes); !wrote) {
            fail("lock", wrote.error().c_str());
        }
        if (!cp::TryResolve(s.root, true, false)) {
            ++refusals;
        }
    });
    guarded("c-import lock", [&] {
        if (!cp::TryReadCImportLock(s.root)) {
            ++refusals;
        }
    });
    if (const auto wrote = crux::TryWriteWholeFile(lock, s.lock); !wrote) {
        fail("lock", wrote.error().c_str());
    }
    // Formatter configuration, named explicitly.
    guarded("formatter config", [&] {
        const auto config = s.root / "agni-fmt.toml";
        if (const auto wrote = crux::TryWriteWholeFile(config, bytes); !wrote) {
            fail("formatter config", wrote.error().c_str());
        }
        const auto read = crux::ReadFormatConfiguration(s.root / "src" / "main.agni", config);
        if (!read) {
            ++refusals;
            return;
        }
        const auto& options = read->options;
        if (options.indent_width < 1 || options.indent_width > 16 || options.line_width < 40 ||
            options.line_width > 240) {
            fail("formatter config", "accepted a width outside its bounds");
        }
    });
    // Source plan bytes (crux's in-process no-op check reads them this way, D70).
    guarded("source plan", [&] {
        crux::Source diagnostics{(s.root / "plan.toml").string(), {}, {}};
        const std::string text(bytes);
        if (!crux::try_read_source_plan(diagnostics, s.root / "plan.toml", &text)) {
            // A refusal is one E0005 diagnostic.
            if (diagnostics.diagnostics.size() != 1 || diagnostics.diagnostics[0].code != "E0005") {
                fail("source plan", "refused without its E0005 diagnostic");
            }
            ++refusals;
        }
    });
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    exercise(std::string_view(reinterpret_cast<const char*>(data), size));
    return 0;
}

#ifndef CRUX_LIBFUZZER
namespace {
int write_seeds(const fs::path& directory) {
    const auto& s = scratch();
    fs::create_directories(directory);
    auto write_checked = [](const fs::path& path, std::string_view text) {
        if (const auto wrote = crux::TryWriteWholeFile(path, text); !wrote) {
            fail("write_seeds", wrote.error().c_str());
        }
    };
    write_checked(directory / "seed-manifest", s.manifest);
    write_checked(directory / "seed-lock", s.lock);
    write_checked(directory / "seed-formatter",
                  "indent_width = 4\nline_width = 100\nuse_tabs = false\n");
    // The plan names the scratch root; written relative so the seed holds no host path.
    const auto resolved = cp::TryResolve(s.root, true, false);
    if (!resolved) {
        fail("write_seeds", resolved.error().what());
    }
    const auto rendered = cp::TryRenderSourcePlan(*resolved);
    if (!rendered) {
        fail("write_seeds", rendered.error().what());
    }
    auto plan = *rendered;
    for (auto at = plan.find(s.root.generic_string()); at != std::string::npos;
         at = plan.find(s.root.generic_string())) {
        plan.replace(at, s.root.generic_string().size(), "app");
    }
    write_checked(directory / "seed-plan", plan);
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    size_t files = 0;
#if defined(__cpp_exceptions)
    // Wave R6g-final: auto-eliminated under -fno-exceptions
    try {
#endif
        if (argc == 3 && std::string_view(argv[1]) == "--write-seeds") {
            const int code = write_seeds(argv[2]);
            std::error_code ignored;
            fs::remove_all(scratch().base, ignored);
            return code;
        }
        for (int i = 1; i < argc; ++i) {
            std::error_code ec;
            for (fs::recursive_directory_iterator it(argv[i], ec), end; !ec && it != end;
                 it.increment(ec)) {
                const auto& entry = *it;
                std::error_code file_ec;
                if (!entry.is_regular_file(file_ec)) {
                    continue;
                }
                std::ifstream in(entry.path(), std::ios::binary);
                const std::string text{std::istreambuf_iterator<char>(in), {}};
                exercise(text);
                ++files;
            }
            if (ec) {
                std::fprintf(stderr, "fuzz_config: input %zu escaped: %s\n", files + 1,
                             ec.message().c_str());
                return 1;
            }
        }
        std::error_code ignored;
        fs::remove_all(scratch().base, ignored);
#if defined(__cpp_exceptions)
    } catch (const std::exception& error) {
        std::fprintf(stderr, "fuzz_config: input %zu escaped: %s\n", files + 1, error.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "fuzz_config: input %zu escaped: non-standard exception\n", files + 1);
        return 1;
    }
#endif
    std::printf("fuzz_config: %zu inputs, %zu stage refusals\n", files, refusals);
    return files ? 0 : 1;
}
#endif
