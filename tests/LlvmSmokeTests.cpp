// LLVM loader (fast-builds P1b 8b): the library stays unloaded until first use, loads from the
// configured absolute path, exposes version 23, and reports a missing file / wrong version.
// EmitObject (8c): `i32 main() { ret 42 }` built through the API at O0 + O2 -> native object ->
// configured link -> runs, exit 42. Tool mode `--emit IN.ll OUT.o O0|O2` emits a textual module
// for the parity check against `clang -c` (plan "8c").
#include "backend/llvm/Emit.hpp"
#include "link/LinkOptions.hpp"
#include "link/LinkPlan.hpp"
#include "backend/llvm/LlvmApi.hpp"
#include "config.hpp"
#include "NativeTools.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "platform/ToolState.hpp"
#include "Target.hpp"
#include "target/ObjectFormat.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace
{
// A real library that is not LLVM: loads fine, lacks every LLVM symbol.
auto NonLlvmLibrary() -> std::filesystem::path
{
#ifdef _WIN32
    std::wstring directory(MAX_PATH, L'\0');
    const UINT k_Size = ::GetSystemDirectoryW(directory.data(), static_cast<UINT>(directory.size()));
    directory.resize(k_Size);
    return std::filesystem::path(directory) / "kernel32.dll";
#else
    // libc's own absolute path, from a symbol it defines (the loader takes absolute paths only).
    // `getpid` is not a sanitizer interceptor, so it resolves to libc itself.
    Dl_info info{};
    if (::dladdr(reinterpret_cast<void*>(&::getpid), &info) == 0 || !info.dli_fname)
    {
        throw std::runtime_error("dladdr cannot locate libc");
    }
    return info.dli_fname;
#endif
}
void Require(bool value, const std::string& message)
{
    if (!value)
    {
        throw std::runtime_error(message);
    }
}
// Builds `define i32 @main() { ret i32 42 }`, emits it, links it with the configured link line
// and runs it.
void EmitLinkRun(const Agni::LlvmApi& api, bool optimize)
{
    const std::string k_Level = optimize ? "O2" : "O0";
    LLVMContextRef context = api.m_LlvmContextCreate();
    LLVMModuleRef module = api.m_LlvmModuleCreateWithNameInContext("smoke", context);
    LLVMTypeRef i32 = api.m_LlvmInt32TypeInContext(context);
    LLVMValueRef function = api.m_LlvmAddFunction(module, "main", api.m_LlvmFunctionType(i32, nullptr, 0, 0));
    LLVMBuilderRef builder = api.m_LlvmCreateBuilderInContext(context);
    api.m_LlvmPositionBuilderAtEnd(builder, api.m_LlvmAppendBasicBlockInContext(context, function, "entry"));
    api.m_LlvmBuildRet(builder, api.m_LlvmConstInt(i32, 42, 0));
    api.m_LlvmDisposeBuilder(builder);
    const Agni::EmitResult k_Emitted = Agni::EmitObject(module, {Agni::HostTarget().m_LlvmTriple, optimize, true});
    api.m_LlvmDisposeModule(module);
    api.m_LlvmContextDispose(context);
    Require(k_Emitted.m_Error.empty(), k_Level + " emit_object: " + k_Emitted.m_Error);
#ifdef _WIN32
    const std::string_view k_Magic("\x64\x86", 2); // COFF IMAGE_FILE_MACHINE_AMD64
    const char* const k_ExecutableSuffix = ".exe";
#else
    const std::string_view magic("\x7f"
                                 "ELF",
                                 4);
    const char* const executable_suffix = "";
#endif
    Require(std::string_view(k_Emitted.m_Object).starts_with(k_Magic), k_Level + " object magic");
    const auto k_Self = Agni::TryExecutablePath();
    Require(k_Self.has_value(), k_Self ? "" : k_Self.error());
    const std::filesystem::path k_Directory = k_Self->parent_path() / "llvm-smoke-out";
    std::filesystem::create_directories(k_Directory);
    const std::filesystem::path k_Object = k_Directory / ("main-" + k_Level + ".o");
    const std::filesystem::path k_Program = k_Directory / ("main-" + k_Level + k_ExecutableSuffix);
    std::filesystem::remove(k_Program);
    const auto k_Wrote = Agni::TryWriteWholeFile(k_Object, k_Emitted.m_Object);
    Require(k_Wrote.has_value(), k_Wrote ? "" : k_Wrote.error());
    const auto k_LinkCmd =
        Agni::LinkCommand({k_Object.string()}, k_Program, k_Directory / ("link-" + k_Level + ".rsp"));
    Require(k_LinkCmd.has_value(), k_LinkCmd ? "" : k_LinkCmd.error());
    const auto k_Linked = Agni::TryRunProcess(*k_LinkCmd);
    Require(k_Linked.has_value(), k_Linked ? "" : k_Linked.error());
    Require(*k_Linked == 0, k_Level + " link exit " + std::to_string(*k_Linked));
    const auto k_Status = Agni::TryRunProcess({k_Program.string()});
    Require(k_Status.has_value(), k_Status ? "" : k_Status.error());
    Require(*k_Status == 42, k_Level + " program exit " + std::to_string(*k_Status) + ", want 42");
}
// 6c D-C40: the per-function section scheme follows the triple's object format. Emits a module
// with one defined function for each format, x86_64 and (H7.0b) aarch64: a Mach-O triple must not
// take the ELF `.text.<fn>` branch (fatal "segment,section" error).
void EmitEachObjectFormat(const Agni::LlvmApi& api)
{
    Require(Agni::ObjectFormatForTriple("x86_64-pc-windows-msvc") == Agni::ObjectFormat::Coff, "msvc");
    Require(Agni::ObjectFormatForTriple("x86_64-w64-windows-gnu") == Agni::ObjectFormat::Coff, "mingw");
    Require(Agni::ObjectFormatForTriple("x86_64-unknown-linux-gnu") == Agni::ObjectFormat::Elf, "linux");
    Require(Agni::ObjectFormatForTriple("x86_64-apple-darwin") == Agni::ObjectFormat::MachO, "darwin");
    Require(Agni::ObjectFormatForTriple("arm64-apple-darwin") == Agni::ObjectFormat::MachO, "arm64");
    Require(Agni::ObjectFormatForTriple("x86_64-apple-macosx14.0") == Agni::ObjectFormat::MachO, "macosx");
    Require(Agni::ObjectFormatForTriple("x86_64-pc-windows-elf") == Agni::ObjectFormat::Elf, "win elf");
    Require(Agni::ObjectFormatForTriple("x86_64-windowsx-linux-gnu") == Agni::ObjectFormat::Elf, "component match");
    struct Case
    {
        const char* m_Triple;
        std::string_view m_Magic, m_Section;
    };
    const Case k_Cases[] = {
        {"x86_64-pc-windows-msvc", std::string_view("\x64\x86", 2), ""},
        {"x86_64-unknown-linux-gnu", std::string_view("\177ELF", 4), ".text.smoke_fn"},
        {"x86_64-apple-darwin", std::string_view("\xcf\xfa\xed\xfe", 4), ""},
        // H7.0b: COFF machine 0xAA64, ELF (e_machine checked by the agni ctest), Mach-O arm64.
        {"aarch64-pc-windows-msvc", std::string_view("\x64\xaa", 2), ""},
        {"aarch64-unknown-linux-gnu", std::string_view("\177ELF", 4), ".text.smoke_fn"},
        {"arm64-apple-darwin", std::string_view("\xcf\xfa\xed\xfe", 4), ""},
        {"riscv64-unknown-linux-gnu", std::string_view("\177ELF", 4), ".text.smoke_fn"},
    };
    for (const Case& item : k_Cases)
    {
        LLVMContextRef context = api.m_LlvmContextCreate();
        LLVMModuleRef module = api.m_LlvmModuleCreateWithNameInContext("format", context);
        LLVMTypeRef i32 = api.m_LlvmInt32TypeInContext(context);
        LLVMValueRef function = api.m_LlvmAddFunction(module, "smoke_fn", api.m_LlvmFunctionType(i32, nullptr, 0, 0));
        LLVMBuilderRef builder = api.m_LlvmCreateBuilderInContext(context);
        api.m_LlvmPositionBuilderAtEnd(builder, api.m_LlvmAppendBasicBlockInContext(context, function, "entry"));
        api.m_LlvmBuildRet(builder, api.m_LlvmConstInt(i32, 7, 0));
        api.m_LlvmDisposeBuilder(builder);
        Agni::EmitOptions options{item.m_Triple, false, true};
        options.m_Cpu = std::string_view(item.m_Triple).starts_with("x86_64") ? "x86-64" : "generic";
        const Agni::EmitResult k_Emitted = Agni::EmitObject(module, options);
        api.m_LlvmDisposeModule(module);
        api.m_LlvmContextDispose(context);
        const std::string k_Label = item.m_Triple;
        Require(k_Emitted.m_Error.empty(), k_Label + " emit_object: " + k_Emitted.m_Error);
        Require(std::string_view(k_Emitted.m_Object).starts_with(item.m_Magic), k_Label + " object magic");
        Require(item.m_Section.empty() || k_Emitted.m_Object.find(item.m_Section) != std::string::npos,
                k_Label + " lacks section " + std::string(item.m_Section));
    }
}
// `--emit IN.ll OUT.o O0|O2`: parses a textual module and writes emit_object's host object.
auto EmitTool(const char* input, const char* output, std::string_view level) -> int
{
    Require(level == "O0" || level == "O2", "level must be O0 or O2");
    const Agni::LlvmApi& api = Agni::GetLlvmApi();
    LLVMMemoryBufferRef buffer = nullptr;
    char* message = nullptr;
    if (api.m_LlvmCreateMemoryBufferWithContentsOfFile(input, &buffer, &message))
    {
        const std::string k_Text = message ? message : "unknown error";
        api.m_LlvmDisposeMessage(message);
        throw std::runtime_error("cannot read " + std::string(input) + ": " + k_Text);
    }
    LLVMContextRef context = api.m_LlvmContextCreate();
    LLVMModuleRef module = nullptr;
    // Takes ownership of the buffer, success or not.
    if (api.m_LlvmParseIrInContext(context, buffer, &module, &message))
    {
        const std::string k_Text = message ? message : "unknown error";
        api.m_LlvmDisposeMessage(message);
        api.m_LlvmContextDispose(context);
        throw std::runtime_error("cannot parse " + std::string(input) + ": " + k_Text);
    }
    const Agni::EmitResult k_Emitted = Agni::EmitObject(module, {Agni::HostTarget().m_LlvmTriple, level == "O2", true});
    api.m_LlvmDisposeModule(module);
    api.m_LlvmContextDispose(context);
    Require(k_Emitted.m_Error.empty(), "emit_object: " + k_Emitted.m_Error);
    const auto k_Wrote = Agni::TryWriteWholeFile(output, k_Emitted.m_Object);
    Require(k_Wrote.has_value(), k_Wrote ? "" : k_Wrote.error());
    return 0;
}
} // namespace

auto main(int argc, char** argv) -> int
{
    try
    {
        if (argc == 5 && std::strcmp(argv[1], "--emit") == 0)
        {
            return EmitTool(argv[2], argv[3], argv[4]);
        }
        Require(argc == 1, "usage: crux-llvm-smoke [--emit IN.ll OUT.o O0|O2]");
        Require(!Agni::NativeTools::IsLlvmMapped(), "LLVM mapped before the first use");
        const Agni::LlvmApi& api = Agni::GetLlvmApi();
        Require(Agni::NativeTools::IsLlvmMapped(), "LLVM not mapped after llvm_api()");
        unsigned major = 0, minor = 0, patch = 0;
        api.m_LlvmGetVersion(&major, &minor, &patch);
        Require(major == 23, "LLVMGetVersion major " + std::to_string(major) + ", want 23");
        Require(&Agni::GetLlvmApi() == &api, "llvm_api() not a single table");
        // The context / module entry points work (and dispose) through the table.
        LLVMContextRef context = api.m_LlvmContextCreate();
        LLVMModuleRef module = api.m_LlvmModuleCreateWithNameInContext("smoke", context);
        Require(context && module, "context / module creation failed");
        api.m_LlvmDisposeModule(module);
        api.m_LlvmContextDispose(context);

        Agni::LlvmApi other;
        const auto k_Self = Agni::TryExecutablePath();
        Require(k_Self.has_value(), k_Self ? "" : k_Self.error());
        const std::filesystem::path k_Missing = k_Self->parent_path() / "missing" / "LLVM-C.dll";
        const std::string k_Error = Agni::LoadLlvmApi(k_Missing, other);
        Require(k_Error.find("cannot load") != std::string::npos, "missing library error: '" + k_Error + "'");
        Require(Agni::LoadLlvmApi({}, other).find("cannot load") != std::string::npos,
                "empty path must report cannot load");
        // Never a loader search or a working-directory lookup: a bare name and a relative path
        // are refused before any load, even when the bare name would resolve.
        const std::filesystem::path k_Configured = CRUX_LLVM_LIBRARY;
        for (const auto& relative : {k_Configured.filename(), std::filesystem::path("lib") / k_Configured.filename()})
        {
            const std::string k_Refused = Agni::LoadLlvmApi(relative, other);
            Require(k_Refused.find("not absolute") != std::string::npos,
                    "relative path " + relative.string() + ": '" + k_Refused + "'");
            Require(other.m_LlvmGetVersion == nullptr, "relative path bound a table");
        }

        // A loadable library without the table: reports the first missing symbol, unloads, and
        // leaves the table empty.
        Agni::LlvmApi foreign;
        const std::filesystem::path k_ForeignPath = NonLlvmLibrary();
        Require(k_ForeignPath.is_absolute(), "non-LLVM library path not absolute");
        const bool k_MappedBefore = Agni::IsLibraryMapped(k_ForeignPath);
        const std::string k_Lacks = Agni::LoadLlvmApi(k_ForeignPath, foreign);
        Require(k_Lacks.find("lacks LLVMGetVersion") != std::string::npos, "non-LLVM library error: '" + k_Lacks + "'");
        Require(foreign.m_LlvmGetVersion == nullptr, "table not reset after a missing symbol");
        Require(Agni::IsLibraryMapped(k_ForeignPath) == k_MappedBefore,
                "a rejected library changed the set of loaded tools");

        Require(!Agni::CheckLlvmVersion(22, 1, 0).empty(), "22.1.0 accepted");
        Require(Agni::CheckLlvmVersion(23, 1, 6).empty(), "23.1.6 refused");

        EmitLinkRun(api, false);
        EmitLinkRun(api, true);
        EmitEachObjectFormat(api);
        // A triple with no initialized target is refused before any target-machine call.
        LLVMContextRef otherContext = api.m_LlvmContextCreate();
        LLVMModuleRef otherModule = api.m_LlvmModuleCreateWithNameInContext("other", otherContext);
        const Agni::EmitResult k_Refused = Agni::EmitObject(otherModule, {"mips64-unknown-linux-gnu", false, true});
        api.m_LlvmDisposeModule(otherModule);
        api.m_LlvmContextDispose(otherContext);
        Require(k_Refused.m_Object.empty() && k_Refused.m_Error == "no LLVM target for mips64-unknown-linux-gnu",
                "unbound arch triple: '" + k_Refused.m_Error + "'");
        // H4.6 (h4-4 review): `--icf=none` follows linked sanitizer runtimes only; a set with no
        // captured runtime adds nothing (the base `--icf=safe` stays). Present exactly when a
        // runtime is linked and the base links with `--icf=safe`.
        static const char* const k_Base[] = {CRUX_LINK_ARGUMENTS nullptr};
        const bool k_SafeIcf = std::any_of(std::begin(k_Base), std::end(k_Base) - 1,
                                           [](const char* a)
                                           {
                                               return std::string_view(a) == "--icf=safe";
                                           });
        for (const std::string_view k_Set : {"", "bogus", "address", "fuzzer", "thread"})
        {
            const auto k_ExtraRes = Agni::SanitizerLinkArguments(k_Set);
            Require(k_ExtraRes.has_value(), k_ExtraRes ? "" : k_ExtraRes.error());
            const auto& extra = *k_ExtraRes;
            const bool k_IcfNone = std::ranges::find(extra, "--icf=none") != extra.end();
            const bool k_Runtime = std::ranges::any_of(extra,
                                                       [](const std::string& a)
                                                       {
                                                           return a != "--icf=none";
                                                       });
            Require(k_IcfNone == (k_Runtime && k_SafeIcf), "sanitizer set '" + std::string(k_Set) + "': --icf=none " +
                                                               (k_IcfNone ? "present" : "absent") + ", runtime " +
                                                               (k_Runtime ? "linked" : "none"));
        }
        std::puts("llvm-smoke ok");
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "llvm-smoke: %s\n", error.what());
        return 1;
    }
}
