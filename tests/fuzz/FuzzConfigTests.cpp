// Project metadata harness (HX1.7, debt L504): agni.toml, agni.lock, the formatter configuration
// (agni-fmt.toml) and the compiler source plan are all TOML read from a checkout that may be
// untrusted. Every input is fed to each reader in turn:
//   - as agni.toml of a scratch package (no lock): Cp::TryResolve(root, unlocked, no prepare);
//   - as agni.lock beside a valid manifest: Cp::TryResolve(root, --locked) + TryReadCImportLock;
//   - as an explicit formatter configuration: format_configuration;
//   - as source-plan bytes: read_source_plan (in memory).
// Contract: a refusal is the reader's own named error (Cp::Error, FormatError, a source-plan
// diagnostic); anything else escaping (filesystem_error, bad_alloc, toml++ asserts) is a crash.
// An accepted formatter configuration stays inside its documented bounds.
//
// With AGNI_LIBFUZZER this is a libFuzzer target (Linux, scripts/build-linux.sh --fuzz). Without
// it a replay main runs every file of the given directories (ctest fuzz-replay-config over
// tests/fuzz/toml/ and tests/fuzz/config/). `agni-fuzz-config --write-seeds <dir>` writes the
// valid manifest / lock / plan / formatter seeds the scratch package produces.

#include "format/Formatter.hpp"
#include "modules/SourcePlan.hpp"
#include "platform/Files.hpp"
#include "package/CImports.hpp"
#include "package/Discovery.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/Resolve.hpp"
#include "source/SourceFile.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

#ifdef _WIN32
#include <process.h>
#define CRUX_FUZZ_PID _getpid
#else
#include <unistd.h>
#define CRUX_FUZZ_PID getpid
#endif

namespace
{
namespace Fs = std::filesystem;
namespace Cp = Agni::Project;

[[noreturn]]
void Fail(const char* stage, const char* what)
{
    std::fprintf(stderr, "fuzz_config: %s: %s\n", stage, what);
#ifdef AGNI_LIBFUZZER
    std::abort(); // libFuzzer writes the crash-* reproducer
#else
    std::fflush(stderr);
    std::_Exit(1); // replay: a Windows Debug abort() would open a modal dialog
#endif
}

struct Scratch
{
    Fs::path m_Base, m_Root;
    Fs::path m_ManifestFile, m_LockFile; // agni.toml / agni.lock (`agni new` names them)
    std::string m_Manifest, m_Lock;
};

// A per-process package (`agni new` shape) with its lock, built once.
auto Scratch() -> const Scratch&
{
    static const struct Scratch k_Made = []
    {
        struct Scratch result;
        std::error_code ec;
        const auto k_Temp = Fs::temp_directory_path(ec);
        if (ec)
        {
            Fail("scratch", ec.message().c_str());
        }
        result.m_Base = k_Temp / ("agni-fuzz-config-" + std::to_string(CRUX_FUZZ_PID()));
        Fs::remove_all(result.m_Base, ec);
        if (ec)
        {
            Fail("scratch", ec.message().c_str());
        }
        Fs::create_directories(result.m_Base, ec);
        if (ec)
        {
            Fail("scratch", ec.message().c_str());
        }
        result.m_Root = result.m_Base / "app";
        const auto k_Created = Cp::TryCreateProject(result.m_Root, false);
        if (!k_Created)
        {
            Fail("scratch", k_Created.error().what());
        }
        result.m_Root = Fs::canonical(result.m_Root, ec);
        if (ec)
        {
            Fail("scratch", ec.message().c_str());
        }
        const auto k_ManifestFile = Cp::FindManifestFile(result.m_Root);
        if (!k_ManifestFile)
        {
            Fail("scratch", "manifest file not found");
        }
        result.m_ManifestFile = *k_ManifestFile;
        result.m_LockFile = Cp::LockPath(result.m_Root);
        const auto k_Manifest = Agni::TryReadWholeFile(result.m_ManifestFile);
        if (!k_Manifest)
        {
            Fail("scratch", k_Manifest.error().c_str());
        }
        const auto k_Lock = Agni::TryReadWholeFile(result.m_LockFile);
        if (!k_Lock)
        {
            Fail("scratch", k_Lock.error().c_str());
        }
        result.m_Manifest = *k_Manifest;
        result.m_Lock = *k_Lock;
        return result;
    }();
    return k_Made;
}

// Stage refusals (a named project / formatter error): the expected outcome for most inputs.
auto Refusals() -> size_t&
{
    static size_t count = 0;
    return count;
}

template <class Body>
void Guarded(const char* stage, const Body& body)
{
    (void)stage;
    body();
}

void Exercise(std::string_view bytes)
{
    const auto& s = Scratch();
    const auto& manifest = s.m_ManifestFile;
    const auto& lock = s.m_LockFile;
    // crux.toml, no lock: parse + declaration checks (path dependencies are read, not prepared).
    Guarded("manifest",
            [&]
            {
                std::error_code ignored;
                Fs::remove(lock, ignored);
                if (const auto k_Wrote = Agni::TryWriteWholeFile(manifest, bytes); !k_Wrote)
                {
                    Fail("manifest", k_Wrote.error().c_str());
                }
                if (!Cp::TryResolve(s.m_Root, false, false))
                {
                    ++Refusals();
                }
            });
    // crux.lock beside the valid manifest: every entry validated before anything loads.
    Guarded("lock",
            [&]
            {
                if (const auto k_Wrote = Agni::TryWriteWholeFile(manifest, s.m_Manifest); !k_Wrote)
                {
                    Fail("lock", k_Wrote.error().c_str());
                }
                if (const auto k_Wrote = Agni::TryWriteWholeFile(lock, bytes); !k_Wrote)
                {
                    Fail("lock", k_Wrote.error().c_str());
                }
                if (!Cp::TryResolve(s.m_Root, true, false))
                {
                    ++Refusals();
                }
            });
    Guarded("c-import lock",
            [&]
            {
                if (!Cp::TryReadCImportLock(s.m_Root))
                {
                    ++Refusals();
                }
            });
    if (const auto k_Wrote = Agni::TryWriteWholeFile(lock, s.m_Lock); !k_Wrote)
    {
        Fail("lock", k_Wrote.error().c_str());
    }
    // Formatter configuration, named explicitly.
    Guarded("formatter config",
            [&]
            {
                const auto k_Config = s.m_Root / "agni-fmt.toml";
                if (const auto k_Wrote = Agni::TryWriteWholeFile(k_Config, bytes); !k_Wrote)
                {
                    Fail("formatter config", k_Wrote.error().c_str());
                }
                const auto k_Read = Agni::ReadFormatConfiguration(s.m_Root / "src" / "main.agni", k_Config);
                if (!k_Read)
                {
                    ++Refusals();
                    return;
                }
                const auto& options = k_Read->m_Options;
                if (options.m_IndentWidth < 1 || options.m_IndentWidth > 16 || options.m_LineWidth < 40 ||
                    options.m_LineWidth > 240)
                {
                    Fail("formatter config", "accepted a width outside its bounds");
                }
            });
    // Source plan bytes (crux's in-process no-op check reads them this way, D70).
    Guarded("source plan",
            [&]
            {
                Agni::Source diagnostics{(s.m_Root / "plan.toml").string(), {}, {}};
                const std::string k_Text(bytes);
                if (!Agni::TryReadSourcePlan(diagnostics, s.m_Root / "plan.toml", &k_Text))
                {
                    // A refusal is one E0005 diagnostic.
                    if (diagnostics.m_Diagnostics.size() != 1 || diagnostics.m_Diagnostics[0].m_Code != "E0005")
                    {
                        Fail("source plan", "refused without its E0005 diagnostic");
                    }
                    ++Refusals();
                }
            });
}
} // namespace

extern "C" auto LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) -> int
{
    std::string bytes(size, '\0');
    if (size > 0)
    {
        std::memcpy(bytes.data(), data, size);
    }
    Exercise(bytes);
    return 0;
}

#ifndef AGNI_LIBFUZZER
namespace
{
auto WriteSeeds(const Fs::path& directory) -> int
{
    const auto& s = Scratch();
    std::error_code ec;
    Fs::create_directories(directory, ec);
    if (ec)
    {
        Fail("write_seeds", ec.message().c_str());
    }
    const auto k_WriteChecked = [](const Fs::path& path, std::string_view text)
    {
        if (const auto k_Wrote = Agni::TryWriteWholeFile(path, text); !k_Wrote)
        {
            Fail("write_seeds", k_Wrote.error().c_str());
        }
    };
    k_WriteChecked(directory / "seed-manifest", s.m_Manifest);
    k_WriteChecked(directory / "seed-lock", s.m_Lock);
    k_WriteChecked(directory / "seed-formatter", "indent_width = 4\nline_width = 100\nuse_tabs = false\n");
    // The plan names the scratch root; written relative so the seed holds no host path.
    const auto k_Resolved = Cp::TryResolve(s.m_Root, true, false);
    if (!k_Resolved)
    {
        Fail("write_seeds", k_Resolved.error().what());
    }
    const auto k_Rendered = Cp::TryRenderSourcePlan(*k_Resolved);
    if (!k_Rendered)
    {
        Fail("write_seeds", k_Rendered.error().what());
    }
    auto plan = *k_Rendered;
    for (auto at = plan.find(s.m_Root.generic_string()); at != std::string::npos;
         at = plan.find(s.m_Root.generic_string()))
    {
        plan.replace(at, s.m_Root.generic_string().size(), "app");
    }
    k_WriteChecked(directory / "seed-plan", plan);
    return 0;
}
} // namespace

// NOLINTNEXTLINE(misc-const-correctness) -- Standard C++ main signature requires char**.
auto main(int argc, char** argv) -> int
{
    size_t files = 0;
    if (argc == 3 && std::string_view(argv[1]) == "--write-seeds")
    {
        const int k_Code = WriteSeeds(argv[2]);
        std::error_code ignored;
        Fs::remove_all(Scratch().m_Base, ignored);
        return k_Code;
    }
    for (int i = 1; i < argc; ++i)
    {
        std::error_code ec;
        for (Fs::recursive_directory_iterator it(argv[i], ec), end; !ec && it != end; it.increment(ec))
        {
            const auto& entry = *it;
            std::error_code fileEc;
            if (!entry.is_regular_file(fileEc))
            {
                continue;
            }
            const auto k_Text = Agni::TryReadWholeFile(entry.path());
            if (!k_Text)
            {
                std::fprintf(stderr, "fuzz_config: input %zu failed to read %s: %s\n", files + 1,
                             entry.path().string().c_str(), k_Text.error().c_str());
                return 1;
            }
            Exercise(*k_Text);
            ++files;
        }
        if (ec)
        {
            std::fprintf(stderr, "fuzz_config: input %zu escaped: %s\n", files + 1, ec.message().c_str());
            return 1;
        }
    }
    std::error_code ignored;
    Fs::remove_all(Scratch().m_Base, ignored);
    std::printf("fuzz_config: %zu inputs, %zu stage refusals\n", files, Refusals());
    return files ? 0 : 1;
}
#endif
