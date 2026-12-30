#include "cli/ManifestBindings.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "ffi/bind_c/BindC.hpp"
#include "ffi/bind_c/Manifest.hpp"
#include "package/CImports.hpp"
#include "package/CInputs.hpp"
#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "platform/Files.hpp"
#include "support/ToolName.hpp"
#include "Target.hpp"

namespace Agni::Cli
{
namespace
{
namespace Fs = std::filesystem;
namespace Cp = Agni::Project;
// R6a.9e slice 3 (D791): the agni.lock row of one generated (or vendored)
// output: its bind-c manifest (untrusted, bounded reader) names every header
// opened; only inputs under the package root count toward `headers` (SDK /
// system roots differ per machine), `output` = BLAKE3 of the
// `.agni` bytes as read now.
// CI.1: each package-local input is also re-read now (bounded, CRLF folded like
// bind-c): a vendored output is never regenerated, so its manifest digests
// alone would hide a header edited since `bind-c --vendor`. `vendored`: the row
// keeps the manifest digests (what the output was bound from) and `stale` marks
// a mismatch. A table bind-c just generated records the manifest digests too
// (the bytes bind-c bound, not a later re-read); a cache table under `check
// --locked` records the bytes now on disk, so an edit since the last build
// shows as drift (headers). The `bind-c` arguments for one table (argv[0] =
// "bind-c"): what Generate runs, and what a vendored table's options digest is
// recomputed from (CI.1).
auto CImportArguments(const Cp::Package& package, const Cp::CImport& import, const Agni::TargetDescription& target,
                      const Fs::path& output, const Fs::path& sysroot = {}) -> std::vector<std::string>
{
    std::vector<std::string> arguments{"bind-c",
                                       "--header",
                                       import.m_Header.string(),
                                       "--module",
                                       Cp::CImportModuleDeclaration(import),
                                       "--target",
                                       target.m_Name,
                                       "--out",
                                       output.string()};
    if (!sysroot.empty())
    {
        arguments.insert(arguments.end(), {"--sysroot", sysroot.string()});
    }
    for (const auto& include : import.m_Includes)
    {
        arguments.insert(arguments.end(), {"--include", include.string()});
    }
    for (const auto& include : import.m_SystemIncludes)
    {
        arguments.insert(arguments.end(), {"--system-include", include.string()});
    }
    if (import.m_ClangBuiltins)
    {
        arguments.emplace_back("--clang-builtins");
    }
    for (const auto& define : import.m_Defines)
    {
        arguments.insert(arguments.end(), {"--define", define});
    }
    if (!import.m_DylibTable.empty())
    {
        arguments.insert(arguments.end(), {"--dylib-table", import.m_DylibTable});
    }
    // HX1.7 (L1604): the paths were checked at manifest parse; bind-c re-resolves
    // them and refuses one that a link swapped in since then takes outside the
    // package root or, for an env-rooted entry (D793), outside the canonical
    // ${NAME} value the manifest check resolved (the base, not the entry: bind-c
    // would canonicalize the entry to itself). The package root comes first: the
    // options digest spells paths relative to it.
    arguments.insert(arguments.end(), {"--confine", package.m_Root.string()});
    for (const auto& base : import.m_EnvBases)
    {
        arguments.insert(arguments.end(), {"--confine", base.string()});
    }
    return arguments;
}
// CI.1 (finding 5): a committed manifest is untrusted; its inputs are read at
// most once each and at most this many bytes in all, so a hostile one cannot
// make a check re-read the same large header a million times.
constexpr uint64_t k_ImportLockReadBudget = uint64_t{1} << 30U;
// Where a lock row's output comes from: bind-c just wrote it (`kGenerated`),
// vendor/c-import
// (`kVendored`), or the build cache as `check --locked` finds it (`kCached`,
// never regenerated).
enum class LockRowSource
{
    Generated,
    Vendored,
    Cached
};
auto CImportLockRow(const Cp::Package& package, const std::string& name, const Cp::CImport& import,
                    const Agni::TargetDescription& target, const Fs::path& output, LockRowSource source)
    -> std::expected<Cp::CImportLock, Cp::Error>
{
    const bool k_Vendored = source == LockRowSource::Vendored;
    std::string why;
    const auto k_Manifest = Agni::BindC::ReadManifest(Agni::BindC::ManifestPath(output), why);
    if (!k_Manifest)
    {
        return std::unexpected(Cp::Error("PKG0001", "[c-import." + name + "] bind-c manifest is unusable: " + why));
    }
    if (k_Manifest->m_Target != target.m_Name)
    {
        return std::unexpected(Cp::Error(
            "PKG0001",
            "[c-import." + name + "] output was generated for another target; run " + std::string(Agni::k_ToolName) +
                (k_Vendored ? " bind-c --vendor --target " : " build --target ") + std::string(target.m_Name)));
    }
    std::vector<Fs::path> roots{import.m_Header.parent_path()};
    roots.insert(roots.end(), import.m_Includes.begin(), import.m_Includes.end());
    roots.insert(roots.end(), import.m_SystemIncludes.begin(), import.m_SystemIncludes.end());
    std::string recorded;
    std::string live;
    const auto k_Append = [](std::string& into, const std::string& spelled, std::string_view digest)
    {
        into += std::to_string(spelled.size());
        into += ':';
        into += spelled;
        into += '=';
        into += digest;
        into += '\n';
    };
    std::set<std::string> seen;
    uint64_t budget = k_ImportLockReadBudget;
    for (const auto& input : k_Manifest->m_Inputs)
    {
        if (input.m_Root >= roots.size())
        {
            continue; // the clang builtins root (last) or a root this table no
                      // longer names
        }
        const auto k_File = roots[input.m_Root] / input.m_Path;
        const auto k_Relative = k_File.lexically_relative(package.m_Root);
        if (k_Relative.empty() || *k_Relative.begin() == "..")
        {
            continue;
        }
        const auto k_Spelled = k_Relative.generic_string();
        if (!seen.insert(k_Spelled).second)
        {
            continue; // listed twice (bind-c never does): read and counted once
        }
        k_Append(recorded, k_Spelled, input.m_Digest);
        if (source == LockRowSource::Generated)
        {
            continue; // bind-c read these bytes just now: nothing to re-read
        }
        const auto k_Bytes =
            Agni::ReadBounded(k_File, static_cast<size_t>(std::min<uint64_t>(Agni::BindC::k_HeaderMaxBytes, budget)));
        if (k_Bytes.m_Status == Agni::BoundedRead::Status::Ok)
        {
            budget -= k_Bytes.m_Text.size();
        }
        else if (k_Bytes.m_Status == Agni::BoundedRead::Status::TooLarge && budget < Agni::BindC::k_HeaderMaxBytes)
        {
            return std::unexpected(
                Cp::Error("PKG0001", "[c-import." + name + "] the headers its manifest lists exceed " +
                                         std::to_string(k_ImportLockReadBudget >> 20U) + " MiB in all"));
        }
        k_Append(live, k_Spelled,
                 k_Bytes.m_Status == Agni::BoundedRead::Status::Ok ? Agni::BindC::TextDigest(k_Bytes.m_Text)
                                                                   : std::string("unreadable"));
    }
    const auto k_Bytes = Agni::ReadBounded(output, Agni::BindC::k_ManifestMaxBytes);
    if (k_Bytes.m_Status != Agni::BoundedRead::Status::Ok)
    {
        return std::unexpected(Cp::Error("PKG0001", "[c-import." + name + "] output is unreadable or too large"));
    }
    Cp::CImportLock row{name,
                        target.m_Name,
                        Agni::HashHex(source == LockRowSource::Cached ? live : recorded),
                        Agni::BindC::TextDigest(k_Bytes.m_Text),
                        k_Manifest->m_Generator,
                        ""};
    row.m_Vendored = k_Vendored;
    if (k_Vendored && live != recorded)
    {
        row.m_Stale = "headers";
    }
    else if (k_Vendored && k_Manifest->m_Options.empty())
    {
        row.m_OptionsUnchecked = true; // vendored before CI.1: a plain build says so
    }
    else if (source != LockRowSource::Generated && !k_Manifest->m_Options.empty())
    {
        // CI.1 (D-CI1-2): a `define`, header or include edit in the toml changes
        // what bind-c would bind (a define can change a struct's layout) without
        // touching a header byte. A cache manifest from before CI.1 has no options
        // digest; the next build regenerates.
        const auto k_Current = Agni::BindC::OptionsDigest(CImportArguments(package, import, target, output), why);
        if (!k_Current)
        {
            return std::unexpected(Cp::Error("PKG0001", "[c-import." + name + "] bind-c options: " + why));
        }
        if (*k_Current != k_Manifest->m_Options)
        {
            row.m_Stale = "options";
        }
    }
    return row;
}
} // namespace

auto RunProjectBinding(std::span<std::string> arguments) -> int
{
    std::vector<char*> argv;
    argv.reserve(arguments.size());
    for (auto& argument : arguments)
    {
        argv.push_back(argument.data());
    }
    struct CoutRestore
    {
        std::streambuf* m_Saved;
        ~CoutRestore()
        {
            std::cout.rdbuf(m_Saved);
        }
    };
    const CoutRestore k_Restore{std::cout.rdbuf(std::cerr.rdbuf())};
    return Agni::BindC::RunBindC(static_cast<int>(argv.size()), argv.data());
}

// R6a.9e (D-C236): runs `agni bind-c` in process for each `[c-import.*]` of the
// entry package into the project build cache (`.agni/c-import/..`, links
// refused, Cp::c_import_output). The paths come validated from Cp::package_at
// (inside the package root or under an env root, D793); bind-c re-checks every
// file the header opens against the roots (D985). Its stdout notes go to
// stderr, so a JSON report stays clean; a refusal stops the build naming the
// table. A vendored module root (D792) is never generated (no libclang) unless
// `vendor` re-vendors. Each output's lock row is recorded / checked (`locked`,
// D791) once all are generated.
auto ManifestBindings::Generate(bool locked, bool vendor, std::span<const Project::CImport> extra) const
    -> std::expected<void, Cp::Error>
{
    std::vector<Cp::CImportLock> rows;
    std::vector<std::pair<const Cp::CImport*, bool>> work;
    for (const auto& [k_Name, k_Import] : m_Package.m_CImports)
    {
        (void)k_Name;
        work.emplace_back(&k_Import, true);
    }
    for (const auto& import : extra)
    {
        work.emplace_back(&import, false);
    }
    for (const auto& [k_ImportPtr, k_Declared] : work)
    {
        const auto& import = *k_ImportPtr;
        const auto& name = import.m_Name;
        std::error_code ec;
        if (k_Declared && !vendor && Cp::CImportIsVendored(m_Package.m_Root, import))
        {
            const auto k_Vendored = Cp::CImportVendored(m_Package.m_Root, import);
            if (!Fs::is_regular_file(k_Vendored, ec))
            {
                return std::unexpected(Cp::Error("PKG0002", "[c-import." + name + "] is not vendored; run " +
                                                                std::string(Agni::k_ToolName) + " bind-c --vendor"));
            }
            auto row = CImportLockRow(m_Package, name, import, m_Target, k_Vendored, LockRowSource::Vendored);
            if (!row)
            {
                return std::unexpected(row.error());
            }
            rows.push_back(std::move(*row));
            if (rows.back().m_OptionsUnchecked && !locked)
            {
                std::cerr << "warning: [c-import." << name
                          << "] was vendored before the options check; its [c-import] "
                             "options "
                             "are not checked (re-run "
                          << Agni::k_ToolName << " bind-c --vendor)\n";
            }
            if (const auto& stale = rows.back().m_Stale; !stale.empty() && !locked)
            {
                // D-CI1-1: no libclang on this path (D792), so nothing is regenerated;
                // the build keeps the vendored output and the lock its vendored digest,
                // and says so.
                std::cerr << "warning: [c-import." << name
                          << (stale == "options" ? "] its [c-import] options changed" : "] a header changed")
                          << " since it was vendored; the build uses vendor/c-import "
                             "as it is (run "
                          << Agni::k_ToolName << " bind-c --vendor)\n";
            }
            continue;
        }
        const auto k_Output = Cp::CImportOutput(m_Package.m_Root, import);
        // Every directory down to the output, the output and its manifest: none may
        // be a link (a planted link would redirect bind-c's writes outside the
        // cache).
        for (const auto& written : {k_Output, Agni::BindC::ManifestPath(k_Output)})
        {
            if (const auto k_Ok = Agni::TryRequireNoLinks(
                    m_Package.m_Root, written.lexically_relative(m_Package.m_Root), "c-import cache path");
                !k_Ok)
            {
                return std::unexpected(Cp::Error("PKG0002", k_Ok.error()));
            }
        }
        Fs::create_directories(k_Output.parent_path(), ec);
        if (ec)
        {
            return std::unexpected(Cp::Error("PKG0002", "cannot create c-import cache directory: " + ec.message()));
        }
        auto arguments = CImportArguments(m_Package, import, m_Target, k_Output, m_Sysroot);
        Agni::InternalRaceHook("AGNI_INTERNAL_C_IMPORT_RACE");
        const int k_Code = RunProjectBinding(arguments);
        if (k_Code != 0)
        {
            return std::unexpected(Cp::Error("PKG0001", "[c-import." + name + "] bind-c failed (see above)"));
        }
        if (k_Declared)
        {
            auto row = CImportLockRow(m_Package, name, import, m_Target, k_Output, LockRowSource::Generated);
            if (!row)
            {
                return std::unexpected(row.error());
            }
            rows.push_back(std::move(*row));
        }
        if (k_Declared && vendor)
        {
            // D792: the output and its manifest (lock row inputs) are committed under
            // vendor/c-import; no link anywhere from the package root down to them.
            const auto k_Vendored = Cp::CImportVendored(m_Package.m_Root, import);
            for (const auto& written : {k_Vendored, Agni::BindC::ManifestPath(k_Vendored)})
            {
                if (const auto k_Ok = Agni::TryRequireNoLinks(
                        m_Package.m_Root, written.lexically_relative(m_Package.m_Root), "c-import vendor path");
                    !k_Ok)
                {
                    return std::unexpected(Cp::Error("PKG0002", k_Ok.error()));
                }
            }
            Fs::create_directories(k_Vendored.parent_path(), ec);
            if (ec)
            {
                return std::unexpected(
                    Cp::Error("PKG0002", "cannot create c-import vendor directory: " + ec.message()));
            }
            Fs::copy_file(k_Output, k_Vendored, Fs::copy_options::overwrite_existing, ec);
            if (ec)
            {
                return std::unexpected(Cp::Error("PKG0002", "cannot copy vendored binding: " + ec.message()));
            }
            Fs::copy_file(Agni::BindC::ManifestPath(k_Output), Agni::BindC::ManifestPath(k_Vendored),
                          Fs::copy_options::overwrite_existing, ec);
            if (ec)
            {
                return std::unexpected(Cp::Error("PKG0002", "cannot copy vendored manifest: " + ec.message()));
            }
            std::cerr << "bind-c: vendored [c-import." << name << "] into "
                      << k_Vendored.lexically_relative(m_Package.m_Root).generic_string() << "\n";
        }
    }
    if (const auto k_Ok =
            Cp::TryRecordCImportLock(m_Package.m_Root, m_Package, m_Target.m_Name, rows, locked, m_ExtraKnownNames);
        !k_Ok)
    {
        return k_Ok;
    }
    return {};
}
// CI.1: `check --locked` (and the other commands that never run bind-c) still
// holds each declared table to its agni.lock row: the row is built from what
// they read (vendor/c-import, or the build cache, as attach_c_imports picks)
// plus the headers on disk now. A table not generated yet is left to
// attach_c_imports (PKG0002 "run build").
auto ManifestBindings::CheckLock() const -> std::expected<void, Cp::Error>
{
    if (m_Package.m_CImports.empty())
    {
        return {};
    }
    std::vector<Cp::CImportLock> rows;
    for (const auto& [k_Name, k_Import] : m_Package.m_CImports)
    {
        const bool k_Vendored = Cp::CImportIsVendored(m_Package.m_Root, k_Import);
        const auto k_Output = k_Vendored ? Cp::CImportVendored(m_Package.m_Root, k_Import)
                                         : Cp::CImportOutput(m_Package.m_Root, k_Import);
        std::error_code error;
        if (!Fs::is_regular_file(k_Output, error))
        {
            continue;
        }
        auto row = CImportLockRow(m_Package, k_Name, k_Import, m_Target, k_Output,
                                  k_Vendored ? LockRowSource::Vendored : LockRowSource::Cached);
        if (!row)
        {
            return std::unexpected(row.error());
        }
        rows.push_back(std::move(*row));
    }
    return Cp::TryRecordCImportLock(m_Package.m_Root, m_Package, m_Target.m_Name, rows, true, m_ExtraKnownNames);
}

} // namespace Agni::Cli
