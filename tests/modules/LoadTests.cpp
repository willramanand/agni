#include "modules/Load.hpp"

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "Daemon.hpp"
#include "daemon/ModuleCache.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "driver/ModuleSession.hpp"
#include "driver/ModuleSnapshots.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "modules/Discovery.hpp"
#include "modules/LoadObserver.hpp"
#include "modules/SourceProvider.hpp"
#include "source/BodySkips.hpp"
#include "source/ModuleLookup.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceOrigin.hpp"
#include "source/Span.hpp"
#include "support/StageTimer.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Token.hpp"
#include "Target.hpp"

namespace Agni
{
namespace
{
namespace Fs = std::filesystem;
auto Require(bool ok, const char* message) -> bool
{
    if (!ok)
    {
        std::cerr << message << '\n';
        return false;
    }
    return true;
}

struct Files final : SourceProvider
{
    Fs::path m_Root;
    std::unordered_map<std::string, std::string> m_Open;
    Files()
    {
        const auto k_Stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        m_Root = Fs::canonical(Fs::temp_directory_path()) / ("agni-module-load-" + std::to_string(k_Stamp));
        if (!Require(Fs::create_directory(m_Root), "create private scratch directory"))
        {
            std::abort();
        }
    }
    ~Files() override
    {
        std::error_code error;
        Fs::remove_all(m_Root, error);
    }
    [[nodiscard]]
    auto Text(const Fs::path& path) const -> const std::string* override
    {
        const auto k_It = m_Open.find(path.filename().string());
        return k_It == m_Open.end() ? nullptr : &k_It->second;
    }
    void Write(const char* file, const std::string& value) const
    {
        std::ofstream stream(m_Root / file, std::ios::binary);
        stream << value;
        stream.close();
        if (!Require(stream.good(), "write source fixture"))
        {
            std::abort();
        }
    }
    [[nodiscard]]
    auto Entry(const std::string& value) const -> Source
    {
        Write("main.agni", value);
        return Source{(m_Root / "main.agni").string(), value, {}};
    }
};

auto Read(Source& entry) -> Module
{
    if (!Require(entry.TryValidate(), "validate entry"))
    {
        std::abort();
    }
    std::vector<Token> tokens;
    if (!Require(TryLex(entry, tokens), "lex entry"))
    {
        std::abort();
    }
    Module module;
    if (!Require(TryParse(entry, tokens, module), "parse entry"))
    {
        std::abort();
    }
    return module;
}

struct Reports final : LoadObserver
{
    std::vector<std::string> m_Events;
    mutable StageMap m_Times;

    void Begin(size_t loaded) override
    {
        m_Events.push_back("begin:" + std::to_string(loaded));
    }
    void Advance(const std::string& path) override
    {
        m_Events.push_back(Fs::path(path).filename().string());
    }
    void End() noexcept override
    {
        m_Ended = true;
    }
    auto Timings() const noexcept -> StageMap* override
    {
        return &m_Times;
    }
    bool m_Ended = false;
};

auto UnusedReuse() -> const ModuleReuse&
{
    static const ModuleReuse k_UnusedReuse{
        [](const Fs::path&, size_t, ModuleAstLookup&) -> bool
        {
            std::cerr << "unexpected lookup\n";
            std::abort();
        },
        [](const BodySkips*, const Fs::path&, const ModuleAstLookup&, const Source&, Module&) -> bool
        {
            std::cerr << "unexpected reuse\n";
            std::abort();
        },
        [](const Fs::path&, const FileStatMeta&, const Source&, const std::vector<Span>&, const Module&)
        {
            std::cerr << "unexpected publication\n";
            std::abort();
        }};
    return k_UnusedReuse;
}

[[nodiscard]]
auto Observers() -> bool
{
    Files files;
    files.m_Open["helper.agni"] = "module helper;";
    // Overlay resolution never consults the daemon. Use a fresh observer per
    // walk, and ensure teardown occurs even when the final diagnostic stops the
    // load.
    for (const bool k_Fail : {false, true})
    {
        Reports reports;
        SessionSnapshots snapshots(nullptr, nullptr, nullptr);
        auto entry = files.Entry(k_Fail ? "module app; import helper; import missing;" : "module app; import helper;");
        Program program;
        const LoadOutcome k_Outcome =
            TryDiscoverModules(entry, Read(entry), files.m_Root, nullptr, BuildConfig{&host_target()}, UnusedReuse(),
                               reports, snapshots, {.m_Sources = &files}, program);
        if (!Require(k_Outcome != LoadOutcome::Cancelled, "unexpected cancellation"))
        {
            return false;
        }
        const bool k_Stopped = k_Outcome == LoadOutcome::Stopped;
        if (!Require(k_Stopped == k_Fail && reports.m_Ended, "end progress after success and Stop") ||
            !Require(reports.m_Events == std::vector<std::string>{"begin:1", "helper.agni"},
                     "count only the entry and the opened module") ||
            !Require(reports.m_Times.size() == 3 && reports.m_Times.contains("load_modules.read") &&
                         reports.m_Times.contains("load_modules.lex") && reports.m_Times.contains("load_modules.parse"),
                     "all serial phases reported to this walk"))
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]]
auto Discovery() -> bool
{
    Files files;
    files.Write("leaf.agni", "module leaf;");
    files.Write("left.agni", "module wrong;");
    files.m_Open["left.agni"] = "module left; import leaf;";
    files.m_Open["right.agni"] = "module right; import leaf;";
    Source entry = files.Entry("module app; import left; import right;");
    const Program k_Program = LoadProgram(entry, Read(entry), files.m_Root, nullptr, host_target(), files);
    if (!Require(entry.m_Diagnostics.empty() && k_Program.m_Units.size() == 4, "diamond import loaded once"))
    {
        return false;
    }
    const auto& units = k_Program.m_Units;
    return Require(units[1]->m_Module.m_Name == "left" && units[2]->m_Module.m_Name == "leaf" &&
                       units[3]->m_Module.m_Name == "right",
                   "import walk order") &&
           Require(units[1]->m_Imports.at("leaf") == 2 && units[3]->m_Imports.at("leaf") == 2,
                   "shared target identity") &&
           Require(!units[1]->m_Origin.m_DiskStamp && !units[3]->m_Origin.m_DiskStamp && units[2]->m_Origin.m_DiskStamp,
                   "overlay shadows disk and missing path, only disk gets a stamp");
}

[[nodiscard]]
auto Partial() -> bool
{
    const Files k_Files;
    k_Files.Write("bad.agni", "module other;");
    k_Files.Write("valid.agni", "module valid;");
    Source entry = k_Files.Entry("module app; import missing; import bad; import valid;");
    const Program k_Program = LoadProgramPartial(entry, Read(entry), k_Files.m_Root, nullptr, host_target(), k_Files);
    return Require(entry.m_Diagnostics.size() == 2 && entry.m_Diagnostics[0].m_Code == "E0110" &&
                       entry.m_Diagnostics[1].m_Code == "E0112",
                   "partial diagnostics in source order") &&
           Require(k_Program.m_Units.size() == 2 && k_Program.m_Units[0]->m_Imports.size() == 1 &&
                       k_Program.m_Units[0]->m_Imports.at("valid") == 1 &&
                       k_Program.m_Units[1]->m_Module.m_Name == "valid",
                   "drop failed import and retain later module");
}

[[nodiscard]]
auto Reject(const std::string& declaration, std::string_view code) -> bool
{
    const Files k_Files;
    Source entry = k_Files.Entry(declaration);
    auto parsed = Read(entry);
    // Hydrated modules may carry a legacy visibility restriction. A written
    // pub(std) would instead trigger a parser diagnostic before admission.
    if (!Require(entry.m_Diagnostics.empty(), "clean admission input"))
    {
        return false;
    }
    parsed.m_StdOnly.emplace_back("hidden", Span{0, 6});
    Reports reports;
    SessionSnapshots snapshots(nullptr, nullptr, nullptr);
    Program program;
    const LoadOutcome k_Outcome =
        TryDiscoverModules(entry, std::move(parsed), k_Files.m_Root, nullptr, BuildConfig{&host_target()},
                           UnusedReuse(), reports, snapshots, {}, program);
    return Require(k_Outcome == LoadOutcome::Stopped, "admitted reserved declaration") &&
           Require(entry.m_Diagnostics.size() == 1 && entry.m_Diagnostics[0].m_Code == code,
                   "admission order and identity");
}

struct Lazy final : BodySkips
{
    [[nodiscard]]
    auto SkippedBodies(const Source& source) const -> std::vector<Span> override
    {
        return {{source.m_Text.find('{'), source.m_Text.find('}') + 1}};
    }
    void ForgetSource(const Source&) const override
    {
    }
};

[[nodiscard]]
auto Reuse() -> bool
{
    Files files;
    files.Write("helper.agni", "module helper; pub fn pick(): i32 { return 1; }");
    daemon_set_server_process(true);
    const auto k_Run = [&](const BodySkips* skips, bool overlay = false) -> std::string
    {
        Source entry = files.Entry("module app; import helper;");
        const BuildConfig k_Build{&host_target()};
        const Program k_Program = overlay ? LoadProgram(entry, Read(entry), files.m_Root, nullptr, k_Build, files)
                                          : LoadProgram(entry, Read(entry), files.m_Root, nullptr, k_Build, skips);
        if (!Require(k_Program.m_Units.size() == 2 && entry.m_Diagnostics.empty(), "successful repeated load"))
        {
            return {};
        }
        return k_Program.m_Units[1]->m_Source->m_Text;
    };
    const auto k_Original = k_Run(nullptr);
    bool ok = !k_Original.empty();
    DaemonResetAstReuseCount();
    ok = ok && Require(k_Run(nullptr) == k_Original && DaemonAstReuseCount() == 1, "reused matching AST");
    const Lazy k_Skips;
    DaemonResetAstReuseCount();
    ok = ok && Require(k_Run(&k_Skips) == k_Original && DaemonAstReuseCount() == 0 && DaemonAstMissCount() != 0,
                       "changed body skip misses the AST");
    files.m_Open["helper.agni"] = "module helper; pub fn hot() {}";
    DaemonResetAstReuseCount();
    ok = ok && Require(k_Run(nullptr, true) == files.m_Open.at("helper.agni") && DaemonAstReuseCount() == 0,
                       "overlay wins over cached AST");
    files.Write("helper.agni", "module helper; pub fn changed() {}");
    ok = ok && Require(k_Run(nullptr) == "module helper; pub fn changed() {}" && DaemonAstReuseCount() == 0,
                       "changed source invalidates old AST");
    daemon_set_server_process(false);
    return ok;
}

[[nodiscard]]
auto PackageReuse() -> bool
{
    Files files;
    files.Write("child.agni", "module child;");
    Source entry = files.Entry("module app; import child;");
    SourcePlan plan;
    plan.m_EntryPackage = "root";
    auto& package = plan.m_Packages["root"];
    package.m_Root = package.m_SourceRoot = files.m_Root;
    package.m_Entry = entry.m_Path;
    auto original = LoadProgram(entry, Read(entry), files.m_Root, &plan, host_target());
    // Empty test modules have no semantic work. Use the real writer and reader
    // so a successful load has resolved source metadata and deferred links.
    original.m_PhasesComplete = true;
    original.m_BorrowsChecked = true;
    const auto k_Secret = HashBytes("module loader test");
    const auto k_Context = HashBytes("module context");
    auto encoded = SerializePackageSnapshot(k_Secret, k_Context, "root", files.m_Root, {}, {}, original);
    if (!encoded)
    {
        std::cerr << "write module fixture\n";
        return false;
    }
    auto snapshot = ParsePackageSnapshot(k_Secret, "root", k_Context, std::move(*encoded));
    if (!snapshot)
    {
        std::cerr << "read module fixture\n";
        return false;
    }
    const std::unordered_map<std::string, const PackageSnapshot*> k_Snapshots{{"root", &*snapshot}};
    const std::unordered_map<std::string, Fs::path> k_Roots{{"root", files.m_Root}};
    const auto k_Load = [&](Source& source, bool withRoots = true)
    {
        return LoadProgramWithPkgSnapshots(source, Read(source), files.m_Root, &plan, BuildConfig{&host_target()},
                                           nullptr, nullptr, &k_Snapshots, withRoots ? &k_Roots : nullptr);
    };
    Source live = files.Entry(entry.m_Text);
    const Program k_Reused = k_Load(live);
    if (!Require(k_Reused.m_SnapshotHydration && !k_Reused.m_SnapshotHydration->m_AnyStaleOnDisk &&
                     k_Reused.m_Units.size() == 2 && k_Reused.m_Units[1]->m_SnapshotHydrated,
                 "hydrate current package source") ||
        !Require(!k_Reused.m_SnapshotHydration->m_UnitFixups.at(0) &&
                     k_Reused.m_SnapshotHydration->m_UnitFixups.at(1) &&
                     k_Reused.m_Units[1]->m_Module.m_Name == "root.child",
                 "attach only the imported unit at its walk index"))
    {
        return false;
    }
    Source unbound = files.Entry(entry.m_Text);
    const Program k_Local = k_Load(unbound, false);
    if (!Require(k_Local.m_Units.size() == 2 && !k_Local.m_Units[1]->m_SnapshotHydrated &&
                     k_Local.m_SnapshotHydration && !k_Local.m_SnapshotHydration->m_AnyStaleOnDisk,
                 "missing package root falls back without claiming stale data"))
    {
        return false;
    }
    files.Write("child.agni", "module child; // edited");
    Source edited = files.Entry(entry.m_Text);
    const Program k_Program = k_Load(edited);
    return Require(k_Program.m_SnapshotHydration && k_Program.m_SnapshotHydration->m_AnyStaleOnDisk,
                   "record stale package snapshot") &&
           Require(k_Program.m_Units.size() == 2 && !k_Program.m_Units[1]->m_SnapshotHydrated &&
                       k_Program.m_Units[1]->m_Module.m_Name == "root.child" &&
                       k_Program.m_Units[1]->m_Source->m_Text == "module child; // edited" &&
                       !k_Program.m_SnapshotHydration->m_UnitFixups.at(1),
                   "stale package reads source without snapshot fixups");
}
} // namespace
} // namespace Agni

auto main() -> int
{
    const bool k_Ok = Agni::Observers() && Agni::Discovery() && Agni::Partial() &&
                      Agni::Reject("module std::bad; pub fn hidden() {}", "E0116") &&
                      Agni::Reject("module local; pub fn hidden() {}", "E0111") && Agni::Reuse() &&
                      Agni::PackageReuse();
    return k_Ok ? 0 : 1;
}
