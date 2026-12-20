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
#include "native_tools.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "platform/ToolState.hpp"
#include "target.hpp"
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

namespace {
// A real library that is not LLVM: loads fine, lacks every LLVM symbol.
std::filesystem::path non_llvm_library() {
#ifdef _WIN32
    std::wstring directory(MAX_PATH, L'\0');
    const UINT size = ::GetSystemDirectoryW(directory.data(), static_cast<UINT>(directory.size()));
    directory.resize(size);
    return std::filesystem::path(directory) / "kernel32.dll";
#else
    // libc's own absolute path, from a symbol it defines (the loader takes absolute paths only).
    // `getpid` is not a sanitizer interceptor, so it resolves to libc itself.
    Dl_info info{};
    if (::dladdr(reinterpret_cast<void*>(&::getpid), &info) == 0 || !info.dli_fname) {
        throw std::runtime_error("dladdr cannot locate libc");
    }
    return info.dli_fname;
#endif
}
void require(bool value, const std::string& message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}
// Builds `define i32 @main() { ret i32 42 }`, emits it, links it with the configured link line
// and runs it.
void emit_link_run(const Agni::LlvmApi& api, bool optimize) {
    const std::string level = optimize ? "O2" : "O0";
    LLVMContextRef context = api.m_LlvmContextCreate();
    LLVMModuleRef module = api.m_LlvmModuleCreateWithNameInContext("smoke", context);
    LLVMTypeRef i32 = api.m_LlvmInt32TypeInContext(context);
    LLVMValueRef function =
        api.m_LlvmAddFunction(module, "main", api.m_LlvmFunctionType(i32, nullptr, 0, 0));
    LLVMBuilderRef builder = api.m_LlvmCreateBuilderInContext(context);
    api.m_LlvmPositionBuilderAtEnd(builder,
                                 api.m_LlvmAppendBasicBlockInContext(context, function, "entry"));
    api.m_LlvmBuildRet(builder, api.m_LlvmConstInt(i32, 42, 0));
    api.m_LlvmDisposeBuilder(builder);
    const Agni::EmitResult emitted =
        Agni::EmitObject(module, {Agni::host_target().llvm_triple, optimize, true});
    api.m_LlvmDisposeModule(module);
    api.m_LlvmContextDispose(context);
    require(emitted.m_Error.empty(), level + " emit_object: " + emitted.m_Error);
#ifdef _WIN32
    const std::string_view magic("\x64\x86", 2); // COFF IMAGE_FILE_MACHINE_AMD64
    const char* const executable_suffix = ".exe";
#else
    const std::string_view magic("\x7f"
                                 "ELF",
                                 4);
    const char* const executable_suffix = "";
#endif
    require(std::string_view(emitted.m_Object).starts_with(magic), level + " object magic");
    const auto self = Agni::TryExecutablePath();
    require(self.has_value(), self ? "" : self.error());
    const std::filesystem::path directory = self->parent_path() / "llvm-smoke-out";
    std::filesystem::create_directories(directory);
    const std::filesystem::path object = directory / ("main-" + level + ".o");
    const std::filesystem::path program = directory / ("main-" + level + executable_suffix);
    std::filesystem::remove(program);
    const auto wrote = Agni::TryWriteWholeFile(object, emitted.m_Object);
    require(wrote.has_value(), wrote ? "" : wrote.error());
    const auto link_cmd =
        Agni::LinkCommand({object.string()}, program, directory / ("link-" + level + ".rsp"));
    require(link_cmd.has_value(), link_cmd ? "" : link_cmd.error());
    const auto linked = Agni::TryRunProcess(*link_cmd);
    require(linked.has_value(), linked ? "" : linked.error());
    require(*linked == 0, level + " link exit " + std::to_string(*linked));
    const auto status = Agni::TryRunProcess({program.string()});
    require(status.has_value(), status ? "" : status.error());
    require(*status == 42, level + " program exit " + std::to_string(*status) + ", want 42");
}
// 6c D-C40: the per-function section scheme follows the triple's object format. Emits a module
// with one defined function for each format, x86_64 and (H7.0b) aarch64: a Mach-O triple must not
// take the ELF `.text.<fn>` branch (fatal "segment,section" error).
void emit_each_object_format(const Agni::LlvmApi& api) {
    require(Agni::ObjectFormatForTriple("x86_64-pc-windows-msvc") == Agni::ObjectFormat::Coff, "msvc");
    require(Agni::ObjectFormatForTriple("x86_64-w64-windows-gnu") == Agni::ObjectFormat::Coff, "mingw");
    require(Agni::ObjectFormatForTriple("x86_64-unknown-linux-gnu") == Agni::ObjectFormat::Elf, "linux");
    require(Agni::ObjectFormatForTriple("x86_64-apple-darwin") == Agni::ObjectFormat::MachO, "darwin");
    require(Agni::ObjectFormatForTriple("arm64-apple-darwin") == Agni::ObjectFormat::MachO, "arm64");
    require(Agni::ObjectFormatForTriple("x86_64-apple-macosx14.0") == Agni::ObjectFormat::MachO, "macosx");
    require(Agni::ObjectFormatForTriple("x86_64-pc-windows-elf") == Agni::ObjectFormat::Elf, "win elf");
    require(Agni::ObjectFormatForTriple("x86_64-windowsx-linux-gnu") == Agni::ObjectFormat::Elf,
            "component match");
    struct Case {
        const char* triple;
        std::string_view magic, section;
    };
    const Case cases[] = {
        {"x86_64-pc-windows-msvc", std::string_view("\x64\x86", 2), ""},
        {"x86_64-unknown-linux-gnu", std::string_view("\177ELF", 4), ".text.smoke_fn"},
        {"x86_64-apple-darwin", std::string_view("\xcf\xfa\xed\xfe", 4), ""},
        // H7.0b: COFF machine 0xAA64, ELF (e_machine checked by the agni ctest), Mach-O arm64.
        {"aarch64-pc-windows-msvc", std::string_view("\x64\xaa", 2), ""},
        {"aarch64-unknown-linux-gnu", std::string_view("\177ELF", 4), ".text.smoke_fn"},
        {"arm64-apple-darwin", std::string_view("\xcf\xfa\xed\xfe", 4), ""},
        {"riscv64-unknown-linux-gnu", std::string_view("\177ELF", 4), ".text.smoke_fn"},
    };
    for (const Case& item : cases) {
        LLVMContextRef context = api.m_LlvmContextCreate();
        LLVMModuleRef module = api.m_LlvmModuleCreateWithNameInContext("format", context);
        LLVMTypeRef i32 = api.m_LlvmInt32TypeInContext(context);
        LLVMValueRef function =
            api.m_LlvmAddFunction(module, "smoke_fn", api.m_LlvmFunctionType(i32, nullptr, 0, 0));
        LLVMBuilderRef builder = api.m_LlvmCreateBuilderInContext(context);
        api.m_LlvmPositionBuilderAtEnd(builder,
                                     api.m_LlvmAppendBasicBlockInContext(context, function, "entry"));
        api.m_LlvmBuildRet(builder, api.m_LlvmConstInt(i32, 7, 0));
        api.m_LlvmDisposeBuilder(builder);
        Agni::EmitOptions options{item.triple, false, true};
        options.m_Cpu = std::string_view(item.triple).starts_with("x86_64") ? "x86-64" : "generic";
        const Agni::EmitResult emitted = Agni::EmitObject(module, options);
        api.m_LlvmDisposeModule(module);
        api.m_LlvmContextDispose(context);
        const std::string label = item.triple;
        require(emitted.m_Error.empty(), label + " emit_object: " + emitted.m_Error);
        require(std::string_view(emitted.m_Object).starts_with(item.magic), label + " object magic");
        require(item.section.empty() || emitted.m_Object.find(item.section) != std::string::npos,
                label + " lacks section " + std::string(item.section));
    }
}
// `--emit IN.ll OUT.o O0|O2`: parses a textual module and writes emit_object's host object.
int emit_tool(const char* input, const char* output, std::string_view level) {
    require(level == "O0" || level == "O2", "level must be O0 or O2");
    const Agni::LlvmApi& api = Agni::GetLlvmApi();
    LLVMMemoryBufferRef buffer = nullptr;
    char* message = nullptr;
    if (api.m_LlvmCreateMemoryBufferWithContentsOfFile(input, &buffer, &message)) {
        const std::string text = message ? message : "unknown error";
        api.m_LlvmDisposeMessage(message);
        throw std::runtime_error("cannot read " + std::string(input) + ": " + text);
    }
    LLVMContextRef context = api.m_LlvmContextCreate();
    LLVMModuleRef module = nullptr;
    // Takes ownership of the buffer, success or not.
    if (api.m_LlvmParseIrInContext(context, buffer, &module, &message)) {
        const std::string text = message ? message : "unknown error";
        api.m_LlvmDisposeMessage(message);
        api.m_LlvmContextDispose(context);
        throw std::runtime_error("cannot parse " + std::string(input) + ": " + text);
    }
    const Agni::EmitResult emitted =
        Agni::EmitObject(module, {Agni::host_target().llvm_triple, level == "O2", true});
    api.m_LlvmDisposeModule(module);
    api.m_LlvmContextDispose(context);
    require(emitted.m_Error.empty(), "emit_object: " + emitted.m_Error);
    const auto wrote = Agni::TryWriteWholeFile(output, emitted.m_Object);
    require(wrote.has_value(), wrote ? "" : wrote.error());
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 5 && std::strcmp(argv[1], "--emit") == 0) {
            return emit_tool(argv[2], argv[3], argv[4]);
        }
        require(argc == 1, "usage: crux-llvm-smoke [--emit IN.ll OUT.o O0|O2]");
        require(!Agni::native_tools::IsLlvmMapped(), "LLVM mapped before the first use");
        const Agni::LlvmApi& api = Agni::GetLlvmApi();
        require(Agni::native_tools::IsLlvmMapped(), "LLVM not mapped after llvm_api()");
        unsigned major = 0, minor = 0, patch = 0;
        api.m_LlvmGetVersion(&major, &minor, &patch);
        require(major == 23, "LLVMGetVersion major " + std::to_string(major) + ", want 23");
        require(&Agni::GetLlvmApi() == &api, "llvm_api() not a single table");
        // The context / module entry points work (and dispose) through the table.
        LLVMContextRef context = api.m_LlvmContextCreate();
        LLVMModuleRef module = api.m_LlvmModuleCreateWithNameInContext("smoke", context);
        require(context && module, "context / module creation failed");
        api.m_LlvmDisposeModule(module);
        api.m_LlvmContextDispose(context);

        Agni::LlvmApi other;
        const auto self = Agni::TryExecutablePath();
        require(self.has_value(), self ? "" : self.error());
        const std::filesystem::path missing =
            self->parent_path() / "missing" / "LLVM-C.dll";
        const std::string error = Agni::LoadLlvmApi(missing, other);
        require(error.find("cannot load") != std::string::npos,
                "missing library error: '" + error + "'");
        require(Agni::LoadLlvmApi({}, other).find("cannot load") != std::string::npos,
                "empty path must report cannot load");
        // Never a loader search or a working-directory lookup: a bare name and a relative path
        // are refused before any load, even when the bare name would resolve.
        const std::filesystem::path configured = CRUX_LLVM_LIBRARY;
        for (const auto& relative :
             {configured.filename(), std::filesystem::path("lib") / configured.filename()}) {
            const std::string refused = Agni::LoadLlvmApi(relative, other);
            require(refused.find("not absolute") != std::string::npos,
                    "relative path " + relative.string() + ": '" + refused + "'");
            require(other.m_LlvmGetVersion == nullptr, "relative path bound a table");
        }

        // A loadable library without the table: reports the first missing symbol, unloads, and
        // leaves the table empty.
        Agni::LlvmApi foreign;
        const std::filesystem::path foreign_path = non_llvm_library();
        require(foreign_path.is_absolute(), "non-LLVM library path not absolute");
        const bool mapped_before = Agni::IsLibraryMapped(foreign_path);
        const std::string lacks = Agni::LoadLlvmApi(foreign_path, foreign);
        require(lacks.find("lacks LLVMGetVersion") != std::string::npos,
                "non-LLVM library error: '" + lacks + "'");
        require(foreign.m_LlvmGetVersion == nullptr, "table not reset after a missing symbol");
        require(Agni::IsLibraryMapped(foreign_path) == mapped_before,
                "a rejected library changed the set of loaded tools");

        require(!Agni::CheckLlvmVersion(22, 1, 0).empty(), "22.1.0 accepted");
        require(Agni::CheckLlvmVersion(23, 1, 6).empty(), "23.1.6 refused");

        emit_link_run(api, false);
        emit_link_run(api, true);
        emit_each_object_format(api);
        // A triple with no initialized target is refused before any target-machine call.
        LLVMContextRef other_context = api.m_LlvmContextCreate();
        LLVMModuleRef other_module = api.m_LlvmModuleCreateWithNameInContext("other", other_context);
        const Agni::EmitResult refused =
            Agni::EmitObject(other_module, {"mips64-unknown-linux-gnu", false, true});
        api.m_LlvmDisposeModule(other_module);
        api.m_LlvmContextDispose(other_context);
        require(refused.m_Object.empty() &&
                    refused.m_Error == "no LLVM target for mips64-unknown-linux-gnu",
                "unbound arch triple: '" + refused.m_Error + "'");
        // H4.6 (h4-4 review): `--icf=none` follows linked sanitizer runtimes only; a set with no
        // captured runtime adds nothing (the base `--icf=safe` stays). Present exactly when a
        // runtime is linked and the base links with `--icf=safe`.
        static const char* const base[] = {CRUX_LINK_ARGUMENTS nullptr};
        const bool safe_icf = std::any_of(std::begin(base), std::end(base) - 1, [](const char* a) {
            return std::string_view(a) == "--icf=safe";
        });
        for (const std::string_view set : {"", "bogus", "address", "fuzzer", "thread"}) {
            const auto extra_res = Agni::SanitizerLinkArguments(set);
            require(extra_res.has_value(), extra_res ? "" : extra_res.error());
            const auto& extra = *extra_res;
            const bool icf_none = std::ranges::find(extra, "--icf=none") != extra.end();
            const bool runtime =
                std::ranges::any_of(extra, [](const std::string& a) { return a != "--icf=none"; });
            require(icf_none == (runtime && safe_icf),
                    "sanitizer set '" + std::string(set) + "': --icf=none " +
                        (icf_none ? "present" : "absent") + ", runtime " +
                        (runtime ? "linked" : "none"));
        }
        std::puts("llvm-smoke ok");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "llvm-smoke: %s\n", error.what());
        return 1;
    }
}
