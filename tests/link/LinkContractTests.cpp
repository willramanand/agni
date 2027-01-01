#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/Products.hpp"
#include "link/CoffInspection.hpp"
#include "link/CrossLinkPlan.hpp"
#include "link/DevDeps.hpp"
#include "link/DevIndex.hpp"
#include "link/DevPartition.hpp"
#include "link/DevRetention.hpp"
#include "link/ElfInspection.hpp"
#include "link/LinkOptions.hpp"
#include "link/LinkPlan.hpp"
#include "link/ResponseFile.hpp"
#include "link/StdBundle.hpp"
#include "link/ThinLto.hpp"
#include "link/VendorNotices.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace
{
namespace Fs = std::filesystem;

void Require(bool ok, const char* context)
{
    if (!ok)
    {
        std::fprintf(stderr, "link contract failed at %s\n", context);
        std::exit(EXIT_FAILURE);
    }
}

void CheckMetadata(const Fs::path& root)
{
    const Agni::Digest k_Secret = Agni::HashBytes("link contract fixture");
    std::vector<Agni::StdBundleMember> members;
    for (const std::string k_Data : {"even", "odd"})
    {
        const auto k_File = root / (k_Data + ".o");
        const auto k_Wrote = Agni::TryWriteWholeFile(k_File, k_Data);
        Require(k_Wrote.has_value(), "write member");
        members.push_back({Agni::HashBytes(k_Data), Agni::ProductDigest(k_Secret, k_Data), k_File});
    }
    const auto k_BundleKey = Agni::StdBundleKey(k_Secret, "x86_64-unknown-linux-gnu", "x86_64", members);
    const std::string k_BundleKeyHex = Agni::ToHex(k_BundleKey);
    const auto k_Bundle = Agni::WriteStdBundleArchive(k_Secret, members, root / "bundle.a", false);
    if (!k_Bundle)
    {
        std::fprintf(stderr, "link contract failed at archive emission\n");
        std::exit(EXIT_FAILURE);
    }
    const auto& bundleRef = *k_Bundle;
    const std::string k_Meta = Agni::FormatStdBundleMeta(k_Secret, k_BundleKeyHex, bundleRef);
    Agni::DevDepsKeyInput deps;
    deps.m_Triple = "x86_64-pc-windows-msvc";
    deps.m_Arch = "x86_64";
    deps.m_DebugName = "lines";
    deps.m_LinkerIdentity = "test linker";
    deps.m_RuntimeFp = "runtime";
    deps.m_Int128Fp = "builtins";
    deps.m_SystemLinks = {"b", "a", "b"};
    deps.m_StdMembers = members;
    deps.m_VendorMembers = {{"z.lib", "z", {}}, {"a.lib", "a", {}}};
    deps.m_IncludeRuntime = true;
    const auto k_Key = Agni::DevDepsKey(k_Secret, deps);
    const std::string k_Key32 = Agni::ToHex(k_Key).substr(0, 32U);
    const Agni::DevDepsMeta k_Pair{bundleRef, {members.front().m_ProductDigest, 4}};
    const auto k_Sidecar = Agni::FormatDevDepsMeta(k_Secret, k_Key32, k_Pair);
    // Captured before extracting the native linker. The data is synthetic,
    // path-independent and identical on both supported hosts.
    Require(k_BundleKeyHex == "f508a1bbe75a2054aa29e69c9a84abc2720c243f56cf3b0be036e0ca2d4673ac", "bundle key");
    Require(Agni::ToHex(bundleRef.m_Digest) == "6493d76c384b28a737fe9e4cf62b1e1f48c90240c889f7ba9954511e42448e0c",
            "archive bytes");
    Require(k_Meta.starts_with("agni-std-bundle-meta-2\n") &&
                k_Meta.find("\nkey " + k_BundleKeyHex + "\n") != std::string::npos,
            "bundle metadata");
    const auto k_ParsedMeta = Agni::ParseStdBundleMeta(k_Secret, k_BundleKeyHex, k_Meta);
    Require(k_ParsedMeta.has_value() && k_ParsedMeta->m_Size == bundleRef.m_Size &&
                Agni::DigestEqual(k_ParsedMeta->m_Digest, bundleRef.m_Digest),
            "bundle metadata round-trip");
    Require(Agni::ToHex(k_Key) == "46ebad7a5efe1bba31ea498691ad75dc30dd196f5a2d4f8882c78ab6fd4b2768", "dev deps key");
    Require(k_Sidecar.starts_with("agni-dev-deps-meta-2\n") &&
                k_Sidecar.find("\nkey " + k_Key32 + "\n") != std::string::npos,
            "dev deps metadata");
    const auto k_ParsedSidecar = Agni::ParseDevDepsMeta(k_Secret, k_Key32, k_Sidecar);
    Require(k_ParsedSidecar.has_value() && k_ParsedSidecar->m_Dll.m_Size == k_Pair.m_Dll.m_Size &&
                k_ParsedSidecar->m_Implib.m_Size == k_Pair.m_Implib.m_Size &&
                Agni::DigestEqual(k_ParsedSidecar->m_Dll.m_Digest, k_Pair.m_Dll.m_Digest) &&
                Agni::DigestEqual(k_ParsedSidecar->m_Implib.m_Digest, k_Pair.m_Implib.m_Digest),
            "dev deps metadata round-trip");
    Require(Agni::MatchesCachedProduct(k_Secret, nullptr, root / "bundle.a", bundleRef.m_Size, bundleRef),
            "verified archive");
    Require(!Agni::MatchesCachedProduct(k_Secret, nullptr, root / "bundle.a", bundleRef.m_Size - 1, bundleRef),
            "archive read bound");
    auto stale = bundleRef;
    ++stale.m_Size;
    Require(!Agni::MatchesCachedProduct(k_Secret, nullptr, root / "bundle.a", stale.m_Size, stale),
            "recorded size mismatch");
    const auto k_Wrong = Agni::HashBytes("different key");
    Require(!Agni::ParseStdBundleMeta(k_Wrong, k_BundleKeyHex, k_Meta), "bundle under wrong key");
    Require(!Agni::ParseDevDepsMeta(k_Wrong, k_Key32, k_Sidecar), "pair under wrong key");
    const std::string k_OtherBundleKey = "0000000000000000000000000000000000000000000000000000000000000000";
    const std::string k_OtherDepsKey = "11111111111111111111111111111111";
    Require(!Agni::ParseStdBundleMeta(k_Secret, k_OtherBundleKey, k_Meta),
            "bundle metadata copied to another logical key rejected");
    Require(!Agni::ParseDevDepsMeta(k_Secret, k_OtherDepsKey, k_Sidecar),
            "dev deps metadata copied to another logical key rejected");
    deps.m_SystemLinks = {"a", "b"};
    std::swap(deps.m_StdMembers.front(), deps.m_StdMembers.back());
    std::swap(deps.m_VendorMembers.front(), deps.m_VendorMembers.back());
    Require(Agni::DevDepsKey(k_Secret, deps) == k_Key, "normalized dependency order");
    const auto k_Wrote = Agni::TryWriteWholeFile(members.back().m_Path, "bad");
    Require(k_Wrote.has_value(), "overwrite member");
    Require(!Agni::WriteStdBundleArchive(k_Secret, members, root / "stale.a", false), "same-size stale member");
}

void CheckQuoting(const Fs::path& root)
{
    Require(Agni::ResponseFileArgument("") == "\"\"", "empty argument");
    Require(Agni::ResponseFileArgument("a b") == "\"a b\"", "spaces");
    Require(Agni::ResponseFileArgument("a\\") == "\"a\\\\\"", "trailing backslash");
    Require(Agni::ResponseFileArgument("a\\\"b") == "\"a\\\\\\\"b\"", "escaped quote");
#ifdef _WIN32
    Require(Agni::ResponseFileArgument("a\\b") == "\"a\\b\"", "Windows path");
#else
    Require(Agni::ResponseFileArgument("a\\b") == "\"a\\\\b\"", "GNU path");
#endif
    // Explicit flavor overrides must be host-independent (GNU rules for Clang/LLD even on Windows).
    Require(Agni::ResponseFileArgument("C:\\dir with space,1\\a.o", Agni::ResponseFileFlavor::Gnu) ==
                "\"C:\\\\dir with space,1\\\\a.o\"",
            "explicit GNU quoting");
    Require(Agni::ResponseFileArgument("C:\\dir with space,1\\a.o", Agni::ResponseFileFlavor::Windows) ==
                "\"C:\\dir with space,1\\a.o\"",
            "explicit Windows quoting");
    // UTF-8 Unicode path preserved verbatim inside GNU response file.
    const std::string k_Unicode = "dir/sp ace,日本語/a.o";
    Require(Agni::ResponseFileArgument(k_Unicode, Agni::ResponseFileFlavor::Gnu) == "\"" + k_Unicode + "\"",
            "GNU quoting Unicode + comma + space");
    // Force a response file write and verify GNU escaping and UTF-8 bytes.
    std::vector<std::string> bigArgs{"clang", "--target=aarch64-unknown-linux-gnu"};
    for (int i = 0; i < 600; ++i)
    {
        bigArgs.push_back("/tmp/sp ace,日本語/obj_" + std::to_string(i) + "_padding_padding_padding_padding.o");
    }
    const Fs::path k_Rsp = root / "gnu-test.rsp";
    auto rspRes = Agni::WithResponseFile(bigArgs, k_Rsp, Agni::ResponseFileFlavor::Gnu);
    Require(rspRes.has_value() && rspRes->size() == 2 && (*rspRes)[1] == "@" + k_Rsp.string(),
            "long args use response file");
    auto rspBytes = Agni::TryReadWholeFile(k_Rsp);
    Require(rspBytes.has_value() && rspBytes->find("sp ace,日本語") != std::string::npos,
            "response file preserves UTF-8 Unicode/space/comma");
}

void AppendLe16(std::string& out, std::uint16_t v)
{
    const auto k_U = static_cast<unsigned int>(v);
    out.push_back(static_cast<char>(k_U & 0xFFU));
    out.push_back(static_cast<char>((k_U >> 8U) & 0xFFU));
}

void AppendLe32(std::string& out, std::uint32_t v)
{
    out.push_back(static_cast<char>(v & 0xFFU));
    out.push_back(static_cast<char>((v >> 8U) & 0xFFU));
    out.push_back(static_cast<char>((v >> 16U) & 0xFFU));
    out.push_back(static_cast<char>((v >> 24U) & 0xFFU));
}

void AppendLe64(std::string& out, std::uint64_t v)
{
    AppendLe32(out, static_cast<std::uint32_t>(v & 0xFFFFFFFFULL));
    AppendLe32(out, static_cast<std::uint32_t>((v >> 32U) & 0xFFFFFFFFULL));
}

auto MakeSyntheticElfObject(std::uint16_t machine) -> std::string
{
    std::string obj;
    obj.reserve(64);
    obj.append("\x7f"
               "ELF",
               4);
    obj.push_back(static_cast<char>(Agni::k_ElfClass64));
    obj.push_back(static_cast<char>(Agni::k_ElfData2Lsb));
    obj.push_back(1); // EV_CURRENT
    obj.append(9, '\0');
    AppendLe16(obj, Agni::k_ElfTypeRel);
    AppendLe16(obj, machine);
    AppendLe32(obj, 1);
    obj.resize(64, '\0');
    obj[52] = 64;
    obj[53] = 0;
    return obj;
}

auto MakeSyntheticCoffObject(std::uint16_t machine) -> std::string
{
    const auto k_U = static_cast<unsigned int>(machine);
    std::string obj(20, '\0');
    obj[0] = static_cast<char>(k_U & 0xFFU);
    obj[1] = static_cast<char>((k_U >> 8U) & 0xFFU);
    return obj;
}

void AppendArMember(std::string& ar, std::string_view name, std::string_view payload)
{
    char hdr[60];
    std::memset(hdr, ' ', sizeof(hdr));
    std::memcpy(hdr, name.data(), std::min<std::size_t>(name.size(), 16));
    hdr[16] = '0';
    hdr[28] = '0';
    hdr[34] = '0';
    // NOLINTNEXTLINE(bugprone-not-null-terminated-result): fixed ar mode field
    std::memcpy(hdr + 40, "100644", 6);
    const std::string k_Sz = std::to_string(payload.size());
    // NOLINTNEXTLINE(bugprone-not-null-terminated-result): fixed ar size field
    std::memcpy(hdr + 48, k_Sz.data(), std::min<std::size_t>(k_Sz.size(), 10));
    hdr[58] = '`';
    hdr[59] = '\n';
    ar.append(hdr, sizeof(hdr));
    ar.append(payload);
    if ((payload.size() & 1U) != 0U)
    {
        ar.push_back('\n');
    }
}

auto MakeSyntheticElfDynamic(std::uint16_t machine, std::string_view interp, std::string_view soname,
                             const std::vector<std::string>& needed, std::string_view runpath, bool includeBuildId)
    -> std::string
{
    std::string dynstr;
    dynstr.push_back('\0');
    const auto k_AddStr = [&](std::string_view s) -> std::uint64_t
    {
        const std::uint64_t k_Off = dynstr.size();
        dynstr.append(s);
        dynstr.push_back('\0');
        return k_Off;
    };
    std::vector<std::pair<std::uint64_t, std::uint64_t>> dynEntries;
    dynEntries.reserve(needed.size() + 5);
    for (const auto& n : needed)
    {
        dynEntries.emplace_back(1ULL /*DT_NEEDED*/, k_AddStr(n));
    }
    if (!soname.empty())
    {
        dynEntries.emplace_back(14ULL /*DT_SONAME*/, k_AddStr(soname));
    }
    if (!runpath.empty())
    {
        dynEntries.emplace_back(29ULL /*DT_RUNPATH*/, k_AddStr(runpath));
    }

    std::string noteBytes;
    if (includeBuildId)
    {
        AppendLe32(noteBytes, 4); // namesz = "GNU\0"
        AppendLe32(noteBytes, 4); // descsz
        AppendLe32(noteBytes, 3); // NT_GNU_BUILD_ID
        noteBytes.append("GNU\0", 4);
        noteBytes.append("\x01\x02\x03\x04", 4);
    }

    std::string interpBytes;
    if (!interp.empty())
    {
        interpBytes.append(interp);
        interpBytes.push_back('\0');
    }

    std::uint16_t phnum = 2; // PT_LOAD + PT_DYNAMIC
    if (!interpBytes.empty())
    {
        ++phnum;
    }
    if (!noteBytes.empty())
    {
        ++phnum;
    }

    const std::uint64_t k_Phoff = 64;
    const std::uint64_t k_DataStart = k_Phoff + static_cast<std::uint64_t>(phnum) * 56ULL;
    const std::uint64_t k_InterpOff = k_DataStart;
    const std::uint64_t k_NoteOff = k_InterpOff + interpBytes.size();
    const std::uint64_t k_DynstrOff = k_NoteOff + noteBytes.size();
    dynEntries.emplace_back(5ULL /*DT_STRTAB*/, 0x1000ULL + k_DynstrOff);
    dynEntries.emplace_back(10ULL /*DT_STRSZ*/, dynstr.size());
    dynEntries.emplace_back(0ULL /*DT_NULL*/, 0ULL);

    const std::uint64_t k_DynOff = k_DynstrOff + dynstr.size();
    std::string dynBytes;
    for (const auto& [k_Tag, k_Val] : dynEntries)
    {
        AppendLe64(dynBytes, k_Tag);
        AppendLe64(dynBytes, k_Val);
    }
    const std::uint64_t k_TotalSize = k_DynOff + dynBytes.size();

    std::string elf;
    elf.reserve(static_cast<std::size_t>(k_TotalSize));
    elf.append("\x7f"
               "ELF",
               4);
    elf.push_back(static_cast<char>(Agni::k_ElfClass64));
    elf.push_back(static_cast<char>(Agni::k_ElfData2Lsb));
    elf.push_back(1);
    elf.append(9, '\0');
    AppendLe16(elf, Agni::k_ElfTypeDyn);
    AppendLe16(elf, machine);
    AppendLe32(elf, 1);
    AppendLe64(elf, 0x1000ULL);
    AppendLe64(elf, k_Phoff);
    AppendLe64(elf, 0);
    AppendLe32(elf, 0);
    AppendLe16(elf, 64);
    AppendLe16(elf, 56);
    AppendLe16(elf, phnum);
    AppendLe16(elf, 0);
    AppendLe16(elf, 0);
    AppendLe16(elf, 0);

    const auto k_AppendPhdr =
        [&](std::uint32_t type, std::uint64_t offset, std::uint64_t vaddr, std::uint64_t size, std::uint64_t align)
    {
        AppendLe32(elf, type);
        AppendLe32(elf, 4); // PF_R
        AppendLe64(elf, offset);
        AppendLe64(elf, vaddr);
        AppendLe64(elf, vaddr);
        AppendLe64(elf, size);
        AppendLe64(elf, size);
        AppendLe64(elf, align);
    };
    k_AppendPhdr(1 /*PT_LOAD*/, 0, 0x1000ULL, k_TotalSize, 0x1000ULL);
    k_AppendPhdr(2 /*PT_DYNAMIC*/, k_DynOff, 0x1000ULL + k_DynOff, dynBytes.size(), 8);
    if (!interpBytes.empty())
    {
        k_AppendPhdr(3 /*PT_INTERP*/, k_InterpOff, 0x1000ULL + k_InterpOff, interpBytes.size(), 1);
    }
    if (!noteBytes.empty())
    {
        k_AppendPhdr(4 /*PT_NOTE*/, k_NoteOff, 0x1000ULL + k_NoteOff, noteBytes.size(), 4);
    }
    elf.append(interpBytes);
    elf.append(noteBytes);
    elf.append(dynstr);
    elf.append(dynBytes);
    return elf;
}

auto ArgIndex(const std::vector<std::string>& args, std::string_view needle) -> std::ptrdiff_t
{
    for (std::size_t i = 0; i < args.size(); ++i)
    {
        if (args[i] == needle)
        {
            return static_cast<std::ptrdiff_t>(i);
        }
    }
    return -1;
}

void CheckCrossLinkPlan(const Fs::path& root)
{
    // Host-triple guard: never replay host captured link/archive lines for foreign targets.
    const std::string_view k_HostTriple = Agni::NativeHostTriple();
    const std::string k_ForeignTriple =
        k_HostTriple == "aarch64-unknown-linux-gnu" ? "x86_64-unknown-linux-gnu" : "aarch64-unknown-linux-gnu";
    Require(!Agni::LinkCommand({"a.o"}, root / "out", root / "f.rsp", {}, k_ForeignTriple).has_value(),
            "LinkCommand refuses foreign triple replay");
    Require(!Agni::SharedLinkCommand({"a.o"}, root / "out.so", root / "f.rsp", {}, k_ForeignTriple).has_value(),
            "SharedLinkCommand refuses foreign triple replay");
    Require(!Agni::ArchiveCommand({"a.o"}, root / "out.a", root / "f.rsp", k_ForeignTriple).has_value(),
            "ArchiveCommand refuses foreign triple replay");

    // ReleaseLinkArguments honors target OS (never emits /OPT:NOICF for Linux target from Windows host).
    const auto k_LinuxRelArgs = Agni::ReleaseLinkArguments("linux", 0);
    Require(std::find(k_LinuxRelArgs.begin(), k_LinuxRelArgs.end(), "/OPT:NOICF") == k_LinuxRelArgs.end(),
            "ReleaseLinkArguments(linux, 0) never emits /OPT:NOICF");

    // Env sanitization strips include/lib/pkg-config vars including custom PKG_CONFIG_* vars.
    const auto k_Env =
        Agni::SanitizedCrossLinkEnv({"CPATH", "PKG_CONFIG_CUSTOM_FOO", "PATH", "HOME", "PKG_CONFIG_PATH"});
    const auto k_HasUnset = [&](std::string_view name)
    {
        return std::find(k_Env.m_UnsetVars.begin(), k_Env.m_UnsetVars.end(), name) != k_Env.m_UnsetVars.end();
    };
    Require(k_HasUnset("CPATH") && k_HasUnset("CPLUS_INCLUDE_PATH") && k_HasUnset("LIBRARY_PATH") &&
                k_HasUnset("INCLUDE") && k_HasUnset("LIB") && k_HasUnset("PKG_CONFIG_PATH") &&
                k_HasUnset("PKG_CONFIG_LIBDIR") && k_HasUnset("PKG_CONFIG_SYSROOT_DIR") &&
                k_HasUnset("PKG_CONFIG_CUSTOM_FOO"),
            "SanitizedCrossLinkEnv strips forbidden vars");
    Require(!k_HasUnset("PATH") && !k_HasUnset("HOME"), "SanitizedCrossLinkEnv keeps PATH/HOME");

    // Reject COFF lld-link.
    Require(!Agni::IsGnuElfLinkerPath("C:/Program Files/LLVM/bin/lld-link.exe"), "reject lld-link.exe");
    Require(!Agni::IsGnuElfLinkerPath("/usr/bin/ld64.lld"), "reject ld64.lld");
    Require(Agni::IsGnuElfLinkerPath("C:/Program Files/LLVM/bin/ld.lld.exe"), "accept ld.lld.exe");
    Require(Agni::IsGnuElfLinkerPath("/usr/bin/ld.lld-23"), "accept ld.lld-23");

    Agni::CrossLinkOptions base;
    base.m_Target = {"linux-arm64", "aarch64-unknown-linux-gnu", "linux", "aarch64", ""};
    base.m_Tools = {"C:/LLVM/bin/clang.exe", "C:/LLVM/bin/ld.lld.exe", "C:/LLVM/bin/llvm-ar.exe"};
    base.m_Sdk = {"C:/sdk/linux arm64,1", {"C:/sdk/linux arm64,1/usr/lib/aarch64-linux-gnu"}, ""};
    base.m_Objects = {"--whole-archive", "std-bundle.a", "--no-whole-archive", "panic.o", "builtins.a"};
    base.m_Output = root / "smoke";
    base.m_ResponseFile = root / "cross.rsp";
    base.m_AmbientEnvNames = {"PKG_CONFIG_EXTRA"};

    // 1. PIE executable
    auto pieRes = Agni::PlanCrossLink(base);
    Require(pieRes.has_value(), "PlanCrossLink PIE succeeds");
    const auto& pieArgs = pieRes->m_Arguments;
    Require(ArgIndex(pieArgs, "--no-default-config") > 0, "PIE has --no-default-config");
    Require(ArgIndex(pieArgs, "--target=aarch64-unknown-linux-gnu") > 0, "PIE has target triple");
    Require(ArgIndex(pieArgs, "-pie") > 0, "PIE has -pie");
    Require(ArgIndex(pieArgs, "--dynamic-linker=/lib/ld-linux-aarch64.so.1") > 0, "PIE has aarch64 interp");
    Require(ArgIndex(pieArgs, "--build-id=sha1") > 0, "PIE has build-id");
    Require(ArgIndex(pieArgs, "--sysroot=C:/sdk/linux arm64,1") > 0, "PIE has sysroot");
    Require(ArgIndex(pieArgs, "-LC:/sdk/linux arm64,1/usr/lib/aarch64-linux-gnu") > 0, "PIE has explicit -L root");
    Require(ArgIndex(pieArgs, "--ld-path=C:/LLVM/bin/ld.lld.exe") > 0, "PIE has explicit GNU ld.lld");
    const auto k_IdxWhole = ArgIndex(pieArgs, "--whole-archive");
    const auto k_IdxBundle = ArgIndex(pieArgs, "std-bundle.a");
    const auto k_IdxPanic = ArgIndex(pieArgs, "panic.o");
    const auto k_IdxBuiltins = ArgIndex(pieArgs, "builtins.a");
    Require(k_IdxWhole > 0 && k_IdxWhole < k_IdxBundle && k_IdxBundle < k_IdxPanic && k_IdxPanic < k_IdxBuiltins,
            "PIE preserves LinkInputs/LinkRuntime order");
    Require(std::find(pieRes->m_Environment.m_UnsetVars.begin(), pieRes->m_Environment.m_UnsetVars.end(),
                      "PKG_CONFIG_EXTRA") != pieRes->m_Environment.m_UnsetVars.end(),
            "PIE strips ambient PKG_CONFIG_EXTRA");

    // 2. Test executable
    auto testOpts = base;
    testOpts.m_Kind = Agni::CrossProductKind::TestExecutable;
    auto testRes = Agni::PlanCrossLink(testOpts);
    Require(testRes.has_value() && ArgIndex(testRes->m_Arguments, "-pie") > 0 &&
                ArgIndex(testRes->m_Arguments, "--dynamic-linker=/lib/ld-linux-aarch64.so.1") > 0,
            "PlanCrossLink TestExecutable uses PIE + interp");

    // 3. Shared library (DSO)
    auto soOpts = base;
    soOpts.m_Kind = Agni::CrossProductKind::SharedLibrary;
    soOpts.m_Output = root / "libapi.so";
    soOpts.m_Soname = "libapi.so";
    soOpts.m_VersionScript = root / "exports.map";
    auto soRes = Agni::PlanCrossLink(soOpts);
    Require(soRes.has_value(), "PlanCrossLink SharedLibrary succeeds");
    Require(ArgIndex(soRes->m_Arguments, "-shared") > 0, "DSO has -shared");
    Require(ArgIndex(soRes->m_Arguments, "-pie") < 0, "DSO omits -pie");
    Require(ArgIndex(soRes->m_Arguments, "--dynamic-linker=/lib/ld-linux-aarch64.so.1") < 0,
            "DSO omits dynamic linker");
    Require(ArgIndex(soRes->m_Arguments, "-soname=libapi.so") > 0, "DSO has soname");
    Require(ArgIndex(soRes->m_Arguments, "--version-script=" + (root / "exports.map").generic_string()) > 0,
            "DSO has version script");

    // Reject Windows COFF lld-link & COFF flags.
    auto badLinker = base;
    badLinker.m_Tools.m_Lld = "C:/LLVM/bin/lld-link.exe";
    Require(!Agni::PlanCrossLink(badLinker).has_value(), "PlanCrossLink rejects lld-link.exe");
    auto badFlag = base;
    badFlag.m_ExtraLinkerArgs = {"kernel32.lib"};
    Require(!Agni::PlanCrossLink(badFlag).has_value(), "PlanCrossLink rejects kernel32.lib");

    // 4. Deterministic static archive with flattened inputs (no nested opaque archives!)
    const Fs::path k_ArmObj = root / "arm_part.o";
    const Fs::path k_SubAr = root / "sub.a";
    const std::string k_ArmBytes = MakeSyntheticElfObject(Agni::k_ElfMachineAArch64);
    std::string subArBytes = "!<arch>\n";
    AppendArMember(subArBytes, "inner_arm.o/", k_ArmBytes);
    Require(Agni::TryWriteWholeFile(k_ArmObj, k_ArmBytes).has_value(), "write arm obj");
    Require(Agni::TryWriteWholeFile(k_SubAr, subArBytes).has_value(), "write sub archive");

    Agni::CrossLinkOptions arOpts;
    arOpts.m_Target = base.m_Target;
    arOpts.m_Kind = Agni::CrossProductKind::StaticArchive;
    arOpts.m_Tools = base.m_Tools;
    arOpts.m_Objects = {"--whole-archive", k_SubAr.string(), "--no-whole-archive", k_ArmObj.string()};
    arOpts.m_Output = root / "libapi.a";
    arOpts.m_ResponseFile = root / "ar.rsp";
    arOpts.m_ArchiveStagingDir = root / "ar-flat";
    arOpts.m_ValidateInputMachines = true;
    auto arRes = Agni::PlanCrossLink(arOpts);
    Require(arRes.has_value(), "PlanCrossLink StaticArchive flattens archive");
    Require(arRes->m_Arguments.size() == 5 && arRes->m_Arguments[1] == "rcsD",
            "StaticArchive uses llvm-ar rcsD with flattened .o members");
    Require(arRes->m_Arguments[3].ends_with(".o") && arRes->m_Arguments[4].ends_with(".o"),
            "StaticArchive contains only flattened objects");

    // Reject COFF llvm-lib/llvm-lib.exe archivers.
    auto llvmLibAr = arOpts;
    llvmLibAr.m_Tools.m_Archiver = "C:/LLVM/bin/llvm-lib.exe";
    Require(!Agni::PlanCrossLink(llvmLibAr).has_value(), "StaticArchive rejects llvm-lib.exe");
    llvmLibAr.m_Tools.m_Archiver = "/usr/bin/llvm-lib";
    Require(!Agni::PlanCrossLink(llvmLibAr).has_value(), "StaticArchive rejects llvm-lib");

    // Reject .a/.lib nesting without m_ArchiveStagingDir even when !m_ValidateInputMachines.
    auto nestedNoStage = arOpts;
    nestedNoStage.m_ArchiveStagingDir.clear();
    nestedNoStage.m_ValidateInputMachines = false;
    Require(!Agni::PlanCrossLink(nestedNoStage).has_value(),
            "StaticArchive rejects archive input without staging dir even when !ValidateInputMachines");

    // Strip --whole-archive/--no-whole-archive when m_ValidateInputMachines && no staging dir.
    auto markersOnly = arOpts;
    markersOnly.m_ArchiveStagingDir.clear();
    markersOnly.m_ValidateInputMachines = true;
    markersOnly.m_Objects = {"--whole-archive", k_ArmObj.string(), "--no-whole-archive"};
    auto markersRes = Agni::PlanCrossLink(markersOnly);
    Require(markersRes.has_value() && markersRes->m_Arguments.size() == 4 &&
                ArgIndex(markersRes->m_Arguments, "--whole-archive") < 0 &&
                ArgIndex(markersRes->m_Arguments, "--no-whole-archive") < 0,
            "StaticArchive strips whole-archive markers before validation");
}

void CheckOutputNaming()
{
    // Native default paths remain untouched.
    Agni::OutputNamingRequest nativeExe;
    nativeExe.m_ModuleName = "smoke";
    nativeExe.m_TargetName = "windows-x64";
    nativeExe.m_TargetOs = "windows";
    nativeExe.m_IsForeignTarget = false;
    Require(Agni::ResolveDefaultOutputPath(nativeExe).generic_string() == ".agni/build/smoke.exe",
            "native Windows exe path untouched");

    Agni::OutputNamingRequest nativeLinuxExe;
    nativeLinuxExe.m_ModuleName = "smoke";
    nativeLinuxExe.m_TargetName = "linux-x64";
    nativeLinuxExe.m_TargetOs = "linux";
    nativeLinuxExe.m_IsForeignTarget = false;
    Require(Agni::ResolveDefaultOutputPath(nativeLinuxExe).generic_string() == ".agni/build/smoke",
            "native Linux exe path untouched");

    // Foreign target paths isolate under .agni/build/<target>/<profile>/ with NO .exe on Linux ELF.
    Agni::OutputNamingRequest crossExe;
    crossExe.m_ModuleName = "smoke";
    crossExe.m_TargetName = "linux-arm64";
    crossExe.m_TargetOs = "linux";
    crossExe.m_Profile = "dev";
    crossExe.m_IsForeignTarget = true;
    Require(Agni::ResolveDefaultOutputPath(crossExe).generic_string() == ".agni/build/linux-arm64/dev/smoke",
            "cross Linux ARM64 exe has no .exe and is isolated");

    Agni::OutputNamingRequest crossSo = crossExe;
    crossSo.m_ModuleName = "api";
    crossSo.m_Profile = "release";
    crossSo.m_LibraryKind = "shared";
    Require(Agni::ResolveDefaultOutputPath(crossSo).generic_string() == ".agni/build/linux-arm64/release/libapi.so",
            "cross Linux ARM64 shared lib path");

    Agni::OutputNamingRequest crossAr = crossSo;
    crossAr.m_LibraryKind = "static";
    Require(Agni::ResolveDefaultOutputPath(crossAr).generic_string() == ".agni/build/linux-arm64/release/libapi.a",
            "cross Linux ARM64 static lib path");

    // Explicit destination conflict detection.
    Require(Agni::DetectOutputDestinationConflicts({
                                                       {"out/a", "linux-x64/dev", false},
                                                       {"out/b", "linux-arm64/dev", false},
                                                   })
                .has_value(),
            "distinct explicit destinations allowed");
    Require(!Agni::DetectOutputDestinationConflicts({
                                                        {"out/app", "linux-x64/dev", false},
                                                        {"./out/app", "linux-arm64/dev", false},
                                                    })
                 .has_value(),
            "duplicate explicit destination rejected");
    Require(!Agni::DetectOutputDestinationConflicts({
                                                        {"out/App", "windows-x64/dev", true},
                                                        {"out/app", "linux-arm64/dev", true},
                                                    })
                 .has_value(),
            "case-insensitive destination conflict rejected");
}

void CheckElfValidation()
{
    const std::string k_Pie = MakeSyntheticElfDynamic(Agni::k_ElfMachineAArch64, "/lib/ld-linux-aarch64.so.1", "",
                                                      {"libc.so.6"}, "$ORIGIN", true);
    Agni::ElfValidationExpectations pieExp;
    pieExp.m_ProductKind = "executable";
    pieExp.m_ExpectedMachine = Agni::k_ElfMachineAArch64;
    pieExp.m_ExpectedInterpreter = "/lib/ld-linux-aarch64.so.1";
    pieExp.m_RequireBuildId = true;
    pieExp.m_RequirePie = true;
    auto pieInfo = Agni::ValidateElfArtifact(k_Pie, pieExp);
    Require(pieInfo.has_value() && pieInfo->m_HasGnuBuildId && pieInfo->m_Needed.size() == 1 &&
                pieInfo->m_Needed[0] == "libc.so.6",
            "valid AArch64 PIE passes validation");

    // Wrong machine rejected.
    const std::string k_X64Pie =
        MakeSyntheticElfDynamic(Agni::k_ElfMachineX64, "/lib64/ld-linux-x86-64.so.2", "", {"libc.so.6"}, "", true);
    Require(!Agni::ValidateElfArtifact(k_X64Pie, pieExp).has_value(), "x86_64 PIE rejected when expecting AArch64");

    // Valid DSO passes; DSO with PT_INTERP rejected.
    const std::string k_Dso =
        MakeSyntheticElfDynamic(Agni::k_ElfMachineAArch64, "", "libapi.so", {"libc.so.6"}, "$ORIGIN", true);
    Agni::ElfValidationExpectations dsoExp;
    dsoExp.m_ProductKind = "shared";
    dsoExp.m_ExpectedMachine = Agni::k_ElfMachineAArch64;
    dsoExp.m_ExpectedSoname = "libapi.so";
    Require(Agni::ValidateElfArtifact(k_Dso, dsoExp).has_value(), "valid AArch64 DSO passes validation");
    Require(!Agni::ValidateElfArtifact(k_Pie, dsoExp).has_value(), "PIE with PT_INTERP rejected as DSO");

    // Contamination checks: Windows lib / host absolute path rejected.
    const std::string k_WinLib = MakeSyntheticElfDynamic(Agni::k_ElfMachineAArch64, "/lib/ld-linux-aarch64.so.1", "",
                                                         {"kernel32.lib"}, "", true);
    Require(!Agni::ValidateElfArtifact(k_WinLib, pieExp).has_value(), "Windows lib in DT_NEEDED rejected");
    const std::string k_HostPath = MakeSyntheticElfDynamic(Agni::k_ElfMachineAArch64, "/lib/ld-linux-aarch64.so.1", "",
                                                           {"libc.so.6"}, "/usr/lib/x86_64-linux-gnu", true);
    Require(!Agni::ValidateElfArtifact(k_HostPath, pieExp).has_value(), "host absolute DT_RUNPATH rejected");
    auto nativeExp = pieExp;
    nativeExp.m_ForbidAbsoluteRunpath = false;
    Require(Agni::ValidateElfArtifact(k_HostPath, nativeExp).has_value(),
            "native absolute DT_RUNPATH allowed when !m_ForbidAbsoluteRunpath");

    // Unresolved DT_STRTAB with DT_NEEDED/DT_SONAME/DT_RUNPATH must fail closed.
    std::string badStrtab;
    badStrtab.append("\x7f"
                     "ELF",
                     4);
    badStrtab.push_back(static_cast<char>(Agni::k_ElfClass64));
    badStrtab.push_back(static_cast<char>(Agni::k_ElfData2Lsb));
    badStrtab.push_back(1);
    badStrtab.append(9, '\0');
    AppendLe16(badStrtab, Agni::k_ElfTypeDyn);
    AppendLe16(badStrtab, Agni::k_ElfMachineAArch64);
    AppendLe32(badStrtab, 1);
    AppendLe64(badStrtab, 0x1000ULL);
    AppendLe64(badStrtab, 64ULL); // phoff
    AppendLe64(badStrtab, 0);
    AppendLe32(badStrtab, 0);
    AppendLe16(badStrtab, 64);
    AppendLe16(badStrtab, 56);
    AppendLe16(badStrtab, 1); // phnum = 1 (PT_DYNAMIC only, no PT_LOAD/PT_STRTAB mapping)
    AppendLe16(badStrtab, 0);
    AppendLe16(badStrtab, 0);
    AppendLe16(badStrtab, 0);
    const std::uint64_t k_BadDynOff = 64ULL + 56ULL;
    AppendLe32(badStrtab, 2 /*PT_DYNAMIC*/);
    AppendLe32(badStrtab, 4);
    AppendLe64(badStrtab, k_BadDynOff);
    AppendLe64(badStrtab, 0x1000ULL + k_BadDynOff);
    AppendLe64(badStrtab, 0x1000ULL + k_BadDynOff);
    AppendLe64(badStrtab, 64ULL);
    AppendLe64(badStrtab, 64ULL);
    AppendLe64(badStrtab, 8ULL);
    AppendLe64(badStrtab, 1ULL /*DT_NEEDED*/);
    AppendLe64(badStrtab, 1ULL);
    AppendLe64(badStrtab, 5ULL /*DT_STRTAB*/);
    AppendLe64(badStrtab, 0x9999000ULL); // unmapped
    AppendLe64(badStrtab, 10ULL /*DT_STRSZ*/);
    AppendLe64(badStrtab, 32ULL);
    AppendLe64(badStrtab, 0ULL /*DT_NULL*/);
    AppendLe64(badStrtab, 0ULL);
    auto badStrtabRes = Agni::InspectElf(badStrtab);
    Require(!badStrtabRes.has_value() && badStrtabRes.error().find("DT_STRTAB") != std::string::npos,
            "unresolved DT_STRTAB fails closed");

    // Archive member validation: mixed x64 + arm64 rejected naming offending member.
    std::string mixedAr = "!<arch>\n";
    AppendArMember(mixedAr, "good_arm.o/", MakeSyntheticElfObject(Agni::k_ElfMachineAArch64));
    AppendArMember(mixedAr, "bad_x64.o/", MakeSyntheticElfObject(Agni::k_ElfMachineX64));
    auto mixedRes = Agni::ValidateArchiveMachine(mixedAr, Agni::k_ElfMachineAArch64, "libmix.a", true);
    Require(!mixedRes.has_value() && mixedRes.error().find("bad_x64.o") != std::string::npos &&
                mixedRes.error().find("EM_X86_64") != std::string::npos,
            "mixed x64+arm64 archive rejected naming offending member");

    // GNU extended filename table (//) works and names offending member accurately.
    std::string longAr = "!<arch>\n";
    AppendArMember(longAr, "//", "very_long_offending_x86_64_member_name.o/\n");
    AppendArMember(longAr, "/0", MakeSyntheticElfObject(Agni::k_ElfMachineX64));
    auto longRes = Agni::ValidateArchiveMachine(longAr, Agni::k_ElfMachineAArch64, "liblong.a", true);
    Require(!longRes.has_value() &&
                longRes.error().find("very_long_offending_x86_64_member_name.o") != std::string::npos,
            "GNU long-name member reported on mismatch");

    // Nested archive rejected.
    std::string nestedAr = "!<arch>\n";
    AppendArMember(nestedAr, "inner.a/", "!<arch>\n");
    auto nestedRes = Agni::ValidateArchiveMachine(nestedAr, Agni::k_ElfMachineAArch64, "libouter.a", true);
    Require(!nestedRes.has_value() && nestedRes.error().find("nested") != std::string::npos &&
                nestedRes.error().find("inner.a") != std::string::npos,
            "nested opaque archive rejected naming inner.a");

    // COFF object inside ELF archive rejected.
    std::string coffInAr = "!<arch>\n";
    AppendArMember(coffInAr, "win_obj.obj/", MakeSyntheticCoffObject(0x8664U));
    auto coffRes = Agni::ValidateArchiveMachine(coffInAr, Agni::k_ElfMachineAArch64, "libwin.a", true);
    Require(!coffRes.has_value() && coffRes.error().find("win_obj.obj") != std::string::npos &&
                coffRes.error().find("COFF") != std::string::npos,
            "COFF member in ELF archive rejected");

    // Thin archive rejected.
    Require(!Agni::ValidateArchiveMachine("!<thin>\n", Agni::k_ElfMachineAArch64, "libthin.a", true).has_value(),
            "thin archive rejected");
}

auto ReadBe32(std::string_view bytes, std::size_t off) -> std::uint32_t
{
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[off])) << 24U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[off + 1])) << 16U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[off + 2])) << 8U) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[off + 3]));
}

auto ParseArchiveSymbolIndex(std::string_view archive) -> std::vector<std::string>
{
    Require(archive.size() >= 8U + 60U + 4U && archive.starts_with("!<arch>\n"), "archive header");
    const std::string_view k_Hdr = archive.substr(8U, 60U);
    Require(k_Hdr[0] == '/' && k_Hdr[1] == ' ', "COFF archive symbol member '/'");
    const std::string_view k_SizeStr = k_Hdr.substr(48U, 10U);
    std::size_t bodySize = 0;
    for (const char k_C : k_SizeStr)
    {
        if (k_C >= '0' && k_C <= '9')
        {
            bodySize = bodySize * 10U + static_cast<std::size_t>(k_C - '0');
        }
    }
    Require(8U + 60U + bodySize <= archive.size() && bodySize >= 4U, "archive symbol body bounds");
    const std::string_view k_Body = archive.substr(8U + 60U, bodySize);
    const std::uint32_t k_Count = ReadBe32(k_Body, 0U);
    std::size_t cursor = 4U + static_cast<std::size_t>(k_Count) * 4U;
    Require(cursor <= k_Body.size(), "archive symbol offsets bounds");
    std::vector<std::string> names;
    names.reserve(k_Count);
    for (std::uint32_t i = 0; i < k_Count; ++i)
    {
        const std::size_t k_Nul = k_Body.find('\0', cursor);
        Require(k_Nul != std::string_view::npos, "archive symbol NUL terminator");
        names.emplace_back(k_Body.substr(cursor, k_Nul - cursor));
        cursor = k_Nul + 1U;
    }
    std::sort(names.begin(), names.end());
    return names;
}

void AppendCoffSymbol(std::string& obj, std::string_view shortName, std::uint32_t value, std::uint16_t sectionNumber,
                      std::uint8_t storageClass)
{
    char sym[18];
    std::memset(sym, 0, sizeof(sym));
    std::memcpy(sym, shortName.data(), std::min<std::size_t>(shortName.size(), 8U));
    obj.append(sym, 8U);
    AppendLe32(obj, value);
    AppendLe16(obj, sectionNumber);
    AppendLe16(obj, 0U); // type
    obj.push_back(static_cast<char>(storageClass));
    obj.push_back(0); // aux count
}

auto MakeCoffWithSections(std::uint16_t numSections,
                          const std::vector<std::tuple<std::string_view, std::uint32_t, std::uint16_t>>& symbols)
    -> std::string
{
    const std::uint32_t k_SymOff = 20U + static_cast<std::uint32_t>(numSections) * 40U;
    std::string obj;
    obj.reserve(static_cast<std::size_t>(k_SymOff) + symbols.size() * 18U + 4U);
    AppendLe16(obj, 0x8664U); // IMAGE_FILE_MACHINE_AMD64
    AppendLe16(obj, numSections);
    AppendLe32(obj, 0U); // timestamp
    AppendLe32(obj, k_SymOff);
    AppendLe32(obj, static_cast<std::uint32_t>(symbols.size()));
    AppendLe16(obj, 0U); // optional header size
    AppendLe16(obj, 0U); // characteristics
    obj.resize(k_SymOff, '\0');
    if (numSections >= 0x8000U)
    {
        // Mark 1-based section 0x8000 as code (IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE).
        const std::size_t k_CodeSecOff = 20U + (static_cast<std::size_t>(0x8000U) - 1U) * 40U + 36U;
        obj[k_CodeSecOff] = static_cast<char>(0x20U);
        obj[k_CodeSecOff + 3U] = static_cast<char>(0x20U);
    }
    if (numSections >= 0xFEFFU)
    {
        // Mark 1-based section 0xFEFF as initialized data.
        const std::size_t k_DataSecOff = 20U + (static_cast<std::size_t>(0xFEFFU) - 1U) * 40U + 36U;
        obj[k_DataSecOff] = static_cast<char>(0x40U);
        obj[k_DataSecOff + 3U] = static_cast<char>(0x40U);
    }
    for (const auto& [k_Name, k_Val, k_Sec] : symbols)
    {
        AppendCoffSymbol(obj, k_Name, k_Val, k_Sec, 2U /*IMAGE_SYM_CLASS_EXTERNAL*/);
    }
    AppendLe32(obj, 4U); // empty COFF string table
    return obj;
}

void CheckCoffHighSectionIndices(const Fs::path& root)
{
    const std::string k_Coff = MakeCoffWithSections(0xFEFFU, {
                                                                 {"fn_hi", 0U, 0x8000U},
                                                                 {"dat_top", 0U, 0xFEFFU},
                                                                 {"abs_sym", 1U, 0xFFFFU},
                                                                 {"com_sym", 4U, 0x0000U},
                                                                 {"und_sym", 0U, 0x0000U},
                                                                 {"dbg_sym", 0U, 0xFFFEU},
                                                                 {"rsv_low", 0U, 0xFF00U},
                                                                 {"rsv_hi", 0U, 0xFFFDU},
                                                             });
    Agni::CoffSymbolSummary summary;
    Require(Agni::InspectCoffObject(k_Coff, summary), "inspect high-section COFF");
    Require(summary.m_DefinedCode == std::vector<std::string>{"fn_hi"}, "0x8000 code symbol preserved");
    const std::vector<std::string> k_ExpectedData{"abs_sym", "com_sym", "dat_top"};
    Require(summary.m_DefinedData == k_ExpectedData, "0xFEFF/abs/common data symbols preserved and sentinels ignored");
    Require(summary.m_Undefined == std::vector<std::string>{"und_sym"}, "undefined symbol preserved");

    // Archive index must expose the exact same defined externals as InspectCoffObject (CR-129/CR-130).
    const Agni::Digest k_Secret = Agni::HashBytes("high section coff fixture");
    const Fs::path k_ObjPath = root / "high-sec.obj";
    Require(Agni::TryWriteWholeFile(k_ObjPath, k_Coff).has_value(), "write high-section COFF");
    const std::vector<Agni::StdBundleMember> k_Members{
        {Agni::HashBytes(k_Coff), Agni::ProductDigest(k_Secret, k_Coff), k_ObjPath}};
    const Fs::path k_ArPath = root / "high-sec.lib";
    Require(Agni::WriteStdBundleArchive(k_Secret, k_Members, k_ArPath, true).has_value(),
            "write indexed COFF archive with high section indices");
    const auto k_ArBytes = Agni::TryReadWholeFile(k_ArPath);
    Require(k_ArBytes.has_value(), "read high-section archive");
    std::vector<std::string> expectedDefined = summary.m_DefinedCode;
    expectedDefined.insert(expectedDefined.end(), summary.m_DefinedData.begin(), summary.m_DefinedData.end());
    std::sort(expectedDefined.begin(), expectedDefined.end());
    Require(ParseArchiveSymbolIndex(*k_ArBytes) == expectedDefined,
            "archive symbol index matches InspectCoffObject defined externals");

    // Out-of-range high section index (0x8001 with only 1 section) must fail in both consumers.
    const std::string k_BadCoff = MakeCoffWithSections(1U, {{"oob", 0U, 0x8001U}});
    Agni::CoffSymbolSummary badSummary;
    Require(!Agni::InspectCoffObject(k_BadCoff, badSummary), "InspectCoffObject rejects out-of-range 0x8001");
    const Fs::path k_BadObjPath = root / "oob.obj";
    Require(Agni::TryWriteWholeFile(k_BadObjPath, k_BadCoff).has_value(), "write oob COFF");
    const std::vector<Agni::StdBundleMember> k_BadMembers{
        {Agni::HashBytes(k_BadCoff), Agni::ProductDigest(k_Secret, k_BadCoff), k_BadObjPath}};
    Require(!Agni::WriteStdBundleArchive(k_Secret, k_BadMembers, root / "oob.lib", true).has_value(),
            "WriteStdBundleArchive rejects out-of-range 0x8001");
}

struct ScopedEnv
{
    Agni::ProcessVariable m_Restore;

    ScopedEnv(const std::string& key, const std::string& value) : m_Restore(MakeRestore(key))
    {
        Require(Agni::ProcessVariable(key, value).Apply(), "apply scoped env var");
    }
    ScopedEnv(const ScopedEnv&) = delete;
    auto operator=(const ScopedEnv&) -> ScopedEnv& = delete;
    ScopedEnv(ScopedEnv&&) = delete;
    auto operator=(ScopedEnv&&) -> ScopedEnv& = delete;
    ~ScopedEnv()
    {
        (void)m_Restore.Apply();
    }

    static auto MakeRestore(const std::string& key) -> Agni::ProcessVariable
    {
        const auto k_Prev = Agni::TryEnvironmentValue(key.c_str());
        if (k_Prev && *k_Prev)
        {
            return Agni::ProcessVariable(key, **k_Prev);
        }
        return Agni::ProcessVariable(key);
    }
};

void CheckThinLtoLinkerCase(const Fs::path& root)
{
    const Fs::path k_Tools = root / "lto-tools";
    std::error_code ec;
    Fs::create_directories(k_Tools, ec);
    Require(!ec, "create lto-tools dir");
    const Fs::path k_UpperWin = Fs::absolute(k_Tools / "LLD-LINK.EXE");
    const Fs::path k_MixedElf = Fs::absolute(k_Tools / "Ld.Lld");
    const Fs::path k_Other = Fs::absolute(k_Tools / "link.exe");
    for (const auto& p : {k_UpperWin, k_MixedElf, k_Other})
    {
        Require(Agni::TryWriteWholeFile(p, "stub").has_value(), "write dummy linker");
    }
    const Fs::path k_Cache = root / "lto-cache";
    {
        const ScopedEnv k_Env("AGNI_LLD", k_UpperWin.string());
        Require(!Agni::ThinLtoLinkArguments("windows", k_Cache, 2, 4).empty(), "LLD-LINK.EXE gets Windows LTO args");
        Require(!Agni::ThinLtoLinkArguments("linux", k_Cache, 2, 4).empty(), "LLD-LINK.EXE gets Linux LTO args");
    }
    {
        const ScopedEnv k_Env("AGNI_LLD", k_MixedElf.string());
        Require(!Agni::ThinLtoLinkArguments("linux", k_Cache, 2, 4).empty(), "Ld.Lld gets Linux LTO args");
        Require(!Agni::ThinLtoLinkArguments("windows", k_Cache, 2, 4).empty(), "Ld.Lld gets Windows LTO args");
    }
    {
        const ScopedEnv k_Env("AGNI_LLD", k_Other.string());
        Require(Agni::ThinLtoLinkArguments("windows", k_Cache, 2, 4).empty(), "link.exe gets no Windows LTO args");
        Require(Agni::ThinLtoLinkArguments("linux", k_Cache, 2, 4).empty(), "link.exe gets no Linux LTO args");
    }
}

void CheckResponseFileEncoding(const Fs::path& root)
{
    const ScopedEnv k_Env("AGNI_INTERNAL_LINK_RSP_THRESHOLD", "0");
    const std::vector<std::string> k_Args{
        "lld-link.exe",
        "C:\\dir with space\\日本語\\a.o",
        "C:\\dir \"quoted\"\\",
        std::string("dir/raw\xE9/b.o"),
    };
    const Fs::path k_Rsp = root / "mixed-win.rsp";
    const auto k_Res = Agni::WithResponseFile(k_Args, k_Rsp, Agni::ResponseFileFlavor::Windows);
    Require(k_Res.has_value() && k_Res->size() == 2 && (*k_Res)[1] == "@" + k_Rsp.string(),
            "mixed args use response file");
    const auto k_Bytes = Agni::TryReadWholeFile(k_Rsp);
    Require(k_Bytes.has_value(), "read mixed response file");
    // Valid UTF-8 argument must survive verbatim even when another argument holds non-UTF-8 bytes.
    Require(k_Bytes->find("\"C:\\dir with space\\日本語\\a.o\"\n") != std::string::npos,
            "per-arg transcode preserves valid UTF-8 arg");
    Require(k_Bytes->find("\"C:\\dir \\\"quoted\\\"\\\\\"\n") != std::string::npos,
            "Windows quote + trailing backslash escaped");
}

void CheckVendorNotices(const Fs::path& root)
{
    const Fs::path k_Vendor = root / "vendor";
    const Fs::path k_Out = root / "notices-out" / "app.exe";
    std::error_code ec;
    Fs::remove_all(k_Out.parent_path(), ec);
    ec.clear();
    Fs::create_directories(k_Out.parent_path(), ec);
    Require(!ec, "create notices-out dir");
    Fs::create_directories(k_Vendor / "libempty", ec);
    Fs::create_directories(k_Vendor / "libok", ec);
    Fs::create_directories(k_Vendor / "libdir" / "NOTICE.txt", ec);
    Require(!ec, "create vendor notice dirs");
    Require(Agni::TryWriteWholeFile(k_Vendor / "libempty" / "NOTICE.txt", "").has_value(), "write empty NOTICE.txt");
    Require(Agni::TryWriteWholeFile(k_Vendor / "libok" / "NOTICE.txt", "ok license\n").has_value(), "write ok NOTICE");

    const Fs::path k_Notices = Agni::ThirdPartyNoticesPath(k_Out);
    std::string error;

    // Absent notices file (existing and missing parent dir) -> ok.
    Require(Agni::WriteThirdPartyNotices(k_Out, {}, k_Vendor, error), "absent notices ok");
    Require(Agni::WriteThirdPartyNotices(root / "no-such-parent" / "app.exe", {}, k_Vendor, error),
            "absent notices in missing parent ok");

    // Valid empty NOTICE.txt succeeds cleanly.
    Require(Agni::WriteThirdPartyNotices(k_Out, {"libempty"}, k_Vendor, error), "empty NOTICE.txt accepted");
    const auto k_Initial = Agni::TryReadWholeFile(k_Notices);
    Require(k_Initial.has_value() && k_Initial->find("==== libempty ====\n") != std::string::npos,
            "empty NOTICE.txt section emitted");

    // Read failure on second lib must fail and never publish a partial bundle.
    error.clear();
    Require(!Agni::WriteThirdPartyNotices(k_Out, {"libok", "libdir"}, k_Vendor, error) && !error.empty(),
            "directory NOTICE.txt fails read");
    Require(Agni::TryReadWholeFile(k_Notices) == *k_Initial, "failed notice read leaves prior file untouched");

    // Missing NOTICE.txt on second lib reports missing and leaves prior file untouched.
    error.clear();
    Require(!Agni::WriteThirdPartyNotices(k_Out, {"libok", "libmissing"}, k_Vendor, error) &&
                error.find("has no NOTICE.txt") != std::string::npos,
            "missing NOTICE.txt reported");
    Require(Agni::TryReadWholeFile(k_Notices) == *k_Initial, "missing notice leaves prior file untouched");

    // Generated notices file removed when libs become empty.
    Require(Agni::WriteThirdPartyNotices(k_Out, {}, k_Vendor, error), "remove generated notices");
    Require(!Fs::exists(k_Notices, ec) && !ec, "generated notices deleted");

    // Unrelated and empty user-owned regular files are preserved.
    Require(Agni::TryWriteWholeFile(k_Notices, "user owned\n").has_value(), "write user notices");
    Require(Agni::WriteThirdPartyNotices(k_Out, {}, k_Vendor, error), "preserve unrelated notices");
    Require(Agni::TryReadWholeFile(k_Notices) == std::string("user owned\n"), "unrelated notices intact");

    Require(Agni::TryWriteWholeFile(k_Notices, "").has_value(), "write empty user notices");
    Require(Agni::WriteThirdPartyNotices(k_Out, {}, k_Vendor, error), "preserve empty user notices");
    Require(Agni::TryReadWholeFile(k_Notices) == std::string(""), "empty user notices intact");

    // Unreadable regular file must surface an I/O error and never be removed.
    Require(Agni::TryWriteWholeFile(k_Notices, "locked user notices\n").has_value(), "write locked user notices");
#ifdef _WIN32
    HANDLE lockHandle =
        CreateFileW(k_Notices.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    Require(lockHandle != INVALID_HANDLE_VALUE, "lock notices file exclusively");
    error.clear();
    const bool k_LockedOk = Agni::WriteThirdPartyNotices(k_Out, {}, k_Vendor, error);
    CloseHandle(lockHandle);
    Require(!k_LockedOk && !error.empty(), "unreadable locked notices fails");
    Require(Agni::TryReadWholeFile(k_Notices) == std::string("locked user notices\n"), "locked notices intact");
#else
    if (::geteuid() != 0)
    {
        Require(::chmod(k_Notices.c_str(), 0) == 0, "chmod 000 notices");
        error.clear();
        const bool k_UnreadableOk = Agni::WriteThirdPartyNotices(k_Out, {}, k_Vendor, error);
        Require(::chmod(k_Notices.c_str(), 0644) == 0, "restore chmod notices");
        Require(!k_UnreadableOk && !error.empty(), "unreadable notices fails");
        Require(Agni::TryReadWholeFile(k_Notices) == std::string("locked user notices\n"), "unreadable notices intact");
    }
#endif

    // Directory at notices path fails and is not deleted.
    Fs::remove(k_Notices, ec);
    Require(!ec, "remove user notices before dir test");
    Fs::create_directories(k_Notices, ec);
    Require(!ec, "create directory at notices path");
    error.clear();
    Require(!Agni::WriteThirdPartyNotices(k_Out, {}, k_Vendor, error) && !error.empty(),
            "directory at notices path fails");
    Require(Fs::is_directory(k_Notices, ec) && !ec, "directory at notices path preserved");
    Fs::remove_all(k_Out.parent_path(), ec);
    Require(!ec, "clean up notices-out dir");
}

auto MakeTestKey32(std::size_t idx) -> std::string
{
    return Agni::HashHex("dev-deps-retention-key-" + std::to_string(idx)).substr(0, 32U);
}

void CheckDevRetention(const Fs::path& root)
{
    // CR-123: Shard-aware grouping keeps active generation (even oldest) and evicts whole shard sets.
    {
        const Fs::path k_DepsDir = root / "dev-deps-retention-shards";
        std::error_code ec;
        Fs::remove_all(k_DepsDir, ec);
        ec.clear();
        Fs::create_directories(k_DepsDir, ec);
        Require(!ec, "create shard retention dir");

        const auto k_Now = Fs::file_time_type::clock::now();
        std::vector<std::string> keys;
        keys.reserve(10U);
        for (std::size_t i = 0; i < 10U; ++i)
        {
            const std::string k_Key = MakeTestKey32(i);
            keys.push_back(k_Key);
            const auto k_Time = k_Now - std::chrono::seconds(static_cast<long long>((10U - i) * 60U));
            for (const std::size_t k_S : {std::size_t{0}, std::size_t{1}})
            {
                const std::string k_Tag = k_Key + "-s" + std::to_string(k_S);
                for (const Fs::path& p : {k_DepsDir / ("dev-deps-" + k_Tag + ".dll"),
                                          k_DepsDir / ("dev-deps-" + k_Tag + ".lib"), k_DepsDir / (k_Tag + ".sha")})
                {
                    Require(Agni::TryWriteWholeFile(p, "shard-payload").has_value(), "write shard file");
                    Fs::last_write_time(p, k_Time, ec);
                    Require(!ec, "set shard mtime");
                }
            }
        }
        // Non-canonical shard names must be ignored by retention grouping.
        const std::string k_BadKey = MakeTestKey32(99U);
        const Fs::path k_BadEmptyShard = k_DepsDir / ("dev-deps-" + k_BadKey + "-s.dll");
        const Fs::path k_BadLeadingZero = k_DepsDir / ("dev-deps-" + k_BadKey + "-s01.dll");
        Require(Agni::TryWriteWholeFile(k_BadEmptyShard, "bad").has_value(), "write bad empty shard");
        Require(Agni::TryWriteWholeFile(k_BadLeadingZero, "bad").has_value(), "write bad leading zero shard");

        // Keep gen 0 (oldest!) to prove active generation pin protects all companions.
        Agni::LinkInternal::TrimDevDepsCache(k_DepsDir, keys[0]);

        const auto k_GenExists = [&](std::size_t i, bool expectAll)
        {
            for (const std::size_t k_S : {std::size_t{0}, std::size_t{1}})
            {
                const std::string k_Tag = keys[i] + "-s" + std::to_string(k_S);
                for (const Fs::path& p : {k_DepsDir / ("dev-deps-" + k_Tag + ".dll"),
                                          k_DepsDir / ("dev-deps-" + k_Tag + ".lib"), k_DepsDir / (k_Tag + ".sha")})
                {
                    std::error_code exEc;
                    const bool k_Exists = Fs::exists(p, exEc);
                    Require(!exEc && k_Exists == expectAll, "shard retention generation state");
                }
            }
        };
        k_GenExists(0U, true);
        k_GenExists(1U, false);
        k_GenExists(2U, false);
        for (std::size_t i = 3U; i < 10U; ++i)
        {
            k_GenExists(i, true);
        }
        Require(Fs::exists(k_BadEmptyShard, ec) && !ec, "malformed empty shard ignored");
        Require(Fs::exists(k_BadLeadingZero, ec) && !ec, "malformed leading-zero shard ignored");
        Fs::remove_all(k_DepsDir, ec);
    }

#ifdef _WIN32
    // CR-134: Partial deletion (busy companion DLL) must NOT decrement remaining group count.
    {
        const Fs::path k_DepsDir = root / "dev-deps-retention-busy";
        std::error_code ec;
        Fs::remove_all(k_DepsDir, ec);
        ec.clear();
        Fs::create_directories(k_DepsDir, ec);
        Require(!ec, "create busy retention dir");

        const auto k_Now = Fs::file_time_type::clock::now();
        std::vector<std::string> keys;
        keys.reserve(9U);
        for (std::size_t i = 0; i < 9U; ++i)
        {
            const std::string k_Key = MakeTestKey32(100U + i);
            keys.push_back(k_Key);
            const auto k_Time = k_Now - std::chrono::seconds(static_cast<long long>((9U - i) * 60U));
            for (const Fs::path& p : {k_DepsDir / ("dev-deps-" + k_Key + "-s0.dll"),
                                      k_DepsDir / ("dev-deps-" + k_Key + "-s0.lib"), k_DepsDir / (k_Key + "-s0.sha")})
            {
                Require(Agni::TryWriteWholeFile(p, "busy-test-payload").has_value(), "write busy test file");
                Fs::last_write_time(p, k_Time, ec);
                Require(!ec, "set busy test mtime");
            }
        }
        const Fs::path k_LockedDll = k_DepsDir / ("dev-deps-" + keys[0] + "-s0.dll");
        HANDLE lockHandle =
            CreateFileW(k_LockedDll.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        Require(lockHandle != INVALID_HANDLE_VALUE, "lock busy companion dll");
        Agni::LinkInternal::TrimDevDepsCache(k_DepsDir, keys[8]);
        CloseHandle(lockHandle);

        Require(Fs::exists(k_LockedDll, ec) && !ec, "locked companion dll remains");
        // Gen 0 was only partially removed, so eviction MUST continue and remove gen 1 to reach 8 groups.
        Require(!Fs::exists(k_DepsDir / ("dev-deps-" + keys[1] + "-s0.dll"), ec) && !ec,
                "next oldest generation evicted after partial deletion");
        Require(Fs::exists(k_DepsDir / ("dev-deps-" + keys[8] + "-s0.dll"), ec) && !ec,
                "active generation preserved in busy test");
        Fs::remove_all(k_DepsDir, ec);
    }
#endif

    // CR-135: Directory errors during trim must not throw or abort.
    {
        const Fs::path k_NotADir = root / "dev-deps-not-a-dir";
        Require(Agni::TryWriteWholeFile(k_NotADir, "regular file").has_value(), "write not-a-dir file");
        Agni::LinkInternal::TrimDevDepsCache(k_NotADir, MakeTestKey32(200U));
        Agni::LinkInternal::TrimDevDepsCache(root / "dev-deps-missing-dir", MakeTestKey32(201U));
        std::error_code ec;
        Fs::remove(k_NotADir, ec);
#ifndef _WIN32
        if (::geteuid() != 0)
        {
            const Fs::path k_NoPerm = root / "dev-deps-no-perm";
            Fs::create_directories(k_NoPerm, ec);
            Require(!ec, "create no-perm dir");
            Require(::chmod(k_NoPerm.c_str(), 0) == 0, "chmod 000 dir");
            Agni::LinkInternal::TrimDevDepsCache(k_NoPerm, MakeTestKey32(202U));
            Require(::chmod(k_NoPerm.c_str(), 0755) == 0, "restore chmod dir");
            Fs::remove_all(k_NoPerm, ec);
        }
#endif
    }
}

void CheckDevIndexMinMembers(const Fs::path& root)
{
    // CR-124: Fast-path index must enforce the same dep-package minimum (1 vs 4) as PrepareDevDeps.
    const Agni::Digest k_Secret = Agni::HashBytes("dev-index-min-members-secret");
    const Fs::path k_CacheRoot = root / "dev-index-min";
    const Fs::path k_DepsDir = k_CacheRoot / "dev-deps";
    std::error_code ec;
    Fs::remove_all(k_CacheRoot, ec);
    ec.clear();
    Fs::create_directories(k_DepsDir, ec);
    Require(!ec, "create dev-index-min dir");

    Agni::DevDepsCandidate cand;
    cand.m_Kind = Agni::DevDepsCandidate::Kind::StdCgu;
    cand.m_Symbols.m_DefinedCode = {"dep_helper_fn"};
    const std::vector<Agni::DevDepsCandidate> k_Cands{cand};
    Agni::CoffSymbolSummary exeObj;
    exeObj.m_DefinedCode = {"main"};
    exeObj.m_Undefined = {"dep_helper_fn"};

    for (std::size_t count = 1U; count <= 4U; ++count)
    {
        Agni::DevDepsKeyInput key;
        key.m_Triple = "x86_64-pc-windows-msvc";
        key.m_Arch = "x86_64";
        key.m_DebugName = "none";
        key.m_LinkerIdentity = "lld-link";
        key.m_RuntimeFp = "rt1";
        key.m_Int128Fp = "i128";
        key.m_IncludeRuntime = true;
        for (std::size_t m = 0; m < count; ++m)
        {
            const std::string k_Tag = "m-" + std::to_string(count) + "-" + std::to_string(m);
            key.m_StdMembers.push_back(
                Agni::StdBundleMember{Agni::HashBytes(k_Tag), Agni::HashBytes("p-" + k_Tag), {}});
        }
        const std::string k_Key32 = Agni::ToHex(Agni::DevDepsKey(k_Secret, key)).substr(0, 32U);
        const std::string k_Dll = "dll-bytes-" + std::to_string(count);
        const std::string k_Lib = "lib-bytes-" + std::to_string(count);
        Require(Agni::TryWriteWholeFile(k_DepsDir / ("dev-deps-" + k_Key32 + ".dll"), k_Dll).has_value(),
                "write min-member dll");
        Require(Agni::TryWriteWholeFile(k_DepsDir / ("dev-deps-" + k_Key32 + ".lib"), k_Lib).has_value(),
                "write min-member lib");
        const Agni::DevDepsMeta k_Meta{Agni::FileDigest{Agni::ProductDigest(k_Secret, k_Dll), k_Dll.size()},
                                       Agni::FileDigest{Agni::ProductDigest(k_Secret, k_Lib), k_Lib.size()}};
        Require(
            Agni::TryWriteWholeFile(k_DepsDir / (k_Key32 + ".sha"), Agni::FormatDevDepsMeta(k_Secret, k_Key32, k_Meta))
                .has_value(),
            "write min-member sha");
        Agni::WriteDevDepsFastIndexWindows(k_Secret, key, k_Cands, k_CacheRoot);

        key.m_HasDepPackages = false;
        const auto k_WithoutDep = Agni::TryDevDepsFastHitWindows(k_Secret, key, {exeObj}, k_CacheRoot, nullptr);
        key.m_HasDepPackages = true;
        const auto k_WithDep = Agni::TryDevDepsFastHitWindows(k_Secret, key, {exeObj}, k_CacheRoot, nullptr);

        if (count < Agni::k_StdBundleMinObjects)
        {
            Require(!k_WithoutDep.has_value(), "1..3 members without dep packages must miss fast path");
            if (Agni::SharedLinkAvailable())
            {
                Require(k_WithDep.has_value() && k_WithDep->m_CacheHit,
                        "1..3 members with dep packages must hit fast path");
            }
        }
        else if (Agni::SharedLinkAvailable())
        {
            Require(k_WithoutDep.has_value() && k_WithDep.has_value(),
                    "4 members must hit fast path with or without dep");
        }
    }
    Fs::remove_all(k_CacheRoot, ec);
}

void CheckDevShardDeterminism(const Fs::path& root)
{
    // CR-125 + U-014: Permuting equal-sized candidates must produce the exact same shard assignment
    // and runtime owner shard index.
    Agni::DevDepsCandidate cA;
    cA.m_Kind = Agni::DevDepsCandidate::Kind::DepCgu;
    cA.m_Symbols.m_DefinedCode = {"alpha_0", "alpha_1"};
    Agni::DevDepsCandidate cB;
    cB.m_Kind = Agni::DevDepsCandidate::Kind::DepCgu;
    cB.m_Symbols.m_DefinedCode = {"beta_0", "beta_1"};
    Agni::DevDepsCandidate cC;
    cC.m_Kind = Agni::DevDepsCandidate::Kind::StdCgu;
    cC.m_Symbols.m_DefinedCode = {"gamma_0", "gamma_1"};
    Agni::DevDepsCandidate cRt;
    cRt.m_Kind = Agni::DevDepsCandidate::Kind::Runtime;
    cRt.m_Symbols.m_DefinedCode = {"agni_allocate"};

    const std::vector<Agni::DevDepsCandidate> k_Base{cA, cB, cC, cRt};
    const std::vector<bool> k_AllIn(k_Base.size(), true);
    const auto k_Canonical =
        [&](const std::vector<std::size_t>& perm, const std::vector<std::vector<std::size_t>>& shards)
    {
        std::vector<std::vector<std::size_t>> mapped(shards.size());
        for (std::size_t s = 0; s < shards.size(); ++s)
        {
            for (const std::size_t k_Idx : shards[s])
            {
                mapped[s].push_back(perm[k_Idx]);
            }
            std::sort(mapped[s].begin(), mapped[s].end());
        }
        return mapped;
    };

    std::vector<std::size_t> perm{0U, 1U, 2U, 3U};
    const auto k_RefRaw = Agni::ShardDevDepsWindows(k_Base, k_AllIn, 3U);
    Require(k_RefRaw.size() >= 2U, "shard determinism fixture must produce multiple shards");
    const auto k_RefMapped = k_Canonical(perm, k_RefRaw);

    std::size_t refRtShard = k_RefMapped.size();
    for (std::size_t s = 0; s < k_RefMapped.size(); ++s)
    {
        if (std::find(k_RefMapped[s].begin(), k_RefMapped[s].end(), 3U) != k_RefMapped[s].end())
        {
            refRtShard = s;
        }
    }
    Require(refRtShard < k_RefMapped.size(), "runtime must belong to a shard");

    while (std::next_permutation(perm.begin(), perm.end()))
    {
        std::vector<Agni::DevDepsCandidate> permuted;
        permuted.reserve(k_Base.size());
        for (const std::size_t k_Orig : perm)
        {
            permuted.push_back(k_Base[k_Orig]);
        }
        const auto k_GotRaw = Agni::ShardDevDepsWindows(permuted, k_AllIn, 3U);
        const auto k_GotMapped = k_Canonical(perm, k_GotRaw);
        Require(k_GotMapped == k_RefMapped, "permuting equal-sized candidates must not change shard assignment");
    }

    // CR-125: PrepareDevDepsShardedWindows must reject inconsistent runtime ownership across shards.
    const Agni::Digest k_Secret = Agni::HashBytes("dev-deps-shard-owner-secret");
    Agni::DevDepsKeyInput keyIn;
    keyIn.m_Triple = "x86_64-pc-windows-msvc";
    keyIn.m_Arch = "x86_64";
    keyIn.m_DebugName = "none";
    keyIn.m_LinkerIdentity = "lld-link";
    keyIn.m_RuntimeFp = "rt1";
    keyIn.m_Int128Fp = "i128";
    keyIn.m_IncludeRuntime = true;
    Agni::DevDepsShardInput s0;
    s0.m_ExportSymbols = {"alpha_0"};
    s0.m_IncludeRuntime = true;
    Agni::DevDepsShardInput s1;
    s1.m_ExportSymbols = {"beta_0"};
    s1.m_IncludeRuntime = true;
    Require(!Agni::PrepareDevDepsShardedWindows(k_Secret, keyIn, {s0, s1}, {}, {}, {}, root / "rt-dup",
                                                root / "rt-dup-stage", nullptr, 1U)
                 .has_value(),
            "duplicate runtime shard ownership rejected");
    s0.m_IncludeRuntime = false;
    s1.m_IncludeRuntime = false;
    Require(!Agni::PrepareDevDepsShardedWindows(k_Secret, keyIn, {s0, s1}, {}, {}, {}, root / "rt-none",
                                                root / "rt-none-stage", nullptr, 1U)
                 .has_value(),
            "missing runtime shard ownership rejected");
}
} // namespace

// Standard main signature requires char**. NOLINTNEXTLINE(misc-const-correctness)
auto main(int argc, char** argv) -> int
{
    if (argc != 2)
    {
        return 2;
    }
    const Fs::path k_Root(argv[1]);
    std::error_code ec;
    Fs::create_directories(k_Root, ec);
    if (ec)
    {
        std::fprintf(stderr, "%s\n", ec.message().c_str());
        return 1;
    }
    CheckMetadata(k_Root);
    CheckQuoting(k_Root);
    CheckCrossLinkPlan(k_Root);
    CheckOutputNaming();
    CheckElfValidation();
    CheckCoffHighSectionIndices(k_Root);
    CheckThinLtoLinkerCase(k_Root);
    CheckResponseFileEncoding(k_Root);
    CheckVendorNotices(k_Root);
    CheckDevRetention(k_Root);
    CheckDevIndexMinMembers(k_Root);
    CheckDevShardDeterminism(k_Root);
    return 0;
}
