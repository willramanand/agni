#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "link/AndroidLinkPlan.hpp"
#include "link/CrossLinkPlan.hpp"
#include "platform/Files.hpp"

namespace Fs = std::filesystem;

namespace
{

auto Require(bool cond, const char* expr, int line) -> void
{
    if (!cond)
    {
        std::cerr << "FAIL a3_link_plan_tests.cpp:" << line << ": " << expr << '\n';
        std::abort();
    }
}

#define A3_REQUIRE(expr) Require((expr), #expr, __LINE__)

auto Contains(const std::vector<std::string>& vec, const std::string& needle) -> bool
{
    for (const auto& item : vec)
    {
        if (item == needle || item.find(needle) != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

auto MakeMinimalElfObj(const Fs::path& path, std::uint16_t machine) -> void
{
    std::string bytes(64, '\0');
    bytes[0] = '\x7f';
    bytes[1] = 'E';
    bytes[2] = 'L';
    bytes[3] = 'F';
    bytes[4] = 2;  // ELFCLASS64
    bytes[5] = 1;  // ELFDATA2LSB
    bytes[6] = 1;  // EV_CURRENT
    bytes[16] = 1; // ET_REL
    bytes[18] = static_cast<char>(static_cast<unsigned int>(machine) & 0xFFU);
    bytes[19] = static_cast<char>((static_cast<unsigned int>(machine) >> 8U) & 0xFFU);
    const auto k_Wr = Agni::TryWriteWholeFile(path, bytes);
    A3_REQUIRE(k_Wr.has_value());
}

auto MakeBaseSharedOptions(const Fs::path& dir, const Fs::path& obj) -> Agni::AndroidLinkOptions
{
    Agni::AndroidLinkOptions opts;
    opts.m_Target.m_Profile = "android-arm64";
    opts.m_Target.m_Os = "android";
    opts.m_Target.m_Arch = "arm64";
    opts.m_Target.m_Abi = "arm64-v8a";
    opts.m_Target.m_ApiLevel = 28;
    opts.m_Kind = Agni::AndroidProductKind::SharedLibrary;
    opts.m_Tools.m_Clang = dir / "clang.exe";
    opts.m_Tools.m_Lld = dir / "ld.lld.exe";
    opts.m_Tools.m_Archiver = dir / "llvm-ar.exe";
    opts.m_Sdk.m_Sysroot = dir / "sysroot";
    opts.m_Objects.push_back(obj.string());
    opts.m_Output = dir / "libagni_core.so";
    opts.m_VersionScript = dir / "exports.map";
    return opts;
}

} // namespace

auto main() -> int
{
    const Fs::path k_Temp = Fs::temp_directory_path() / "agni_a3_link_plan_tests";
    std::error_code ec;
    Fs::remove_all(k_Temp, ec);
    Fs::create_directories(k_Temp, ec);
    A3_REQUIRE(!ec);

    const Fs::path k_ArmObj = k_Temp / "arm64.o";
    const Fs::path k_X64Obj = k_Temp / "x64.o";
    MakeMinimalElfObj(k_ArmObj, 183); // EM_AARCH64
    MakeMinimalElfObj(k_X64Obj, 62);  // EM_X86_64

    // 1. API-qualified triples
    {
        const auto k_TArm = Agni::AndroidApiQualifiedTriple("arm64", 28);
        A3_REQUIRE(k_TArm && *k_TArm == "aarch64-linux-android28");
        const auto k_TX64 = Agni::AndroidApiQualifiedTriple("x64", 35);
        A3_REQUIRE(k_TX64 && *k_TX64 == "x86_64-linux-android35");
        const auto k_TBad = Agni::AndroidApiQualifiedTriple("arm64", 19);
        A3_REQUIRE(!k_TBad && k_TBad.error().m_Reason == "android_api_conflict");
        const auto k_TBadArch = Agni::AndroidApiQualifiedTriple("riscv64", 28);
        A3_REQUIRE(!k_TBadArch && k_TBadArch.error().m_Reason == "android_abi_mismatch");
    }

    // 2. Shared library plan checks
    {
        const auto k_Opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        const auto k_Res = Agni::PlanAndroidLink(k_Opts);
        A3_REQUIRE(k_Res.has_value());
        A3_REQUIRE(k_Res->m_ApiQualifiedTriple == "aarch64-linux-android28");
        A3_REQUIRE(k_Res->m_Soname == "libagni_core.so");
        A3_REQUIRE(Contains(k_Res->m_Arguments, "--target=aarch64-linux-android28"));
        A3_REQUIRE(Contains(k_Res->m_Arguments, "-shared"));
        A3_REQUIRE(Contains(k_Res->m_Arguments, "-fvisibility=hidden"));
        A3_REQUIRE(Contains(k_Res->m_Arguments, "-soname=libagni_core.so"));
        A3_REQUIRE(Contains(k_Res->m_Arguments, "max-page-size=16384"));
        A3_REQUIRE(Contains(k_Res->m_Arguments, "defs"));
        A3_REQUIRE(Contains(k_Res->m_Arguments, "--build-id=sha1"));
        A3_REQUIRE(Contains(k_Res->m_Arguments, "--version-script="));
        A3_REQUIRE(!Contains(k_Res->m_Arguments, "-nostdlib"));
        A3_REQUIRE(!Contains(k_Res->m_Arguments, "dynamic-linker"));
        A3_REQUIRE(Contains(k_Res->m_Environment.m_UnsetVars, "ANDROID_NDK_HOME"));
        A3_REQUIRE(Contains(k_Res->m_Environment.m_UnsetVars, "INCLUDE"));
    }

    // 3. Static archive plan checks
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_Kind = Agni::AndroidProductKind::StaticArchive;
        opts.m_Output = k_Temp / "libagni_core.a";
        opts.m_ArchiveStagingDir = k_Temp / "ar-flat";
        const auto k_Res = Agni::PlanAndroidLink(opts);
        A3_REQUIRE(k_Res.has_value());
        A3_REQUIRE(Contains(k_Res->m_Arguments, "rcsD"));
        A3_REQUIRE(!Contains(k_Res->m_Arguments, "-shared"));
    }

    // 4. Negative controls: unsupported product kinds
    for (const auto k_Kind : {
             Agni::AndroidProductKind::Executable,
             Agni::AndroidProductKind::TestExecutable,
             Agni::AndroidProductKind::ReloadableLibrary,
         })
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_Kind = k_Kind;
        const auto k_Res = Agni::PlanAndroidLink(opts);
        A3_REQUIRE(!k_Res && k_Res.error().m_Reason == "android_operation_unsupported");
    }

    // 5. Negative controls: LTO / PGO / Coverage / Sanitizers
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_LtoEnabled = true;
        const auto k_Res = Agni::PlanAndroidLink(opts);
        A3_REQUIRE(!k_Res && k_Res.error().m_Reason == "android_operation_unsupported");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_PgoEnabled = true;
        const auto k_Res = Agni::PlanAndroidLink(opts);
        A3_REQUIRE(!k_Res && k_Res.error().m_Reason == "android_operation_unsupported");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_Sanitize = "address";
        const auto k_Res = Agni::PlanAndroidLink(opts);
        A3_REQUIRE(!k_Res && k_Res.error().m_Reason == "android_operation_unsupported");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_ExtraLinkerArgs.push_back("-flto=thin");
        const auto k_Res = Agni::PlanAndroidLink(opts);
        A3_REQUIRE(!k_Res && k_Res.error().m_Reason == "android_operation_unsupported");
    }

    // 6. Negative controls: wrong machine, glibc CRT, PT_INTERP, GNU script, COFF lib, NDK stub, bad page size
    {
        const auto k_Opts = MakeBaseSharedOptions(k_Temp, k_X64Obj); // x64 into arm64
        const auto k_Res = Agni::PlanAndroidLink(k_Opts);
        A3_REQUIRE(!k_Res && k_Res.error().m_Reason == "android_abi_mismatch");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_Objects.push_back("/usr/lib/Scrt1.o");
        const auto k_Res = Agni::PlanAndroidLink(opts);
        A3_REQUIRE(!k_Res && k_Res.error().m_Reason == "android_link_input");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_Objects.push_back("sysroot/usr/lib/aarch64-linux-android/28/libandroid.so");
        const auto k_Res = Agni::PlanAndroidLink(opts);
        A3_REQUIRE(!k_Res && k_Res.error().m_Reason == "android_link_input");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_ExtraLinkerArgs.push_back("--dynamic-linker=/lib/ld-linux-aarch64.so.1");
        const auto k_Res = Agni::PlanAndroidLink(opts);
        A3_REQUIRE(!k_Res && k_Res.error().m_Reason == "android_link_input");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_ExtraLinkerArgs.push_back("-T");
        opts.m_ExtraLinkerArgs.push_back("custom.ld");
        const auto k_Res = Agni::PlanAndroidLink(opts);
        A3_REQUIRE(!k_Res && k_Res.error().m_Reason == "android_link_input");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_ExtraLinkerArgs.push_back("kernel32.lib");
        const auto k_Res = Agni::PlanAndroidLink(opts);
        A3_REQUIRE(!k_Res && k_Res.error().m_Reason == "android_link_input");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_ExtraLinkerArgs.push_back("-z,max-page-size=4096");
        const auto k_Res = Agni::PlanAndroidLink(opts);
        A3_REQUIRE(!k_Res && k_Res.error().m_Reason == "android_page_alignment");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_Target.m_ApiLevel = 0;
        opts.m_ExplicitApiRequired = true;
        const auto k_Res = Agni::PlanAndroidLink(opts);
        A3_REQUIRE(!k_Res && k_Res.error().m_Reason == "android_api_conflict");
    }

    // 7. Strip path separation & sidecar repair helpers
    {
        const Fs::path k_So = k_Temp / "libagni_core.so";
        const auto k_BadStrip = Agni::PlanAndroidStrip(k_Temp / "llvm-strip.exe", k_So, k_So);
        A3_REQUIRE(!k_BadStrip && k_BadStrip.error().m_Reason == "android_link_input");

        const auto k_Bundle = Agni::ResolveAndroidBundlePaths(k_So, true, k_Temp / "agni_core.h");
        A3_REQUIRE(k_Bundle.m_PackagedStripped != k_Bundle.m_UnstrippedSymbols);
        const auto k_Missing = Agni::MissingAndroidSidecars(k_Bundle, true, true, true, true);
        A3_REQUIRE(k_Missing.size() == 5);
    }

    // 8. Verify header ABI fingerprint check
    {
        const Fs::path k_Hdr = k_Temp / "agni_core.h";
        A3_REQUIRE(Agni::TryWriteWholeFile(k_Hdr, "extern const uint32_t AGNI_CORE_AGNI_ABI_deadbeef;\n").has_value());
        A3_REQUIRE(Agni::VerifyAndroidHeaderAbiFingerprint(k_Hdr, "AGNI_CORE_AGNI_ABI_deadbeef").has_value());
        const auto k_Mismatch = Agni::VerifyAndroidHeaderAbiFingerprint(k_Hdr, "AGNI_CORE_AGNI_ABI_other");
        A3_REQUIRE(!k_Mismatch && k_Mismatch.error().m_Reason == "android_abi_mismatch");
    }

    // 9. Verify GNU/Linux CrossLinkPlan rejects Android (kept 100% intact for Linux only)
    {
        Agni::CrossLinkOptions gnu;
        gnu.m_Target.m_Os = "android";
        gnu.m_Target.m_Arch = "arm64";
        gnu.m_Target.m_Triple = "aarch64-linux-android28";
        gnu.m_Output = k_Temp / "libx.so";
        const auto k_Res = Agni::PlanCrossLink(gnu);
        A3_REQUIRE(!k_Res);
    }

    Fs::remove_all(k_Temp, ec);
    std::cout << "A3_LINK_PLAN_TESTS: OK\n";
    return 0;
}
