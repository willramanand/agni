// The panic runtime objects embedded in agni (src/runtime_embed.cpp): present for every
// native target profile, absent for the analysis-only ones, well-formed host objects that
// define the runtime entry points, and built per optimization level x resource tracing.
#include "RuntimeEmbed.hpp"

#include "Target.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace
{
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
    if (std::string_view(host.m_Os) == "windows")
    {
        // COFF header: Machine = IMAGE_FILE_MACHINE_AMD64 (0x8664), little-endian.
        Require(object.size() > 20 && Byte(object, 0) == 0x64 && Byte(object, 1) == 0x86,
                name + ": expected an x86-64 COFF object");
    }
    else
    {
        // ELF64, little-endian, relocatable (ET_REL = 1), e_machine = EM_X86_64 (62).
        Require(object.size() > 64 &&
                    object.starts_with("\x7f"
                                       "ELF") &&
                    Byte(object, 4) == 2 && Byte(object, 5) == 1 && Byte(object, 16) == 1 && Byte(object, 18) == 62,
                name + ": expected an x86-64 ELF relocatable object");
    }
    for (const char* symbol : {"crux_panic", "crux_allocate", "crux_deallocate", "crux_note_drop"})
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
            const bool k_Traced = variants[i].find("crux.alloc %llu") != std::string_view::npos;
            Require(k_Traced == (i % 2 == 1), k_Label + ": resource tracing variant mismatch");
            // runtime/panic.c records the optimization level clang actually used and the
            // tracing switch: catches O0/O2 (or trace) objects embedded under the wrong slot.
            std::string marker = "crux-runtime-variant opt=";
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
        // D883: Linux hosts embed TSan-instrumented twins; elsewhere a TSan request gets the
        // plain object.
        for (size_t i = 0; i < variants.size(); ++i)
        {
            const auto k_Tsan = EmbeddedRuntime(target.m_LlvmTriple, i >= 2, i % 2 == 1, false, true);
            const auto k_Label = k_Name + " " + labels[i] + " tsan";
            if (!EmbeddedRuntimeHasTsan())
            {
                Require(k_Tsan == variants[i], k_Label + ": no TSan objects, want the plain one");
                continue;
            }
            RequireHostObject(k_Tsan, k_Label);
            Require(k_Tsan.find("__tsan_func_entry") != std::string_view::npos, k_Label + ": not TSan-instrumented");
            Require(variants[i].find("__tsan_func_entry") == std::string_view::npos,
                    k_Label + ": plain variant is TSan-instrumented");
        }
    }
    // Exactly the host profile builds natively (target.cpp); a host without a native backend
    // embeds nothing at all.
    Require(native == (EmbeddedRuntimeTriple().empty() ? 0u : 1u), "one native profile per embedded runtime");
    Require(EmbeddedRuntime("", false, false).empty(), "empty triple has no runtime");
    Require(EmbeddedInt128("x86_64-unknown-freebsd").empty(), "unknown triple has no helpers");
    Require(EmbeddedRuntime("x86_64-unknown-freebsd", true, false).empty(), "unknown triple has no runtime");
}
} // namespace

auto main() -> int
{
    Run();
    std::puts("runtime embed tests passed");
    return 0;
}
