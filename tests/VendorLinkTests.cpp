// Vendored C link inputs + notices (history.md#vendored-c step 6 slice 1, D-C32):
// VendorLinkInputs / WriteThirdPartyNotices over a fake installed vendor root.
// Usage: agni-vendor-link-tests <work_dir>
#include "link/CrossLinkPlan.hpp"
#include "link/VendorNotices.hpp"
#include "link/WindowsCtor.hpp"
#include "platform/VendorCatalog.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Fs = std::filesystem;

namespace
{
auto Failures() -> int&
{
    static int count = 0;
    return count;
}

void Expect(const char* name, bool condition, const std::string& detail = {})
{
    std::printf("%s %s\n", condition ? "ok  " : "FAIL", name);
    if (!condition)
    {
        ++Failures();
        if (!detail.empty())
        {
            std::printf("  %s\n", detail.c_str());
        }
    }
}

void Write(const Fs::path& path, const std::string& text)
{
    std::error_code ec;
    Fs::create_directories(path.parent_path(), ec);
    Expect("create parent directory", !ec, ec.message());
    std::ofstream(path, std::ios::binary) << text;
}

void Lib(const Fs::path& root, const std::string& name, const std::vector<std::string>& archives,
         const std::vector<std::string>& deps)
{
    std::string listed;
    std::string depends;
    for (const auto& archive : archives)
    {
        listed += archive + "\n";
        Write(root / name / archive, "!<arch>\n");
    }
    for (const auto& dep : deps)
    {
        depends += dep + "\n";
    }
    Write(root / name / "ARCHIVES", listed);
    Write(root / name / "DEPS", depends);
    Write(root / name / "NOTICE.txt", name + " license text\n");
}

auto Joined(const std::vector<std::string>& names) -> std::string
{
    std::string text;
    for (const auto& name : names)
    {
        text += (text.empty() ? "" : " ") + name;
    }
    return text;
}

auto ArchiveNames(const Agni::VendorLink& link) -> std::string
{
    std::vector<std::string> names;
    names.reserve(link.m_Archives.size());
    for (const auto& path : link.m_Archives)
    {
        names.push_back(path.filename().string());
    }
    return Joined(names);
}

void PushLe16(std::string& out, std::uint16_t v)
{
    const auto k_Val = static_cast<std::uint32_t>(v);
    out.push_back(static_cast<char>(k_Val & 0xFFU));
    out.push_back(static_cast<char>((k_Val >> 8U) & 0xFFU));
}

void PushLe32(std::string& out, std::uint32_t v)
{
    out.push_back(static_cast<char>(v & 0xFFU));
    out.push_back(static_cast<char>((v >> 8U) & 0xFFU));
    out.push_back(static_cast<char>((v >> 16U) & 0xFFU));
    out.push_back(static_cast<char>((v >> 24U) & 0xFFU));
}

auto MakeElfObj(std::uint16_t machine) -> std::string
{
    std::string obj(64, '\0');
    obj[0] = '\x7f';
    obj[1] = 'E';
    obj[2] = 'L';
    obj[3] = 'F';
    obj[4] = 2; // ELFCLASS64
    obj[5] = 1; // ELFDATA2LSB
    obj[16] = 1;
    const auto k_Machine = static_cast<std::uint32_t>(machine);
    obj[18] = static_cast<char>(k_Machine & 0xFFU);
    obj[19] = static_cast<char>((k_Machine >> 8U) & 0xFFU);
    return obj;
}

auto MakeCoffObj(std::uint16_t machine, std::string_view drectve = {}) -> std::string
{
    std::string obj;
    PushLe16(obj, machine);
    PushLe16(obj, drectve.empty() ? std::uint16_t{0} : std::uint16_t{1});
    PushLe32(obj, 0);
    PushLe32(obj, 0);
    PushLe32(obj, 0);
    PushLe16(obj, 0);
    PushLe16(obj, 0);
    if (!drectve.empty())
    {
        const std::string k_Name(".drectve", 8);
        obj += k_Name;
        PushLe32(obj, 0);
        PushLe32(obj, 0);
        PushLe32(obj, static_cast<std::uint32_t>(drectve.size()));
        PushLe32(obj, 60);
        PushLe32(obj, 0);
        PushLe32(obj, 0);
        PushLe16(obj, 0);
        PushLe16(obj, 0);
        PushLe32(obj, 0x00100A00U);
        obj.append(drectve.data(), drectve.size());
    }
    return obj;
}

auto MakeArchive(std::string_view memberName, std::string_view payload) -> std::string
{
    std::string ar = "!<arch>\n";
    std::string nameField(memberName);
    nameField.push_back('/');
    nameField.resize(16, ' ');
    std::string sizeField = std::to_string(payload.size());
    sizeField.resize(10, ' ');
    ar += nameField;
    ar += "0           0     0     644     ";
    ar += sizeField;
    ar += "`\n";
    ar.append(payload.data(), payload.size());
    if ((payload.size() & 1U) != 0U)
    {
        ar.push_back('\n');
    }
    return ar;
}

auto HasArg(const std::vector<std::string>& args, std::string_view needle) -> bool
{
    return std::find(args.begin(), args.end(), needle) != args.end();
}

auto HasArgPrefix(const std::vector<std::string>& args, std::string_view prefix) -> bool
{
    return std::any_of(args.begin(), args.end(),
                       [prefix](const std::string& a)
                       {
                           return a.starts_with(prefix);
                       });
}

void RunStrictVendorAndCrossLinkTests(const Fs::path& work)
{
    const Fs::path k_SdkVendor = work / "sdk-vendor";
    const std::string k_GnuObj = MakeCoffObj(0x8664U);
    const std::string k_MsvcObj = MakeCoffObj(0x8664U, "/DEFAULTLIB:\"LIBCMT\" /DEFAULTLIB:\"OLDNAMES\" ");
    const std::string k_Arm64CoffObj = MakeCoffObj(0xAA64U);
    const std::string k_ElfX64Obj = MakeElfObj(62);
    const std::string k_ElfArm64Obj = MakeElfObj(183);

    // Valid windows-x64-gnu strict vendor entry.
    const Fs::path k_GnuLib = k_SdkVendor / "windows-x64-gnu" / "sqlite";
    Write(k_GnuLib / "sqlite.a", MakeArchive("sqlite.o", k_GnuObj));
    Write(k_GnuLib / "ARCHIVES", "sqlite.a\n");
    Write(k_GnuLib / "DEPS", "");
    Write(k_GnuLib / "NOTICE.txt", "Public Domain\n");
    Write(k_GnuLib / "TARGET", "windows-x64-gnu x86_64-w64-windows-gnu ucrt\n");

    const auto k_StrictOk = Agni::VendorLinkInputsStrict({"sqlite"}, k_SdkVendor, "windows-x64-gnu",
                                                         "x86_64-w64-windows-gnu", "ucrt", "test-sdk-v1");
    Expect("strict windows-x64-gnu valid", k_StrictOk.m_Error.empty() && k_StrictOk.m_Archives.size() == 1,
           k_StrictOk.m_Error);

    // Missing SDK root refuses without host fallback and reports provider identity.
    const auto k_MissingSdk = Agni::VendorLinkInputsStrict({"sqlite"}, work / "absent-sdk", "windows-x64-gnu",
                                                           "x86_64-w64-windows-gnu", "ucrt", "bundled-sdk-missing");
    Expect("strict missing SDK refused with provider",
           !k_MissingSdk.m_Error.empty() && k_MissingSdk.m_Error.find("bundled-sdk-missing") != std::string::npos,
           k_MissingSdk.m_Error);

    // Missing NOTICE.txt refused.
    const Fs::path k_NoNotice = k_SdkVendor / "windows-x64-gnu" / "nonotice";
    Write(k_NoNotice / "nonotice.a", MakeArchive("n.o", k_GnuObj));
    Write(k_NoNotice / "ARCHIVES", "nonotice.a\n");
    Write(k_NoNotice / "DEPS", "");
    Write(k_NoNotice / "TARGET", "windows-x64-gnu x86_64-w64-windows-gnu ucrt\n");
    auto noNotice = Agni::VendorLinkInputsStrict({"nonotice"}, k_SdkVendor, "windows-x64-gnu", "x86_64-w64-windows-gnu",
                                                 "ucrt", "sdk-notice");
    Expect("strict missing NOTICE refused",
           !noNotice.m_Error.empty() && noNotice.m_Error.find("NOTICE.txt") != std::string::npos &&
               noNotice.m_Error.find("sdk-notice") != std::string::npos,
           noNotice.m_Error);

    // Empty whitespace NOTICE.txt refused.
    Write(k_NoNotice / "NOTICE.txt", "   \r\n");
    noNotice = Agni::VendorLinkInputsStrict({"nonotice"}, k_SdkVendor, "windows-x64-gnu", "x86_64-w64-windows-gnu",
                                            "ucrt", "sdk-notice");
    Expect("strict empty NOTICE refused",
           !noNotice.m_Error.empty() && noNotice.m_Error.find("NOTICE.txt") != std::string::npos, noNotice.m_Error);

    // Missing TARGET metadata refused in strict mode.
    const Fs::path k_NoTarget = k_SdkVendor / "windows-x64-gnu" / "untagged";
    Write(k_NoTarget / "u.a", MakeArchive("u.o", k_GnuObj));
    Write(k_NoTarget / "ARCHIVES", "u.a\n");
    Write(k_NoTarget / "DEPS", "");
    Write(k_NoTarget / "NOTICE.txt", "MIT\n");
    const auto k_Untagged =
        Agni::VendorLinkInputsStrict({"untagged"}, k_SdkVendor, "windows-x64-gnu", {}, {}, "sdk-tag");
    Expect("strict missing TARGET refused",
           !k_Untagged.m_Error.empty() && k_Untagged.m_Error.find("TARGET") != std::string::npos &&
               k_Untagged.m_Error.find("sdk-tag") != std::string::npos,
           k_Untagged.m_Error);

    // Profile / triple / ABI mismatch refused.
    const auto k_BadTriple = Agni::VendorLinkInputsStrict({"sqlite"}, k_SdkVendor, "windows-x64-gnu",
                                                          "aarch64-w64-windows-gnu", "ucrt", "sdk-t");
    Expect("strict triple mismatch refused",
           !k_BadTriple.m_Error.empty() && k_BadTriple.m_Error.find("triple") != std::string::npos,
           k_BadTriple.m_Error);
    const auto k_BadAbi = Agni::VendorLinkInputsStrict({"sqlite"}, k_SdkVendor, "windows-x64-gnu",
                                                       "x86_64-w64-windows-gnu", "msvc", "sdk-a");
    Expect("strict ABI mismatch refused",
           !k_BadAbi.m_Error.empty() && k_BadAbi.m_Error.find("ABI/CRT") != std::string::npos, k_BadAbi.m_Error);

    // Spoofed MSVC archive copied into windows-x64-gnu rejected via .drectve /DEFAULTLIB scan.
    const Fs::path k_Spoofed = k_SdkVendor / "windows-x64-gnu" / "spoofed";
    Write(k_Spoofed / "spoofed.a", MakeArchive("msvc.obj", k_MsvcObj));
    Write(k_Spoofed / "ARCHIVES", "spoofed.a\n");
    Write(k_Spoofed / "DEPS", "");
    Write(k_Spoofed / "NOTICE.txt", "MIT\n");
    Write(k_Spoofed / "TARGET", "windows-x64-gnu x86_64-w64-windows-gnu ucrt\n");
    const auto k_SpoofRes = Agni::VendorLinkInputsStrict({"spoofed"}, k_SdkVendor, "windows-x64-gnu",
                                                         "x86_64-w64-windows-gnu", "ucrt", "sdk-spoof");
    Expect("strict rejects MSVC /DEFAULTLIB archive in windows-x64-gnu",
           !k_SpoofRes.m_Error.empty() && k_SpoofRes.m_Error.find("DEFAULTLIB") != std::string::npos &&
               k_SpoofRes.m_Error.find("sdk-spoof") != std::string::npos,
           k_SpoofRes.m_Error);

    // Key=value TARGET metadata + ELF machine validation for linux-arm64.
    const Fs::path k_ArmVendor = k_SdkVendor / "linux-arm64" / "zlib";
    Write(k_ArmVendor / "libz.a", MakeArchive("z.o", k_ElfArm64Obj));
    Write(k_ArmVendor / "ARCHIVES", "libz.a\n");
    Write(k_ArmVendor / "DEPS", "");
    Write(k_ArmVendor / "NOTICE.txt", "zlib license\n");
    Write(k_ArmVendor / "TARGET", "profile=linux-arm64 triple=aarch64-unknown-linux-gnu abi=glibc\n");
    const auto k_ArmOk = Agni::VendorLinkInputsStrict({"zlib"}, k_SdkVendor, "linux-arm64", "aarch64-unknown-linux-gnu",
                                                      "glibc", "sdk-arm");
    Expect("strict linux-arm64 key=value valid", k_ArmOk.m_Error.empty() && k_ArmOk.m_Archives.size() == 1,
           k_ArmOk.m_Error);

    // Wrong ELF machine in linux-arm64 refused.
    Write(k_ArmVendor / "libz.a", MakeArchive("z.o", k_ElfX64Obj));
    const auto k_ArmBad = Agni::VendorLinkInputsStrict({"zlib"}, k_SdkVendor, "linux-arm64",
                                                       "aarch64-unknown-linux-gnu", "glibc", "sdk-arm");
    Expect("strict linux-arm64 rejects EM_X86_64 archive",
           !k_ArmBad.m_Error.empty() && k_ArmBad.m_Error.find("183") != std::string::npos, k_ArmBad.m_Error);

    // Thin archive rejected in strict mode.
    Write(k_ArmVendor / "libz.a", "!<thin>\n");
    const auto k_ThinBad = Agni::VendorLinkInputsStrict({"zlib"}, k_SdkVendor, "linux-arm64",
                                                        "aarch64-unknown-linux-gnu", "glibc", "sdk-thin");
    Expect("strict rejects thin archive",
           !k_ThinBad.m_Error.empty() && k_ThinBad.m_Error.find("thin") != std::string::npos, k_ThinBad.m_Error);

    // Empty archive and unrecognized member rejected in strict mode.
    Write(k_ArmVendor / "libz.a", "!<arch>\n");
    const auto k_EmptyBad = Agni::VendorLinkInputsStrict({"zlib"}, k_SdkVendor, "linux-arm64",
                                                         "aarch64-unknown-linux-gnu", "glibc", "sdk-empty");
    Expect("strict rejects empty archive",
           !k_EmptyBad.m_Error.empty() && k_EmptyBad.m_Error.find("no object members") != std::string::npos,
           k_EmptyBad.m_Error);

    Write(k_ArmVendor / "libz.a", MakeArchive("junk.o", "not-an-object-at-all-0123456789"));
    const auto k_JunkBad = Agni::VendorLinkInputsStrict({"zlib"}, k_SdkVendor, "linux-arm64",
                                                        "aarch64-unknown-linux-gnu", "glibc", "sdk-junk");
    Expect("strict rejects unrecognized archive member",
           !k_JunkBad.m_Error.empty() && k_JunkBad.m_Error.find("unrecognized") != std::string::npos,
           k_JunkBad.m_Error);

    // COFF BigObj with MSVC /DEFAULTLIB directive (NUL-terminated) in windows-x64-gnu rejected.
    const auto k_MakeBigObj = [](std::uint16_t machine, std::string_view drectve) -> std::string
    {
        std::string obj;
        PushLe16(obj, 0x0000U); // Sig1
        PushLe16(obj, 0xFFFFU); // Sig2
        PushLe16(obj, 2U);      // Version = 2 (BigObj)
        PushLe16(obj, machine); // Machine at offset 6
        obj.resize(44, '\0');
        PushLe32(obj, drectve.empty() ? 0U : 1U); // NumberOfSections at offset 44
        obj.resize(56, '\0');
        if (!drectve.empty())
        {
            obj += std::string(".drectve", 8);
            PushLe32(obj, 0);
            PushLe32(obj, 0);
            PushLe32(obj, static_cast<std::uint32_t>(drectve.size()));
            PushLe32(obj, 96);
            PushLe32(obj, 0);
            PushLe32(obj, 0);
            PushLe16(obj, 0);
            PushLe16(obj, 0);
            PushLe32(obj, 0x00100A00U);
            obj.append(drectve.data(), drectve.size());
        }
        return obj;
    };
    const std::string k_BigMsvcObj =
        k_MakeBigObj(0x8664U, std::string_view("/DEFAULTLIB:LIBCMT\0/DEFAULTLIB:OLDNAMES\0", 39));
    Write(k_Spoofed / "spoofed.a", MakeArchive("big.obj", k_BigMsvcObj));
    const auto k_BigSpoof = Agni::VendorLinkInputsStrict({"spoofed"}, k_SdkVendor, "windows-x64-gnu",
                                                         "x86_64-w64-windows-gnu", "ucrt", "sdk-big");
    Expect("strict rejects BigObj MSVC /DEFAULTLIB with NUL delimiter",
           !k_BigSpoof.m_Error.empty() && k_BigSpoof.m_Error.find("DEFAULTLIB:LIBCMT") != std::string::npos &&
               k_BigSpoof.m_Error.find("OLDNAMES") == std::string::npos,
           k_BigSpoof.m_Error);

    // Valid standalone COFF BigObj accepted by CoffGnu validation.
    const Fs::path k_BigGnuObjPath = work / "big_gnu.obj";
    Write(k_BigGnuObjPath, k_MakeBigObj(0x8664U, {}));

    // SanitizedCrossLinkEnv strips LINK and _LINK_.
    const auto k_Env = Agni::SanitizedCrossLinkEnv({"PKG_CONFIG_EXTRA", "LINK", "_LINK_"});
    Expect("env strips LINK", HasArg(k_Env.m_UnsetVars, "LINK"));
    Expect("env strips _LINK_", HasArg(k_Env.m_UnsetVars, "_LINK_"));
    Expect("env strips PKG_CONFIG_EXTRA", HasArg(k_Env.m_UnsetVars, "PKG_CONFIG_EXTRA"));

    // CrossLinkPlan ElfGnu x86_64 and aarch64.
    const Fs::path k_ResDir = work / "resource-dir";
    const Fs::path k_LinuxSysroot = work / "linux-sysroot";
    const Fs::path k_LinuxLib = k_LinuxSysroot / "lib";
    for (const char* crt : {"Scrt1.o", "crti.o", "crtbeginS.o", "crtendS.o", "crtn.o"})
    {
        Write(k_LinuxLib / crt, k_ElfX64Obj);
    }
    const Fs::path k_X64ObjPath = work / "main_x64.o";
    const Fs::path k_Arm64ObjPath = work / "main_arm64.o";
    Write(k_X64ObjPath, k_ElfX64Obj);
    Write(k_Arm64ObjPath, k_ElfArm64Obj);

    Agni::CrossLinkOptions elfOpts;
    elfOpts.m_Flavor = Agni::CrossLinkFlavor::ElfGnu;
    elfOpts.m_Target = {"linux-x64", "x86_64-unknown-linux-gnu", "linux", "x86_64", ""};
    elfOpts.m_Kind = Agni::CrossProductKind::Executable;
    elfOpts.m_Tools = {work / "clang", work / "ld.lld", work / "llvm-ar"};
    elfOpts.m_Sdk = {k_LinuxSysroot, {k_LinuxLib}, ""};
    elfOpts.m_ResourceDir = k_ResDir;
    elfOpts.m_Objects = {k_X64ObjPath.string()};
    elfOpts.m_Output = work / "app-x64";
    elfOpts.m_ValidateInputMachines = true;
    auto elfX64 = Agni::PlanCrossLink(elfOpts);
    Expect("ElfGnu x64 plan ok", elfX64.has_value(), elfX64 ? "" : elfX64.error());
    if (elfX64)
    {
        Expect("ElfGnu x64 has --no-default-config", HasArg(elfX64->m_Arguments, "--no-default-config"));
        Expect("ElfGnu x64 has -resource-dir", HasArgPrefix(elfX64->m_Arguments, "-resource-dir="));
        Expect("ElfGnu x64 has -nostartfiles", HasArg(elfX64->m_Arguments, "-nostartfiles"));
        Expect("ElfGnu x64 has x64 interp",
               HasArg(elfX64->m_Arguments, "--dynamic-linker=/lib64/ld-linux-x86-64.so.2"));
    }

    // ElfGnu DSO omits Scrt1.o.
    elfOpts.m_Kind = Agni::CrossProductKind::SharedLibrary;
    elfOpts.m_Output = work / "libfoo.so";
    auto elfDso = Agni::PlanCrossLink(elfOpts);
    Expect("ElfGnu DSO plan ok", elfDso.has_value(), elfDso ? "" : elfDso.error());
    if (elfDso)
    {
        Expect("ElfGnu DSO omits Scrt1.o", std::none_of(elfDso->m_Arguments.begin(), elfDso->m_Arguments.end(),
                                                        [](const std::string& a)
                                                        {
                                                            return a.find("Scrt1.o") != std::string::npos;
                                                        }));
    }

    // ElfGnu rejects builder/host RPATHs (including -Wl,-rpath-link, and -R / -Wl,-R aliases).
    elfOpts.m_Kind = Agni::CrossProductKind::Executable;
    for (const char* badRp : {"-rpath=/home/builder/lib", "-Wl,-rpath-link,/home/builder/lib", "-R/home/builder/lib",
                              "-Wl,-R,/home/builder/lib"})
    {
        elfOpts.m_ExtraLinkerArgs = {badRp};
        auto elfBadRpath = Agni::PlanCrossLink(elfOpts);
        Expect("ElfGnu rejects host RPATH alias",
               !elfBadRpath && elfBadRpath.error().find("RPATH") != std::string::npos,
               elfBadRpath ? std::string(badRp) : elfBadRpath.error());
    }
    elfOpts.m_ExtraLinkerArgs = {"-rpath=$ORIGIN/../lib"};
    auto elfOriginRpath = Agni::PlanCrossLink(elfOpts);
    Expect("ElfGnu allows $ORIGIN RPATH", elfOriginRpath.has_value(), elfOriginRpath ? "" : elfOriginRpath.error());
    elfOpts.m_ExtraLinkerArgs.clear();

    // ElfGnu aarch64 plan + machine mismatch rejection.
    elfOpts.m_Target = {"linux-arm64", "aarch64-unknown-linux-gnu", "linux", "aarch64", ""};
    elfOpts.m_Objects = {k_Arm64ObjPath.string()};
    elfOpts.m_Output = work / "app-arm64";
    auto elfArm = Agni::PlanCrossLink(elfOpts);
    Expect("ElfGnu arm64 plan ok", elfArm.has_value(), elfArm ? "" : elfArm.error());
    if (elfArm)
    {
        Expect("ElfGnu arm64 has aarch64 interp",
               HasArg(elfArm->m_Arguments, "--dynamic-linker=/lib/ld-linux-aarch64.so.1"));
    }
    elfOpts.m_Objects = {k_X64ObjPath.string()};
    const auto k_ElfMismatch = Agni::PlanCrossLink(elfOpts);
    Expect("ElfGnu arm64 rejects x64 obj", !k_ElfMismatch.has_value());

    // CrossLinkPlan CoffGnu (Windows x64 GNU/UCRT).
    const Fs::path k_CoffX64ObjPath = work / "dir with space, comma" / "münch_x64.o";
    const Fs::path k_CoffArm64ObjPath = work / "bad_arm64.o";
    Write(k_CoffX64ObjPath, k_GnuObj);
    Write(k_CoffArm64ObjPath, k_Arm64CoffObj);

    Agni::CrossLinkOptions coffOpts;
    coffOpts.m_Flavor = Agni::CrossLinkFlavor::CoffGnu;
    coffOpts.m_Target = {"windows-x64-gnu", "x86_64-w64-windows-gnu", "windows", "x86_64", ""};
    coffOpts.m_Kind = Agni::CrossProductKind::SharedLibrary;
    coffOpts.m_Tools = {work / "clang.exe", work / "ld.lld.exe", work / "llvm-ar.exe"};
    coffOpts.m_Sdk = {work / "mingw-sysroot", {work / "mingw-sysroot" / "lib"}, ""};
    coffOpts.m_ResourceDir = k_ResDir;
    coffOpts.m_Objects = {k_CoffX64ObjPath.string()};
    coffOpts.m_Output = work / "out.dll";
    coffOpts.m_ImportLibOutput = work / "out.dll.a";
    coffOpts.m_DefFile = work / "out.def";
    coffOpts.m_ValidateInputMachines = true;
    auto coffDll = Agni::PlanCrossLink(coffOpts);
    Expect("CoffGnu DLL plan ok", coffDll.has_value(), coffDll ? "" : coffDll.error());
    if (coffDll)
    {
        Expect("CoffGnu has --no-default-config", HasArg(coffDll->m_Arguments, "--no-default-config"));
        Expect("CoffGnu has gnu target", HasArg(coffDll->m_Arguments, "--target=x86_64-w64-windows-gnu"));
        Expect("CoffGnu has -resource-dir", HasArgPrefix(coffDll->m_Arguments, "-resource-dir="));
        Expect("CoffGnu has -shared", HasArg(coffDll->m_Arguments, "-shared"));
        Expect("CoffGnu has -nodefaultlibs", HasArg(coffDll->m_Arguments, "-nodefaultlibs"));
        Expect("CoffGnu has --out-implib", HasArgPrefix(coffDll->m_Arguments, "-Wl,--out-implib,"));
        Expect("CoffGnu has -lucrt", HasArg(coffDll->m_Arguments, "-lucrt"));
        Expect("CoffGnu has -lmingw32", HasArg(coffDll->m_Arguments, "-lmingw32"));
        Expect("CoffGnu has -lmingwex", HasArg(coffDll->m_Arguments, "-lmingwex"));
        Expect("CoffGnu has -lkernel32", HasArg(coffDll->m_Arguments, "-lkernel32"));
        Expect("CoffGnu has -lsynchronization", HasArg(coffDll->m_Arguments, "-lsynchronization"));
        Expect("CoffGnu has no --dynamic-linker", std::none_of(coffDll->m_Arguments.begin(), coffDll->m_Arguments.end(),
                                                               [](const std::string& a)
                                                               {
                                                                   return a.find("dynamic-linker") != std::string::npos;
                                                               }));
        Expect("CoffGnu has no --build-id", std::none_of(coffDll->m_Arguments.begin(), coffDll->m_Arguments.end(),
                                                         [](const std::string& a)
                                                         {
                                                             return a.find("build-id") != std::string::npos;
                                                         }));
        Expect("CoffGnu has no -fPIC", !HasArg(coffDll->m_Arguments, "-fPIC"));
        Expect("CoffGnu has no /DEFAULTLIB", std::none_of(coffDll->m_Arguments.begin(), coffDll->m_Arguments.end(),
                                                          [](const std::string& a)
                                                          {
                                                              return a.find("DEFAULTLIB") != std::string::npos;
                                                          }));
    }

    // CoffGnu rejects lld-link.exe, MSVC flags, .lib inputs, ELF flags, wrong machine, MSVC triple.
    auto badLinker = coffOpts;
    badLinker.m_Tools.m_Lld = work / "lld-link.exe";
    Expect("CoffGnu rejects lld-link", !Agni::PlanCrossLink(badLinker).has_value());

    auto badMsvcFlag = coffOpts;
    badMsvcFlag.m_ExtraLinkerArgs = {"/DEFAULTLIB:libcmt.lib"};
    Expect("CoffGnu rejects /DEFAULTLIB", !Agni::PlanCrossLink(badMsvcFlag).has_value());

    auto badElfFlag = coffOpts;
    badElfFlag.m_ExtraLinkerArgs = {"-Wl,--dynamic-linker,/lib64/ld-linux-x86-64.so.2"};
    Expect("CoffGnu rejects ELF --dynamic-linker", !Agni::PlanCrossLink(badElfFlag).has_value());

    auto badLibInput = coffOpts;
    badLibInput.m_Objects = {"foo.lib"};
    Expect("CoffGnu rejects .lib input", !Agni::PlanCrossLink(badLibInput).has_value());

    auto badCoffMachine = coffOpts;
    badCoffMachine.m_Objects = {k_CoffArm64ObjPath.string()};
    Expect("CoffGnu rejects ARM64 COFF", !Agni::PlanCrossLink(badCoffMachine).has_value());

    auto badElfObj = coffOpts;
    badElfObj.m_Objects = {k_X64ObjPath.string()};
    Expect("CoffGnu rejects ELF obj", !Agni::PlanCrossLink(badElfObj).has_value());

    auto bigGnuOpts = coffOpts;
    bigGnuOpts.m_Objects = {k_BigGnuObjPath.string()};
    Expect("CoffGnu accepts AMD64 BigObj", Agni::PlanCrossLink(bigGnuOpts).has_value());

    // CoffGnu static archive uses deterministic llvm-ar qcsDL.
    Agni::CrossLinkOptions coffArOpts = coffOpts;
    coffArOpts.m_Kind = Agni::CrossProductKind::StaticArchive;
    coffArOpts.m_Output = work / "libtest.a";
    auto coffAr = Agni::PlanCrossLink(coffArOpts);
    Expect("CoffGnu archive plan ok", coffAr.has_value(), coffAr ? "" : coffAr.error());
    if (coffAr)
    {
        Expect("CoffGnu archive uses qcsDL", HasArg(coffAr->m_Arguments, "qcsDL"));
    }

    // WindowsCtor emits AMD64 COFF with .CRT$XCU preserved.
    const std::string k_CtorObj = Agni::LinkInternal::MakeWindowsMarkExecutableCtorObj();
    Expect("WindowsCtor AMD64 magic and .CRT$XCU",
           k_CtorObj.size() > 100 && static_cast<unsigned char>(k_CtorObj[0]) == 0x64U &&
               static_cast<unsigned char>(k_CtorObj[1]) == 0x86U && k_CtorObj.find(".CRT$XCU") != std::string::npos);
}
auto Run(int argc, const char* const* argv) -> int
{
    if (argc != 2)
    {
        return 2;
    }
    std::error_code ec;
    const Fs::path k_Work = Fs::absolute(argv[1], ec);
    if (ec)
    {
        std::fprintf(stderr, "vendor_link: %s\n", ec.message().c_str());
        return 1;
    }
    Fs::remove_all(k_Work, ec);
    if (ec)
    {
        std::fprintf(stderr, "vendor_link: %s\n", ec.message().c_str());
        return 1;
    }
    const Fs::path k_Root = k_Work / "lib" / "crux" / "vendor";
    Lib(k_Root, "aws-lc", {"aws-lc-ssl-5.12.0.a", "aws-lc-5.12.0.a"}, {});
    Lib(k_Root, "nghttp2", {"nghttp2-1.66.0.a"}, {});
    Lib(k_Root, "c-ares", {"c-ares-1.34.5.a"}, {});
    Lib(k_Root, "curl", {"curl-8.14.1.a"}, {"aws-lc", "nghttp2", "c-ares"});
    Lib(k_Root, "zlib-ng", {"zlib-ng-2.2.4.a"}, {});
    Lib(k_Root, "loop-a", {"loop-a-1.0.a"}, {"loop-b"});
    Lib(k_Root, "loop-b", {"loop-b-1.0.a"}, {"loop-a"});

    // Used -> each archive once, every lib before its deps.
    auto link = Agni::VendorLinkInputs({"curl"}, k_Root);
    Expect("curl closure", link.m_Error.empty() && Joined(link.m_Libs) == "curl aws-lc nghttp2 c-ares",
           link.m_Error + Joined(link.m_Libs));
    Expect("curl archives ordered",
           ArchiveNames(link) == "curl-8.14.1.a aws-lc-ssl-5.12.0.a aws-lc-5.12.0.a "
                                 "nghttp2-1.66.0.a c-ares-1.34.5.a",
           ArchiveNames(link));
    link = Agni::VendorLinkInputs({"nghttp2", "curl", "zlib-ng", "curl", "nghttp2"}, k_Root);
    // Order among independent libs is any valid one (deterministic for a given input); the rule
    // is each once + users before deps.
    Expect("shared dep once, after its user",
           link.m_Error.empty() && Joined(link.m_Libs) == "zlib-ng curl aws-lc c-ares nghttp2" &&
               link.m_Archives.size() == 6,
           link.m_Error + Joined(link.m_Libs));
    // Unused -> nothing, and no file access at all (missing root is fine).
    link = Agni::VendorLinkInputs({}, k_Work / "no-such-root");
    Expect("unused -> no archives", link.m_Error.empty() && link.m_Libs.empty() && link.m_Archives.empty());
    link = Agni::VendorLinkInputs({"zlib-ng"}, k_Root);
    Expect("unrelated lib alone", Joined(link.m_Libs) == "zlib-ng" && ArchiveNames(link) == "zlib-ng-2.2.4.a");
    // Refusals.
    link = Agni::VendorLinkInputs({"openssl"}, k_Root);
    Expect("unknown lib refused", !link.m_Error.empty() && link.m_Archives.empty(), link.m_Error);
    link = Agni::VendorLinkInputs({"../curl"}, k_Root);
    Expect("path-like name refused", link.m_Error.find("invalid") != std::string::npos, link.m_Error);
    link = Agni::VendorLinkInputs({"loop-a"}, k_Root);
    Expect("dependency cycle refused", link.m_Error.find("cycle") != std::string::npos, link.m_Error);
    Write(k_Root / "broken" / "DEPS", "");
    Write(k_Root / "broken" / "ARCHIVES", "missing-1.0.a\n");
    link = Agni::VendorLinkInputs({"broken"}, k_Root);
    Expect("listed archive missing refused", link.m_Error.find("missing") != std::string::npos, link.m_Error);

    // Notices beside the output only when a vendored lib links.
    const Fs::path k_Out = k_Work / "out" / "app.exe";
    Fs::create_directories(k_Out.parent_path(), ec);
    Expect("create output directory", !ec, ec.message());
    std::string error;
    const Fs::path k_NoticesFile = k_Out.parent_path() / "app.exe.THIRD_PARTY_NOTICES.txt";
    Expect("notices named after the output (D-C34)", Agni::ThirdPartyNoticesPath(k_Out) == k_NoticesFile);
    Expect("no libs -> ok", Agni::WriteThirdPartyNotices(k_Out, {}, k_Root, error));
    const bool k_HasInitialNotices = Fs::exists(k_NoticesFile, ec);
    Expect("no libs -> no notices file", !ec && !k_HasInitialNotices, ec.message());
    link = Agni::VendorLinkInputs({"curl"}, k_Root);
    Expect("notices written", Agni::WriteThirdPartyNotices(k_Out, link.m_Libs, k_Root, error), error);
    std::ostringstream text;
    {
        // Closed before remove_all: Windows refuses to delete an open file.
        const std::ifstream k_In(k_NoticesFile, std::ios::binary);
        text << k_In.rdbuf();
    }
    const auto k_NoticesValid = [](std::string_view notices, std::string_view appName,
                                   const std::vector<std::pair<std::string, std::string>>& sections,
                                   const std::vector<std::string>& forbidden) -> bool
    {
        if (notices.find("linked into " + std::string(appName)) == std::string_view::npos)
        {
            return false;
        }
        size_t previous = 0;
        bool hasPrevious = false;
        for (const auto& section : sections)
        {
            const std::string k_Header = "==== " + section.first + " ====\n";
            const size_t k_At = notices.find(k_Header);
            if (k_At == std::string_view::npos)
            {
                return false;
            }
            if (notices.find(k_Header, k_At + k_Header.size()) != std::string_view::npos)
            {
                return false;
            }
            if (notices.find(k_Header + section.second) != k_At)
            {
                return false;
            }
            if (hasPrevious && k_At <= previous)
            {
                return false;
            }
            previous = k_At;
            hasPrevious = true;
        }
        for (const auto& name : forbidden)
        {
            if (notices.find(name) != std::string_view::npos)
            {
                return false;
            }
        }
        return true;
    };
    const std::vector<std::pair<std::string, std::string>> k_ExpectedCurlNotices{
        {"curl", "curl license text\n"},
        {"aws-lc", "aws-lc license text\n"},
        {"nghttp2", "nghttp2 license text\n"},
        {"c-ares", "c-ares license text\n"},
    };
    const std::vector<std::string> k_ForbiddenCurlNotices{"zlib-ng"};
    const auto k_Notices = text.str();
    Expect("notices name app + every lib once in order",
           k_NoticesValid(k_Notices, "app.exe", k_ExpectedCurlNotices, k_ForbiddenCurlNotices), k_Notices);
    // Negative controls: omitting any single section (including the last) or reversing order must fail.
    for (size_t drop = 0; drop < k_ExpectedCurlNotices.size(); ++drop)
    {
        std::string omitted = "Third-party software linked into app.exe.\n";
        for (size_t i = 0; i < k_ExpectedCurlNotices.size(); ++i)
        {
            if (i != drop)
            {
                omitted += "\n==== " + k_ExpectedCurlNotices[i].first + " ====\n" + k_ExpectedCurlNotices[i].second;
            }
        }
        Expect("notices negative control: missing section fails",
               !k_NoticesValid(omitted, "app.exe", k_ExpectedCurlNotices, k_ForbiddenCurlNotices),
               k_ExpectedCurlNotices[drop].first);
    }
    std::string reversed = "Third-party software linked into app.exe.\n";
    for (const size_t k_Idx : {size_t{1}, size_t{0}, size_t{2}, size_t{3}})
    {
        reversed += "\n==== " + k_ExpectedCurlNotices[k_Idx].first + " ====\n" + k_ExpectedCurlNotices[k_Idx].second;
    }
    Expect("notices negative control: reversed order fails",
           !k_NoticesValid(reversed, "app.exe", k_ExpectedCurlNotices, k_ForbiddenCurlNotices));
    const std::string k_Duplicated = k_Notices + "\n==== c-ares ====\nc-ares license text\n";
    Expect("notices negative control: duplicate section fails",
           !k_NoticesValid(k_Duplicated, "app.exe", k_ExpectedCurlNotices, k_ForbiddenCurlNotices));
    const std::string k_WithForbidden = k_Notices + "\n==== zlib-ng ====\nzlib-ng license text\n";
    Expect("notices negative control: forbidden lib fails",
           !k_NoticesValid(k_WithForbidden, "app.exe", k_ExpectedCurlNotices, k_ForbiddenCurlNotices));
    // A rebuild without vendored code retires our notices, never a file someone else wrote.
    Expect("no libs again -> ok", Agni::WriteThirdPartyNotices(k_Out, {}, k_Root, error), error);
    const bool k_HasStaleNotices = Fs::exists(k_NoticesFile, ec);
    Expect("stale agni notices removed", !ec && !k_HasStaleNotices, ec.message());
    Write(k_NoticesFile, "my own notes\n");
    Expect("foreign file -> ok", Agni::WriteThirdPartyNotices(k_Out, {}, k_Root, error), error);
    const bool k_HasForeignNotices = Fs::exists(k_NoticesFile, ec);
    Expect("foreign file kept", !ec && k_HasForeignNotices, ec.message());
    // Depth bound has its own message (not "invalid name").
    for (int i = 0; i < 70; ++i)
    {
        Write(k_Root / ("deep" + std::to_string(i)) / "DEPS", "deep" + std::to_string(i + 1) + "\n");
    }
    link = Agni::VendorLinkInputs({"deep0"}, k_Root);
    Expect("depth limit refused", link.m_Error.find("deeper than 64") != std::string::npos, link.m_Error);
    Expect("vendor root beside bin",
           Agni::VendorRootFor(Fs::path("C:/t/bin/agni.exe")) == Fs::path("C:/t/lib/agni/vendor"));

    RunStrictVendorAndCrossLinkTests(k_Work);

    if (Failures() != 0)
    {
        std::printf("vendor_link: %d failed\n", Failures());
        return 1;
    }
    Fs::remove_all(k_Work, ec);
    if (ec)
    {
        std::fprintf(stderr, "vendor_link: %s\n", ec.message().c_str());
        return 1;
    }
    std::printf("vendor_link: ok\n");
    return 0;
}
} // namespace

// NOLINTNEXTLINE(misc-const-correctness) -- Standard C++ main signature requires char**.
auto main(int argc, char** argv) -> int
{
    return Run(argc, argv);
}
