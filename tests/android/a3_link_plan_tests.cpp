#include <cassert>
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
    bytes[4] = 2; // ELFCLASS64
    bytes[5] = 1; // ELFDATA2LSB
    bytes[6] = 1; // EV_CURRENT
    bytes[16] = 1; // ET_REL
    bytes[18] = static_cast<char>(machine & 0xFFU);
    bytes[19] = static_cast<char>((machine >> 8U) & 0xFFU);
    auto wr = Agni::TryWriteWholeFile(path, bytes);
    assert(wr.has_value());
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
    assert(!ec);

    const Fs::path k_ArmObj = k_Temp / "arm64.o";
    const Fs::path k_X64Obj = k_Temp / "x64.o";
    MakeMinimalElfObj(k_ArmObj, 183); // EM_AARCH64
    MakeMinimalElfObj(k_X64Obj, 62);  // EM_X86_64

    // 1. API-qualified triples
    {
        auto tArm = Agni::AndroidApiQualifiedTriple("arm64", 28);
        assert(tArm && *tArm == "aarch64-linux-android28");
        auto tX64 = Agni::AndroidApiQualifiedTriple("x64", 35);
        assert(tX64 && *tX64 == "x86_64-linux-android35");
        auto tBad = Agni::AndroidApiQualifiedTriple("arm64", 19);
        assert(!tBad && tBad.error().m_Reason == "android_api_conflict");
        auto tBadArch = Agni::AndroidApiQualifiedTriple("riscv64", 28);
        assert(!tBadArch && tBadArch.error().m_Reason == "android_abi_mismatch");
    }

    // 2. Shared library plan checks
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        auto res = Agni::PlanAndroidLink(opts);
        assert(res.has_value());
        assert(res->m_ApiQualifiedTriple == "aarch64-linux-android28");
        assert(res->m_Soname == "libagni_core.so");
        assert(Contains(res->m_Arguments, "--target=aarch64-linux-android28"));
        assert(Contains(res->m_Arguments, "-shared"));
        assert(Contains(res->m_Arguments, "-fvisibility=hidden"));
        assert(Contains(res->m_Arguments, "-soname=libagni_core.so"));
        assert(Contains(res->m_Arguments, "max-page-size=16384"));
        assert(Contains(res->m_Arguments, "defs"));
        assert(Contains(res->m_Arguments, "--build-id=sha1"));
        assert(Contains(res->m_Arguments, "--version-script="));
        assert(!Contains(res->m_Arguments, "-nostdlib"));
        assert(!Contains(res->m_Arguments, "dynamic-linker"));
        assert(Contains(res->m_Environment.m_UnsetVars, "ANDROID_NDK_HOME"));
        assert(Contains(res->m_Environment.m_UnsetVars, "INCLUDE"));
    }

    // 3. Static archive plan checks
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_Kind = Agni::AndroidProductKind::StaticArchive;
        opts.m_Output = k_Temp / "libagni_core.a";
        opts.m_ArchiveStagingDir = k_Temp / "ar-flat";
        auto res = Agni::PlanAndroidLink(opts);
        assert(res.has_value());
        assert(Contains(res->m_Arguments, "rcsD"));
        assert(!Contains(res->m_Arguments, "-shared"));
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
        auto res = Agni::PlanAndroidLink(opts);
        assert(!res && res.error().m_Reason == "android_operation_unsupported");
    }

    // 5. Negative controls: LTO / PGO / Coverage / Sanitizers
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_LtoEnabled = true;
        auto res = Agni::PlanAndroidLink(opts);
        assert(!res && res.error().m_Reason == "android_operation_unsupported");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_PgoEnabled = true;
        auto res = Agni::PlanAndroidLink(opts);
        assert(!res && res.error().m_Reason == "android_operation_unsupported");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_Sanitize = "address";
        auto res = Agni::PlanAndroidLink(opts);
        assert(!res && res.error().m_Reason == "android_operation_unsupported");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_ExtraLinkerArgs.push_back("-flto=thin");
        auto res = Agni::PlanAndroidLink(opts);
        assert(!res && res.error().m_Reason == "android_operation_unsupported");
    }

    // 6. Negative controls: wrong machine, glibc CRT, PT_INTERP, GNU script, COFF lib, NDK stub, bad page size
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_X64Obj); // x64 into arm64
        auto res = Agni::PlanAndroidLink(opts);
        assert(!res && res.error().m_Reason == "android_abi_mismatch");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_Objects.push_back("/usr/lib/Scrt1.o");
        auto res = Agni::PlanAndroidLink(opts);
        assert(!res && res.error().m_Reason == "android_link_input");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_Objects.push_back("sysroot/usr/lib/aarch64-linux-android/28/libandroid.so");
        auto res = Agni::PlanAndroidLink(opts);
        assert(!res && res.error().m_Reason == "android_link_input");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_ExtraLinkerArgs.push_back("--dynamic-linker=/lib/ld-linux-aarch64.so.1");
        auto res = Agni::PlanAndroidLink(opts);
        assert(!res && res.error().m_Reason == "android_link_input");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_ExtraLinkerArgs.push_back("-T");
        opts.m_ExtraLinkerArgs.push_back("custom.ld");
        auto res = Agni::PlanAndroidLink(opts);
        assert(!res && res.error().m_Reason == "android_link_input");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_ExtraLinkerArgs.push_back("kernel32.lib");
        auto res = Agni::PlanAndroidLink(opts);
        assert(!res && res.error().m_Reason == "android_link_input");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_ExtraLinkerArgs.push_back("-z,max-page-size=4096");
        auto res = Agni::PlanAndroidLink(opts);
        assert(!res && res.error().m_Reason == "android_page_alignment");
    }
    {
        auto opts = MakeBaseSharedOptions(k_Temp, k_ArmObj);
        opts.m_Target.m_ApiLevel = 0;
        opts.m_ExplicitApiRequired = true;
        auto res = Agni::PlanAndroidLink(opts);
        assert(!res && res.error().m_Reason == "android_api_conflict");
    }

    // 7. Strip path separation & sidecar repair helpers
    {
        const Fs::path k_So = k_Temp / "libagni_core.so";
        auto badStrip = Agni::PlanAndroidStrip(k_Temp / "llvm-strip.exe", k_So, k_So);
        assert(!badStrip && badStrip.error().m_Reason == "android_link_input");

        auto bundle = Agni::ResolveAndroidBundlePaths(k_So, true, k_Temp / "agni_core.h");
        assert(bundle.m_PackagedStripped != bundle.m_UnstrippedSymbols);
        auto missing = Agni::MissingAndroidSidecars(bundle, true, true, true, true);
        assert(missing.size() == 5);
    }

    // 8. Verify header ABI fingerprint check
    {
        const Fs::path k_Hdr = k_Temp / "agni_core.h";
        assert(Agni::TryWriteWholeFile(k_Hdr, "extern const uint32_t AGNI_CORE_AGNI_ABI_deadbeef;\n").has_value());
        assert(Agni::VerifyAndroidHeaderAbiFingerprint(k_Hdr, "AGNI_CORE_AGNI_ABI_deadbeef").has_value());
        auto mismatch = Agni::VerifyAndroidHeaderAbiFingerprint(k_Hdr, "AGNI_CORE_AGNI_ABI_other");
        assert(!mismatch && mismatch.error().m_Reason == "android_abi_mismatch");
    }

    // 9. Verify GNU/Linux CrossLinkPlan rejects Android (kept 100% intact for Linux only)
    {
        Agni::CrossLinkOptions gnu;
        gnu.m_Target.m_Os = "android";
        gnu.m_Target.m_Arch = "arm64";
        gnu.m_Target.m_Triple = "aarch64-linux-android28";
        gnu.m_Output = k_Temp / "libx.so";
        auto res = Agni::PlanCrossLink(gnu);
        assert(!res);
    }

    Fs::remove_all(k_Temp, ec);
    std::cout << "A3_LINK_PLAN_TESTS: OK\n";
    return 0;
}
