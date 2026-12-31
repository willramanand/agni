// The panic runtime objects embedded in agni (src/RuntimeEmbed.cpp): present for every
// native target profile, absent for the analysis-only ones, well-formed host objects that
// define the runtime entry points, built per optimization level x resource tracing x sanitizer,
// and resolved through the target-keyed provider contract (embedded OR verified external SDK).
#include "RuntimeEmbed.hpp"

#include "Target.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace
{
namespace Fs = std::filesystem;

void Require(bool condition, const std::string& message)
{
    if (!condition)
    {
        std::fprintf(stderr, "runtime embed test failed: %s\n", message.c_str());
        std::fflush(stderr);
        std::_Exit(1);
    }
}
auto Byte(std::string_view bytes, size_t at) -> unsigned
{
    return static_cast<unsigned char>(bytes[at]);
}
void RequireHostObject(std::string_view object, const std::string& name)
{
    const auto& host = Agni::HostTarget();
    const std::string_view k_Os(host.m_Os);
    const std::string_view k_Arch(host.m_Arch);
    if (k_Os == "windows")
    {
        // COFF header: Machine = IMAGE_FILE_MACHINE_AMD64 (0x8664), little-endian.
        Require(object.size() > 20 && Byte(object, 0) == 0x64 && Byte(object, 1) == 0x86,
                name + ": expected an x86-64 COFF object");
    }
    else
    {
        // ELF64, little-endian, relocatable (ET_REL = 1), e_machine = EM_X86_64 (62) or EM_AARCH64 (183).
        const unsigned k_ExpectedMachine = k_Arch == "aarch64" ? 183U : 62U;
        const std::string k_Label = k_Arch == "aarch64" ? "aarch64" : "x86-64";
        Require(object.size() > 64 &&
                    object.starts_with("\x7f"
                                       "ELF") &&
                    Byte(object, 4) == 2 && Byte(object, 5) == 1 && Byte(object, 16) == 1 &&
                    Byte(object, 18) == k_ExpectedMachine && Byte(object, 19) == 0,
                name + ": expected an " + k_Label + " ELF relocatable object");
    }
    for (const char* symbol : {"agni_panic", "agni_allocate", "agni_deallocate", "agni_note_drop"})
    {
        Require(object.find(symbol) != std::string_view::npos, name + ": missing runtime symbol " + symbol);
    }
}
// The names in an ar archive's first linker member ("/": big-endian count, count member
// offsets, then NUL-terminated names). GNU and COFF archives share this layout; a symbol
// listed there is defined by some member, so the linker resolves it from the archive.
auto ArchiveSymbols(std::string_view archive, const std::string& name) -> std::vector<std::string>
{
    Require(archive.starts_with("!<arch>\n"), name + ": int128 helpers are no archive");
    Require(archive.size() >= 68 && archive.substr(8, 2) == "/ ", name + ": int128 archive has no symbol table");
    std::string_view sizeText = archive.substr(8 + 48, 10);
    while (!sizeText.empty() && sizeText.back() == ' ')
    {
        sizeText.remove_suffix(1);
    }
    size_t parsedSize = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(sizeText.data(), sizeText.data() + sizeText.size(), parsedSize);
    Require(k_Ec == std::errc{} && k_Ptr == sizeText.data() + sizeText.size(),
            name + ": int128 archive member size invalid");
    const size_t k_Size = parsedSize;
    const auto k_Table = archive.substr(68, k_Size);
    Require(k_Table.size() == k_Size && k_Size >= 4, name + ": int128 symbol table truncated");
    const size_t k_Count =
        (Byte(k_Table, 0) << 24U) | (Byte(k_Table, 1) << 16U) | (Byte(k_Table, 2) << 8U) | Byte(k_Table, 3);
    Require(4 + k_Count * 4 <= k_Size, name + ": int128 symbol table count out of range");
    std::vector<std::string> names;
    size_t at = 4 + k_Count * 4;
    for (size_t i = 0; i < k_Count; ++i)
    {
        const size_t k_End = k_Table.find('\0', at);
        Require(k_End != std::string_view::npos, name + ": int128 symbol name unterminated");
        names.emplace_back(k_Table.substr(at, k_End - at));
        at = k_End + 1;
    }
    return names;
}

void WriteBytes(const Fs::path& path, std::string_view bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::out | std::ios::trunc); // NOLINT(bugprone-signed-bitwise)
    Require(static_cast<bool>(out), "cannot write temp test file " + path.string());
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    Require(static_cast<bool>(out), "failed writing temp test file " + path.string());
}

void TestTargetKeyedProvider()
{
    using namespace Agni;
    // Known FIPS 180-4 vectors for RuntimeSha256Hex.
    Require(RuntimeSha256Hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
            "SHA-256 empty vector mismatch");
    Require(RuntimeSha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
            "SHA-256 'abc' vector mismatch");

    const std::string_view k_HostTriple = EmbeddedRuntimeTriple();
    if (!k_HostTriple.empty())
    {
        const auto k_Ok = ResolveRuntimeForTarget(k_HostTriple, RuntimeVariantKey{true, false, false, false});
        Require(k_Ok.has_value(), "embedded host O2 resolve failed");
        Require(k_Ok->m_IsEmbedded && k_Ok->m_VariantName == "O2" && k_Ok->m_RuntimeAbi == k_ExpectedRuntimeAbi,
                "embedded host O2 metadata mismatch");
        Require(k_Ok->m_RuntimeSha256.size() == 64 && k_Ok->m_BuiltinsSha256.size() == 64,
                "embedded host SHA-256 fingerprint missing");

        const auto k_Invalid = ResolveRuntimeForTarget(k_HostTriple, RuntimeVariantKey{false, false, true, true});
        Require(!k_Invalid && k_Invalid.error().m_Code == RuntimeProviderError::InvalidVariant,
                "ASan+TSan must be rejected as InvalidVariant");

        if (!EmbeddedRuntimeHasTsan())
        {
            const auto k_NoTsan = ResolveRuntimeForTarget(k_HostTriple, RuntimeVariantKey{false, false, false, true});
            Require(!k_NoTsan && k_NoTsan.error().m_Code == RuntimeProviderError::VariantMissing,
                    "missing TSan must fail with VariantMissing (no uninstrumented fallback)");
        }
    }

    // External SDK runtime provider tests using a temp directory.
    std::error_code ec;
    const Fs::path k_TempDir = Fs::temp_directory_path() / "agni-runtime-embed-provider-test";
    Fs::remove_all(k_TempDir, ec);
    Fs::create_directories(k_TempDir, ec);
    Require(!ec, "failed to create temp directory for external SDK test");

    const Fs::path k_O0Path = k_TempDir / "panic-O0.o";
    const Fs::path k_O2Path = k_TempDir / "panic-O2.o";
    const Fs::path k_BuiltinsPath = k_TempDir / "builtins.a";
    const std::string_view k_O0Bytes = "fake-o0-bytes-for-hash-verification";
    const std::string_view k_O2Bytes = "fake-o2-bytes-for-hash-verification";
    const std::string_view k_BuiltinsBytes = "!<arch>\nbuiltins-test";
    WriteBytes(k_O0Path, k_O0Bytes);
    WriteBytes(k_O2Path, k_O2Bytes);
    WriteBytes(k_BuiltinsPath, k_BuiltinsBytes);

    const std::string k_O0Sha = RuntimeSha256Hex(k_O0Bytes);
    const std::string k_O2Sha = RuntimeSha256Hex(k_O2Bytes);
    const std::string k_BuiltinsSha = RuntimeSha256Hex(k_BuiltinsBytes);
    const std::string k_ForeignTriple = "aarch64-unknown-linux-gnu";

    const ExternalRuntimeBundle k_Bundle{
        k_ForeignTriple,
        k_ExpectedRuntimeAbi,
        {
            {"O0", RuntimeArtifactRef{k_O0Path, k_O0Sha, k_ExpectedRuntimeAbi}},
            {"O2", RuntimeArtifactRef{k_O2Path, k_O2Sha, k_ExpectedRuntimeAbi}},
        },
        RuntimeArtifactRef{k_BuiltinsPath, k_BuiltinsSha, k_ExpectedRuntimeAbi},
    };

    const auto k_ExtOk =
        ResolveRuntimeForTarget(k_ForeignTriple, RuntimeVariantKey{true, false, false, false}, &k_Bundle);
    Require(k_ExtOk.has_value() && !k_ExtOk->m_IsEmbedded && k_ExtOk->m_RuntimePath == k_O2Path &&
                k_ExtOk->m_BuiltinsPath == k_BuiltinsPath && k_ExtOk->m_RuntimeSha256 == k_O2Sha &&
                k_ExtOk->m_BuiltinsSha256 == k_BuiltinsSha,
            "external SDK O2 resolution failed");

    // Unavailable ASan in external SDK must fail with VariantMissing (NEVER fall back to O0/O2!).
    const auto k_ExtNoAsan =
        ResolveRuntimeForTarget(k_ForeignTriple, RuntimeVariantKey{true, false, true, false}, &k_Bundle);
    Require(!k_ExtNoAsan && k_ExtNoAsan.error().m_Code == RuntimeProviderError::VariantMissing,
            "external SDK missing ASan must not fall back to uninstrumented O2");

    // Wrong target must fail with TargetMismatch even if host runtime exists.
    const auto k_ExtWrongTarget =
        ResolveRuntimeForTarget("x86_64-unknown-freebsd", RuntimeVariantKey{false, false, false, false}, &k_Bundle);
    Require(!k_ExtWrongTarget && k_ExtWrongTarget.error().m_Code == RuntimeProviderError::TargetMismatch,
            "external SDK wrong target must fail with TargetMismatch");

    // ABI mismatch must fail.
    ExternalRuntimeBundle badAbi = k_Bundle;
    badAbi.m_RuntimeAbi = k_ExpectedRuntimeAbi + 1;
    const auto k_ExtBadAbi =
        ResolveRuntimeForTarget(k_ForeignTriple, RuntimeVariantKey{false, false, false, false}, &badAbi);
    Require(!k_ExtBadAbi && k_ExtBadAbi.error().m_Code == RuntimeProviderError::AbiMismatch,
            "external SDK ABI mismatch must fail");

    // Duplicate variant entry must fail with DuplicateRuntime.
    ExternalRuntimeBundle dupVariant = k_Bundle;
    dupVariant.m_Variants.emplace_back("O2", RuntimeArtifactRef{k_O2Path, k_O2Sha, k_ExpectedRuntimeAbi});
    const auto k_ExtDup =
        ResolveRuntimeForTarget(k_ForeignTriple, RuntimeVariantKey{false, false, false, false}, &dupVariant);
    Require(!k_ExtDup && k_ExtDup.error().m_Code == RuntimeProviderError::DuplicateRuntime,
            "duplicate variant entry must fail with DuplicateRuntime");

    // Same file for runtime and builtins must fail with DuplicateRuntime.
    ExternalRuntimeBundle sameFile = k_Bundle;
    sameFile.m_Builtins = RuntimeArtifactRef{k_O0Path, k_O0Sha, k_ExpectedRuntimeAbi};
    const auto k_ExtSameFile =
        ResolveRuntimeForTarget(k_ForeignTriple, RuntimeVariantKey{false, false, false, false}, &sameFile);
    Require(!k_ExtSameFile && k_ExtSameFile.error().m_Code == RuntimeProviderError::DuplicateRuntime,
            "identical runtime and builtins paths must fail with DuplicateRuntime");

    // Tampered file must fail with DigestMismatch.
    WriteBytes(k_O2Path, "tampered-o2-bytes");
    const auto k_ExtTampered =
        ResolveRuntimeForTarget(k_ForeignTriple, RuntimeVariantKey{true, false, false, false}, &k_Bundle);
    Require(!k_ExtTampered && k_ExtTampered.error().m_Code == RuntimeProviderError::DigestMismatch,
            "tampered external SDK file must fail with DigestMismatch");

    // Missing file must fail with FileMissing.
    Fs::remove(k_O2Path, ec);
    const auto k_ExtMissing =
        ResolveRuntimeForTarget(k_ForeignTriple, RuntimeVariantKey{true, false, false, false}, &k_Bundle);
    Require(!k_ExtMissing && k_ExtMissing.error().m_Code == RuntimeProviderError::FileMissing,
            "missing external SDK file must fail with FileMissing");

    Fs::remove_all(k_TempDir, ec);
}

void Run()
{
    using namespace Agni;
    size_t native = 0;
    for (const auto& target : TargetDescriptions())
    {
        const std::string k_Name = target.m_Name;
        std::vector<std::string_view> variants;
        for (const bool k_Optimized : {false, true})
        {
            for (const bool k_Trace : {false, true})
            {
                variants.push_back(EmbeddedRuntime(target.m_LlvmTriple, k_Optimized, k_Trace));
            }
        }
        if (!NativeTargetAvailable(target))
        {
            // Analysis-only profiles (check) never reach a link: nothing is embedded for them,
            // and agni refuses to build them before looking (E0901).
            for (const auto k_Variant : variants)
            {
                Require(k_Variant.empty(), k_Name + ": analysis-only profile has an embedded runtime");
            }
            continue;
        }
        ++native;
        Require(EmbeddedRuntimeTriple() == target.m_LlvmTriple, k_Name + ": embedded runtime built for another triple");
        // R1d step 2 (D531): the int128 helper archive, with every measured helper symbol.
        const auto k_Int128 = EmbeddedInt128(target.m_LlvmTriple);
        const auto k_Defined = ArchiveSymbols(k_Int128, k_Name);
        for (const char* symbol :
             {"__divti3", "__modti3", "__udivti3", "__umodti3", "__udivmodti4", "__clzti2", "__fixdfti", "__fixsfti",
              "__fixunsdfti", "__fixunssfti", "__floattidf", "__floattisf", "__floatuntidf", "__floatuntisf"})
        {
            Require(std::find(k_Defined.begin(), k_Defined.end(), symbol) != k_Defined.end(),
                    k_Name + ": int128 archive symbol table lacks " + symbol);
        }
        const char* labels[] = {"O0", "O0 trace", "O2", "O2 trace"};
        for (size_t i = 0; i < variants.size(); ++i)
        {
            const auto k_Label = k_Name + " " + labels[i];
            RequireHostObject(variants[i], k_Label);
            // The tracing variants print allocation events; the plain ones carry no such code.
            const bool k_Traced = variants[i].find("agni.alloc %llu") != std::string_view::npos;
            Require(k_Traced == (i % 2 == 1), k_Label + ": resource tracing variant mismatch");
            // runtime/panic.c records the optimization level clang actually used and the
            // tracing switch: catches O0/O2 (or trace) objects embedded under the wrong slot.
            std::string marker = "agni-runtime-variant opt=";
            marker += (i >= 2 ? "O2" : "O0");
            marker += " trace=";
            marker += (i % 2 ? "1" : "0");
            std::string missing = k_Label + ": missing variant marker '";
            missing += marker;
            missing += '\'';
            Require(variants[i].find(marker) != std::string_view::npos, missing);
            for (size_t j = 0; j < i; ++j)
            {
                Require(variants[i] != variants[j], k_Label + " and " + labels[j] + ": variants must differ");
            }
        }
        // D883: Linux hosts embed TSan-instrumented twins; elsewhere a TSan request must be
        // rejected (empty view), never silently falling back to the uninstrumented object.
        for (size_t i = 0; i < variants.size(); ++i)
        {
            const auto k_Tsan = EmbeddedRuntime(target.m_LlvmTriple, i >= 2, i % 2 == 1, false, true);
            const auto k_Label = k_Name + " " + labels[i] + " tsan";
            if (!EmbeddedRuntimeHasTsan())
            {
                Require(k_Tsan.empty(), k_Label + ": no TSan objects, must reject instead of falling back");
                continue;
            }
            RequireHostObject(k_Tsan, k_Label);
            Require(k_Tsan.find("__tsan_func_entry") != std::string_view::npos, k_Label + ": not TSan-instrumented");
            Require(variants[i].find("__tsan_func_entry") == std::string_view::npos,
                    k_Label + ": plain variant is TSan-instrumented");
        }
        // Mutually exclusive ASan+TSan must always be rejected.
        Require(EmbeddedRuntime(target.m_LlvmTriple, false, false, true, true).empty(),
                k_Name + ": ASan+TSan must be rejected");
    }
    // Exactly the host profile builds natively (target.cpp); a host without a native backend
    // embeds nothing at all.
    Require(native == (EmbeddedRuntimeTriple().empty() ? 0u : 1u), "one native profile per embedded runtime");
    Require(EmbeddedRuntime("", false, false).empty(), "empty triple has no runtime");
    Require(EmbeddedInt128("x86_64-unknown-freebsd").empty(), "unknown triple has no helpers");
    Require(EmbeddedRuntime("x86_64-unknown-freebsd", true, false).empty(), "unknown triple has no runtime");
    TestTargetKeyedProvider();
}
} // namespace

auto main() -> int
{
    Run();
    std::puts("runtime embed tests passed");
    return 0;
}
