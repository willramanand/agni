#include "cli/CommandRoute.hpp"
#include "cli/TargetDoctor.hpp"
#include "cli/TargetStore.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "DiagnosticRender.hpp"
#include "Target.hpp"
#include "platform/Files.hpp"
#include "protocol/Json.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace
{
namespace Fs = std::filesystem;

void Require(bool condition, const char* message)
{
    if (!condition)
    {
        std::fprintf(stderr, "Target lifecycle test failed: %s\n", message);
        std::fflush(stderr);
        std::_Exit(1);
    }
}

struct TempDir
{
    Fs::path m_Path;
    explicit TempDir(std::string_view tag)
    {
        std::error_code ec;
        const auto k_Base = Fs::temp_directory_path(ec);
        Require(!ec, "temp_directory_path failed");
        const auto k_Now = std::chrono::steady_clock::now().time_since_epoch().count();
        m_Path = k_Base / ("agni-lifecycle-test-" + std::string(tag) + "-" + std::to_string(k_Now));
        Fs::remove_all(m_Path, ec);
        Fs::create_directories(m_Path, ec);
        Require(!ec, "create temp dir failed");
    }
    TempDir(const TempDir&) = delete;
    auto operator=(const TempDir&) -> TempDir& = delete;
    ~TempDir()
    {
        std::error_code ec;
        Fs::remove_all(m_Path, ec);
    }
};

void WriteFile(const Fs::path& path, std::string_view contents)
{
    std::error_code ec;
    Fs::create_directories(path.parent_path(), ec);
    Require(!ec, "create parent dir failed");
    const auto k_Res = Agni::TryWriteWholeFile(path, contents);
    Require(k_Res.has_value(), "TryWriteWholeFile failed");
}

struct FixtureFile
{
    std::string m_Rel;
    std::string m_Bytes;
};

// Creates a valid schema-1 linux-arm64 SDK directory with matching SHA-256 inventory.
auto BuildSdkFixture(const Fs::path& dir, std::string_view idTag, std::string_view runtimeAbi = "1",
                     std::string_view extraTag = "v1") -> void
{
    const std::string k_RtO0 = "RT_O0_" + std::string(extraTag);
    const std::string k_RtO2 = "RT_O2_" + std::string(extraTag);
    const std::string k_Builtins = "BUILTINS_" + std::string(extraTag);
    const std::vector<FixtureFile> k_Files = {
        {"rt/libagni_rt_o0.o", k_RtO0},
        {"rt/libagni_rt_o2.o", k_RtO2},
        {"rt/libagni_builtins.a", k_Builtins},
        {"sysroot/usr/include/stdio.h", "/* stdio */\n"},
        {"sysroot/usr/lib/libc.a", "/* libc */\n"},
    };
    for (const auto& f : k_Files)
    {
        WriteFile(dir / f.m_Rel, f.m_Bytes);
    }

    std::string inv = "{\"schema\":1,\"files\":[";
    for (std::size_t i = 0; i < k_Files.size(); ++i)
    {
        if (i > 0)
        {
            inv += ',';
        }
        inv += "{\"path\":\"" + k_Files[i].m_Rel +
               "\",\"kind\":\"file\",\"size\":" + std::to_string(k_Files[i].m_Bytes.size()) + ",\"sha256\":\"" +
               Agni::Sha256Hex(k_Files[i].m_Bytes) + "\"}";
    }
    inv += "]}\n";
    WriteFile(dir / "files.json", inv);

    std::string manifest = "{";
    manifest += "\"schema\":1,";
    manifest += "\"id\":\"" + std::string(idTag) + "\",";
    manifest += "\"profile\":\"linux-arm64\",";
    manifest += "\"triple\":\"aarch64-unknown-linux-gnu\",";
    manifest += "\"abi\":\"aapcs64\",";
    manifest += "\"libc\":\"glibc\",";
    manifest += "\"cpu\":\"generic\",";
    manifest += "\"sysroot\":\"sysroot\",";
    manifest += "\"interpreter\":\"/lib/ld-linux-aarch64.so.1\",";
    manifest += "\"includeRoots\":[\"sysroot/usr/include\"],";
    manifest += "\"libraryRoots\":[\"sysroot/usr/lib\"],";
    manifest += "\"runtimeAbi\":" + std::string(runtimeAbi) + ",";
    manifest += "\"runtimeVariants\":{";
    manifest += "\"O0\":{\"path\":\"rt/libagni_rt_o0.o\",\"sha256\":\"" + Agni::Sha256Hex(k_RtO0) + "\",\"pic\":true},";
    manifest += "\"O2\":{\"path\":\"rt/libagni_rt_o2.o\",\"sha256\":\"" + Agni::Sha256Hex(k_RtO2) + "\",\"pic\":true}";
    manifest += "},";
    manifest += "\"builtins\":{\"path\":\"rt/libagni_builtins.a\",\"sha256\":\"" + Agni::Sha256Hex(k_Builtins) +
                "\",\"pic\":true},";
    manifest += "\"inventory\":\"files.json\",";
    manifest += "\"inventorySha256\":\"" + Agni::Sha256Hex(inv) + "\"";
    manifest += "}\n";
    WriteFile(dir / "target-sdk.json", manifest);
}

void TestCommandRouting()
{
    using Agni::Cli::CommandRoute;
    using Agni::Cli::RouteCommand;
    const char* doctorArgs[] = {"agni", "doctor"};
    Require(RouteCommand(2, doctorArgs) == CommandRoute::Doctor, "agni doctor must route to Doctor");
    const char* doctorVerifyArgs[] = {"agni", "doctor", "--verify", "--format", "json"};
    Require(RouteCommand(5, doctorVerifyArgs) == CommandRoute::Doctor, "agni doctor --verify must route to Doctor");
    const char* targetArgs[] = {"agni", "target", "list"};
    Require(RouteCommand(3, targetArgs) == CommandRoute::Project, "agni target list stays on Project route");
    const char* fmtArgs[] = {"agni", "fmt", "a.agni"};
    Require(RouteCommand(3, fmtArgs) == CommandRoute::Formatter, "existing fmt route preserved");
    const char* checkFileArgs[] = {"agni", "check", "a.agni"};
    Require(RouteCommand(3, checkFileArgs) == CommandRoute::File, "existing check file route preserved");
}

void TestImportActivateListAndCoalesce()
{
    const TempDir k_Tmp("import");
    const Fs::path k_Home = k_Tmp.m_Path / "home";
    const Fs::path k_Bundled = k_Tmp.m_Path / "bundled";
    const Fs::path k_BundleV1 = k_Tmp.m_Path / "bundle-v1";
    const Fs::path k_BundleV2 = k_Tmp.m_Path / "bundle-v2";
    BuildSdkFixture(k_Bundled / "linux-arm64", "bundled-arm64-v0", "1", "bundled");
    BuildSdkFixture(k_BundleV1, "arm64-v1", "1", "v1");
    BuildSdkFixture(k_BundleV2, "arm64-v2", "1", "v2");

    // Initially only bundled SDK is listed and active.
    const auto k_Initial = Agni::Cli::ListLocalSdks(k_Home, k_Bundled, "tc-1");
    Require(k_Initial.size() == 1, "expected 1 bundled SDK initially");
    Require(k_Initial[0].m_Source == Agni::Cli::InstalledSdkSource::Bundled, "expected bundled source");
    Require(k_Initial[0].m_Active, "bundled SDK should be active when no user SDK exists");
    Require(!Agni::Cli::ResolveActiveUserSdk(k_Home, "linux-arm64").has_value(), "no user SDK active initially");

    // Import v1.
    const auto k_AddedV1 = Agni::Cli::ImportOfflineSdkBundle(k_Home, "linux-arm64", k_BundleV1, "1", "tc-1");
    Require(k_AddedV1.has_value(), "import v1 failed");
    Require(k_AddedV1->m_Source == Agni::Cli::InstalledSdkSource::UserStore, "imported SDK must be user-store");
    Require(k_AddedV1->m_Active && k_AddedV1->m_Verified, "imported SDK must be active and verified");
    Require(Agni::Cli::ValidateSdkContentId(k_AddedV1->m_Id), "content-id must be 64-hex SHA-256");

    // Coalesce identical import.
    const auto k_ReaddedV1 = Agni::Cli::ImportOfflineSdkBundle(k_Home, "linux-arm64", k_BundleV1, "1", "tc-1");
    Require(k_ReaddedV1.has_value() && k_ReaddedV1->m_Id == k_AddedV1->m_Id,
            "identical import must coalesce to same content-id");

    // Import v2.
    const auto k_AddedV2 = Agni::Cli::ImportOfflineSdkBundle(k_Home, "linux-arm64", k_BundleV2, "1", "tc-1");
    Require(k_AddedV2.has_value() && k_AddedV2->m_Id != k_AddedV1->m_Id,
            "different bundle must get distinct content-id");

    // Active user SDK is v2.
    const auto k_Active = Agni::Cli::ResolveActiveUserSdk(k_Home, "linux-arm64", "tc-1");
    Require(k_Active.has_value() && k_Active->m_ContentId == k_AddedV2->m_Id, "active pointer must reference v2");

    // Incompatible toolchain id does NOT resolve mismatched active ref.
    Require(!Agni::Cli::ResolveActiveUserSdk(k_Home, "linux-arm64", "tc-other").has_value(),
            "mismatched toolchain id must not activate SDK");

    // Switch back to v1 atomically.
    const auto k_React = Agni::Cli::ActivateTargetSdk(k_Home, "linux-arm64", k_AddedV1->m_Id, "tc-1");
    Require(k_React.has_value() && k_React->m_Id == k_AddedV1->m_Id, "activate v1 failed");

    // List shows bundled (inactive) + v1 (active) + v2 (inactive).
    const auto k_Listed = Agni::Cli::ListLocalSdks(k_Home, k_Bundled, "tc-1");
    Require(k_Listed.size() == 3, "expected 3 SDK entries after adding v1 and v2");
    int activeCount = 0;
    for (const auto& e : k_Listed)
    {
        if (e.m_Active)
        {
            ++activeCount;
            Require(e.m_Id == k_AddedV1->m_Id, "only v1 should be active");
        }
    }
    Require(activeCount == 1, "exactly one SDK must be active");

    // Ambiguous remove without --id must fail!
    const auto k_Ambig = Agni::Cli::RemoveTargetSdk(k_Home, k_Bundled, "linux-arm64", {}, false);
    Require(!k_Ambig.has_value() && k_Ambig.error().m_Reason == "output_conflict",
            "ambiguous multi-version removal without id must be refused");

    // Removing bundled SDK must fail!
    const auto k_RmBundled = Agni::Cli::RemoveTargetSdk(k_Home, k_Bundled, "linux-arm64", "bundled-arm64-v0", true);
    Require(!k_RmBundled.has_value() && k_RmBundled.error().m_Reason == "unsupported_mode",
            "bundled SDK removal must be refused");

    // Lease protection (P10-04): live lease prevents deletion even with force=true.
    {
        auto lease = Agni::Cli::AcquireSdkReaderLease(k_Home, "linux-arm64", k_AddedV1->m_Id);
        Require(lease.has_value() && lease->Active(), "acquire lease failed");
        Require(Agni::Cli::CountActiveSdkLeases(k_Home, "linux-arm64", k_AddedV1->m_Id) == 1,
                "active lease count should be 1");
        const auto k_Blocked = Agni::Cli::RemoveTargetSdk(k_Home, k_Bundled, "linux-arm64", k_AddedV1->m_Id, true);
        Require(!k_Blocked.has_value() && k_Blocked.error().m_Reason == "output_conflict",
                "active reader lease must block removal");
    }
    Require(Agni::Cli::CountActiveSdkLeases(k_Home, "linux-arm64", k_AddedV1->m_Id) == 0,
            "lease must release on scope exit");

    // After lease release, removing v1 succeeds and clears active.json.
    const auto k_RemovedV1 = Agni::Cli::RemoveTargetSdk(k_Home, k_Bundled, "linux-arm64", k_AddedV1->m_Id, false);
    Require(k_RemovedV1.has_value() && *k_RemovedV1 == k_AddedV1->m_Id, "remove v1 should succeed after lease release");
    Require(!Agni::Cli::ResolveActiveUserSdk(k_Home, "linux-arm64", "tc-1").has_value(),
            "active.json must be cleared when active generation removed");

    // Only v2 remains; unambiguous removal without id succeeds.
    const auto k_RemovedV2 = Agni::Cli::RemoveTargetSdk(k_Home, k_Bundled, "linux-arm64", {}, false);
    Require(k_RemovedV2.has_value() && *k_RemovedV2 == k_AddedV2->m_Id, "unambiguous remove v2 should succeed");
}

void TestTamperedBundleAndStagingRecovery()
{
    const TempDir k_Tmp("tamper");
    const Fs::path k_Home = k_Tmp.m_Path / "home";
    const Fs::path k_Good = k_Tmp.m_Path / "good";
    const Fs::path k_Bad = k_Tmp.m_Path / "bad";
    BuildSdkFixture(k_Good, "good-v1", "1", "good");
    BuildSdkFixture(k_Bad, "bad-v1", "1", "bad");

    const auto k_GoodAdded = Agni::Cli::ImportOfflineSdkBundle(k_Home, "linux-arm64", k_Good, "1", "tc-1");
    Require(k_GoodAdded.has_value(), "good import failed");

    // Tamper with a file after files.json generation.
    WriteFile(k_Bad / "rt/libagni_rt_o0.o", "CORRUPTED_BYTES");
    const auto k_BadAdded = Agni::Cli::ImportOfflineSdkBundle(k_Home, "linux-arm64", k_Bad, "1", "tc-1");
    Require(!k_BadAdded.has_value() && k_BadAdded.error().m_Reason == "sdk_changed",
            "tampered bundle must be rejected with sdk_changed");

    // Prior active SDK must remain intact and staging must be cleaned up.
    const auto k_Active = Agni::Cli::ResolveActiveUserSdk(k_Home, "linux-arm64", "tc-1");
    Require(k_Active.has_value() && k_Active->m_ContentId == k_GoodAdded->m_Id,
            "failed import must leave prior active SDK intact");
    std::error_code ec;
    const Fs::path k_StagingDir = k_Home / "sdks" / ".staging";
    if (Fs::is_directory(k_StagingDir, ec))
    {
        Require(Fs::directory_iterator(k_StagingDir, ec) == Fs::directory_iterator(),
                "failed import must leave .staging empty");
    }

    // Wrong runtimeAbi rejected.
    const auto k_WrongAbi = Agni::Cli::ImportOfflineSdkBundle(k_Home, "linux-arm64", k_Good, "99", "tc-1");
    Require(!k_WrongAbi.has_value(), "mismatched expected runtimeAbi must be rejected");

    // Interrupted staging cleanup.
    WriteFile(k_StagingDir / "stale-import-123" / "partial.bin", "partial");
    const std::size_t k_Cleaned = Agni::Cli::CleanupInterruptedStaging(k_Home);
    Require(k_Cleaned >= 1, "CleanupInterruptedStaging must remove stale staging dirs");
    Require(Fs::directory_iterator(k_StagingDir, ec) == Fs::directory_iterator(), "staging dir should be empty");
}

void TestReadOnlyAndAbsentHomeResilience()
{
    const TempDir k_Tmp("ro");
    const Fs::path k_Absent = k_Tmp.m_Path / "does-not-exist";
    Require(!Agni::Cli::ResolveActiveUserSdk(k_Absent, "linux-arm64").has_value(),
            "absent home must return nullopt without creating dirs");
    std::error_code ec;
    Require(!Fs::exists(k_Absent, ec), "ResolveActiveUserSdk must never create absent home");
    const auto k_EmptyList = Agni::Cli::ListLocalSdks(k_Absent, {});
    Require(k_EmptyList.empty(), "ListLocalSdks on absent home returns empty");
}

void TestDoctorLegacyJsonParityAndVerifyDiscipline()
{
    const auto* arm64 = Agni::FindTarget("linux-arm64");
    Require(arm64 != nullptr, "linux-arm64 target must exist");
    const auto k_Unknown = Agni::Cli::UnknownTargetDoctorReport("no-such-target", {}, true);
    const std::string k_Json = Agni::Cli::FormatDoctorJson(k_Unknown);
    const auto k_Parsed = Agni::Protocol::TryParseJson(k_Json);
    Require(k_Parsed.m_Value.has_value() && k_Parsed.m_Value->IsObject(), "doctor JSON must be valid");
    if (!k_Parsed.m_Value.has_value())
    {
        return;
    }
    const auto& obj = *k_Parsed.m_Value;
    // Legacy schema=1 keys preserved!
    Require(obj.IntegerAt("schema") == 1, "legacy schema=1 must be preserved");
    Require(obj.IntegerAt("doctor_schema") == 2, "versioned doctor_schema=2 must be emitted");
    Require(obj.Get("host") && obj.Get("host_os") && obj.Get("target") && obj.Get("triple") && obj.Get("provider") &&
                obj.Get("check") && obj.Get("objects") && obj.Get("link") && obj.Get("execution") &&
                obj.Get("reasons") && obj.Get("sdk") && obj.Get("tools") && obj.Get("runtime_variants") &&
                obj.Get("verify"),
            "all legacy JSON keys must remain present");
    const auto* verifyObj = obj.Get("verify");
    Require(verifyObj && verifyObj->Get("stages") && verifyObj->Get("elapsed_ms"),
            "verify object must include stages and elapsed_ms");

    // Disabled Agni probe on host MUST NOT report verify passed!
    Agni::Cli::DoctorVerifyOptions opts;
    opts.m_Verify = true;
    opts.m_ProbeVersions = false;
    opts.m_ProbeAgniExecutable = false;
    const auto k_HostReport = Agni::Cli::InspectTarget(Agni::HostTarget(), {}, opts);
    Require(!k_HostReport.m_Verify.m_Passed, "skipped link probe must NEVER satisfy --verify");
    Require(k_HostReport.m_Verify.m_LinkProbe == "skipped", "disabled probe must record link_probe=skipped");
    Require(!k_HostReport.Ok(true), "Ok(true) must return false when verify did not run real link probe");

    // Non-existent --agni executable fails compile/link stages explicitly.
    opts.m_ProbeAgniExecutable = true;
    opts.m_AgniExecutable = Fs::path("Z:/definitely/missing/agni-nonexistent.exe");
    const auto k_MissingExe = Agni::Cli::InspectTarget(Agni::HostTarget(), {}, opts);
    Require(!k_MissingExe.m_Verify.m_Passed, "missing agni executable must fail verify");
    Require(k_MissingExe.m_Verify.m_LinkProbe == "failed", "missing agni executable must mark link_probe=failed");
    const auto* compileStage = k_MissingExe.m_Verify.FindStage("compile");
    Require(compileStage && compileStage->m_Status == Agni::Cli::ProbeStatus::Unavailable,
            "missing agni executable must mark compile stage unavailable");
    Require(Agni::Cli::FormatDoctorText(k_MissingExe).find("verify: failed") != std::string::npos,
            "text formatter must report verify failure");
}

void TestReviewer8Regressions()
{
    const TempDir k_Tmp("rev8");
    const Fs::path k_Home = k_Tmp.m_Path / "home";
    const Fs::path k_Bundled = k_Tmp.m_Path / "bundled";
    const std::string k_DummyCid(64, 'a');

    // Empty agniHome must be rejected (never operate on CWD).
    const auto k_EmptyAct = Agni::Cli::ActivateTargetSdk({}, "linux-arm64", k_DummyCid);
    Require(!k_EmptyAct.has_value() && k_EmptyAct.error().m_Reason == "unsupported_mode",
            "ActivateTargetSdk must reject empty agniHome");
    const auto k_EmptyRm = Agni::Cli::RemoveTargetSdk({}, k_Bundled, "linux-arm64", k_DummyCid, false);
    Require(!k_EmptyRm.has_value() && k_EmptyRm.error().m_Reason == "unsupported_mode",
            "RemoveTargetSdk must reject empty agniHome");

    // CleanupInterruptedStaging must preserve live PID staging dirs and remove dead PID ones.
#ifdef _WIN32
    const auto k_SelfPid = static_cast<std::uint64_t>(GetCurrentProcessId());
#else
    const auto k_SelfPid = static_cast<std::uint64_t>(::getpid());
#endif
    const Fs::path k_StageRoot = k_Home / "sdks" / ".staging";
    const Fs::path k_LiveStage = k_StageRoot / ("import-" + std::to_string(k_SelfPid) + "-1-0");
    const Fs::path k_DeadStage = k_StageRoot / "import-999999999-1-0";
    WriteFile(k_LiveStage / "keep.bin", "active");
    WriteFile(k_DeadStage / "drop.bin", "stale");
    const std::size_t k_Cleaned = Agni::Cli::CleanupInterruptedStaging(k_Home);
    Require(k_Cleaned == 1, "CleanupInterruptedStaging must delete exactly dead-pid dir");
    std::error_code ec;
    Require(Fs::exists(k_LiveStage, ec), "live-pid staging dir must NOT be deleted");
    Require(!Fs::exists(k_DeadStage, ec), "dead-pid staging dir must be deleted");

    // Host target discovers bundled host SDK when target-sdk.json exists.
    const auto& host = Agni::HostTarget();
    const std::string k_HostName = host.m_Name;
    const Fs::path k_HostBundled = k_Bundled / k_HostName;
    BuildSdkFixture(k_HostBundled, "host-bundled", "1", "h");
    const auto k_Sel = Agni::Cli::ResolveSdkSelection(host, {}, k_Home, k_Bundled);
    Require(k_Sel.m_Source == Agni::Cli::SdkSource::Conventional && k_Sel.m_Path == k_HostBundled,
            "host target must discover bundled host SDK with target-sdk.json");

    // Windows SDK with empty interpreter is accepted by target-sdk.json validation (not rejected for ELF interp).
    const auto* winTarget = Agni::FindTarget("windows-x64");
    if (winTarget)
    {
        const Fs::path k_WinSdk = k_Tmp.m_Path / "win-sdk";
        const std::string k_RtO0 = "WIN_RT_O0";
        const std::string k_RtO2 = "WIN_RT_O2";
        const std::string k_Builtins = "WIN_BUILTINS";
        WriteFile(k_WinSdk / "rt/libagni_rt_o0.o", k_RtO0);
        WriteFile(k_WinSdk / "rt/libagni_rt_o2.o", k_RtO2);
        WriteFile(k_WinSdk / "rt/libagni_builtins.a", k_Builtins);
        WriteFile(k_WinSdk / "sysroot/include/dummy.h", "\n");
        WriteFile(k_WinSdk / "sysroot/lib/dummy.lib", "\n");
        std::string manifest = "{\"schema\":1,\"id\":\"win-v1\",\"profile\":\"windows-x64\",\"triple\":\"";
        manifest += winTarget->m_LlvmTriple;
        manifest += "\",\"abi\":\"";
        manifest += winTarget->m_Abi;
        manifest += "\",\"libc\":\"msvc\",\"cpu\":\"generic\",\"sysroot\":\"sysroot\",\"interpreter\":\"\",";
        manifest += "\"includeRoots\":[\"sysroot/include\"],\"libraryRoots\":[\"sysroot/lib\"],\"runtimeAbi\":1,";
        manifest += "\"runtimeVariants\":{\"O0\":{\"path\":\"rt/libagni_rt_o0.o\",\"sha256\":\"" +
                    Agni::Sha256Hex(k_RtO0) +
                    "\",\"pic\":false},\"O2\":{\"path\":\"rt/libagni_rt_o2.o\",\"sha256\":\"" +
                    Agni::Sha256Hex(k_RtO2) + "\",\"pic\":false}},";
        manifest += "\"builtins\":{\"path\":\"rt/libagni_builtins.a\",\"sha256\":\"" + Agni::Sha256Hex(k_Builtins) +
                    "\",\"pic\":false},\"inventory\":\"files.json\"}";
        WriteFile(k_WinSdk / "target-sdk.json", manifest);
        Agni::Cli::DoctorVerifyOptions winOpts;
        winOpts.m_Verify = false;
        winOpts.m_ProbeVersions = false;
        const auto k_WinRep = Agni::Cli::InspectTarget(*winTarget, k_WinSdk.string(), winOpts);
        Require(k_WinRep.m_Provider == Agni::Cli::TargetProvider::ExternalSdk,
                "Windows SDK with empty interpreter must not be rejected as sysroot_incomplete");
    }
}

} // namespace

auto main() -> int
{
    TestCommandRouting();
    TestImportActivateListAndCoalesce();
    TestTamperedBundleAndStagingRecovery();
    TestReadOnlyAndAbsentHomeResilience();
    TestDoctorLegacyJsonParityAndVerifyDiscipline();
    TestReviewer8Regressions();
    std::puts("TargetLifecycleTests: OK");
    return 0;
}
