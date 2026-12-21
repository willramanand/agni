#include "driver/OutputPlan.hpp"

#include <filesystem>
#include <string>
#include <system_error>
#include <string_view>
#include <utility>

#include "config.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/OutputGuard.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "platform/Files.hpp"
#include "source/SourceFile.hpp"
#include "Target.hpp"

namespace Agni
{
namespace Fs = std::filesystem;
// H1.5 slice 5d (D83, D516): the `--fuzz-target=<fn>` function: `fn <fn>(data:
// Slice<u8>)` in the root module, returning nothing; nullptr when there is
// none. Slice 5e (D518): `<module>::<fn>` (what `agni fuzz` passes) names the
// same function when <module> is the root module's name (`a.b` spelled `a::b`);
// another module is refused.
auto FuzzTargetFunction(const Program& program, std::string_view name) -> const Function*
{
    // In a package build the root's name carries the package id
    // (`<id>.<declared>`, modules/open_unit.cc): the declared name is what the
    // user writes.
    const auto& unit = *program.m_Units[0];
    const auto& root = unit.m_Module;
    if (const auto k_Split = name.rfind("::"); k_Split != std::string_view::npos)
    {
        std::string_view declared = root.m_Name;
        const std::string k_Prefix = unit.m_PackageId + '.';
        if (!unit.m_PackageId.empty() && declared.starts_with(k_Prefix))
        {
            declared.remove_prefix(k_Prefix.size());
        }
        std::string spelled;
        for (const char k_C : declared)
        {
            spelled += k_C == '.' ? std::string("::") : std::string(1, k_C);
        }
        if (name.substr(0, k_Split) != spelled)
        {
            return nullptr;
        }
        name = name.substr(k_Split + 2);
    }
    for (const auto& f : root.m_Functions)
    {
        // A generic fn has no body of its own to call until c4 lowers instances
        // (D115).
        if (f.m_Name != name || !f.m_Generics.empty())
        {
            continue;
        }
        const bool k_TakesBytes = f.m_Parameters.size() == 1 && f.m_Parameters[0].m_Type.Slice() &&
                                  f.m_Parameters[0].m_Type.m_Form == Type::Form::SharedReference &&
                                  f.m_Parameters[0].m_Type.m_Element->m_Element &&
                                  f.m_Parameters[0].m_Type.m_Element->m_Element->m_Form == Type::Form::Named &&
                                  f.m_Parameters[0].m_Type.m_Element->m_Element->m_Name == "u8";
        return k_TakesBytes && f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name == "void" ? &f : nullptr;
    }
    return nullptr;
}
// Takes an LLVM-allocated message (LLVMDisposeMessage).

auto PrepareBuildOutput(FileSession& session, const FilePlan& filePlan, const BuildIdentity& buildIdentity,
                        const Program& program, OutputGuard& outputGuard) -> bool
{
    auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    const auto k_Fail = [&](std::string code, std::string message) -> bool
    {
        RecordFailure(source, Diagnostic{std::move(code), std::move(message), {0, 0}, source.Locate({0, 0})});
        return false;
    };
    const auto k_StateRoot = Fs::path(".agni");
    if (fileRequest.m_EmitObj && fileRequest.m_Output.empty())
    {
        // D919: a directory of objects, one per CGU, beside the default
        // executables.
        fileRequest.m_Output =
            k_StateRoot / "build" / (program.m_Units[0]->m_Module.m_Name + "-" + fileRequest.m_Target + "-obj");
        if (auto ok = TryRequireNoLinks({}, fileRequest.m_Output.parent_path(), "build output directory"); !ok)
        {
            return k_Fail("E9000", ok.error());
        }
    }
    if (fileRequest.m_Output.empty() && filePlan.m_Library)
    {
        // RF2.a1: `<name>.dll` / `<name>.lib` on Windows, `lib<name>.so` /
        // `lib<name>.a`.
        const bool k_Windows = std::string_view(filePlan.m_Selected->m_Os) == "windows";
        const bool k_Shared = fileRequest.m_LibraryKind == "shared" || fileRequest.m_LibraryKind == "reloadable";
        fileRequest.m_Output = k_StateRoot / "build" /
                               ((k_Windows ? "" : "lib") + program.m_Units[0]->m_Module.m_Name +
                                (k_Windows ? (k_Shared ? ".dll" : ".lib") : (k_Shared ? ".so" : ".a")));
        if (auto ok = TryRequireNoLinks({}, fileRequest.m_Output.parent_path(), "build output directory"); !ok)
        {
            return k_Fail("E9000", ok.error());
        }
    }
    if (fileRequest.m_Output.empty())
    {
        fileRequest.m_Output = k_StateRoot / "build" /
                               (program.m_Units[0]->m_Module.m_Name +
#ifdef _WIN32
                                ".exe"
#else
                                ""
#endif
                               );
        // The working directory may be an untrusted checkout: a planted `.agni`
        // link must not redirect the output, its lock or staged link products
        // elsewhere.
        if (auto ok = TryRequireNoLinks({}, fileRequest.m_Output.parent_path(), "build output directory"); !ok)
        {
            return k_Fail("E9000", ok.error());
        }
    }
    std::error_code outEc;
    const auto k_AbsOut = Fs::absolute(fileRequest.m_Output, outEc);
    fileRequest.m_Output = (outEc ? fileRequest.m_Output : k_AbsOut).lexically_normal();
    if (outputGuard.Protects(fileRequest.m_Output))
    {
        return k_Fail("E0005", "output must not overwrite an input source");
    }
    if (!fileRequest.m_TimingsPath.empty() && SamePath(fileRequest.m_Output, fileRequest.m_TimingsPath))
    {
        return k_Fail("E0005", "executable and timings destinations must differ");
    }
    if (!fileRequest.m_EmitDepsPath.empty() && SamePath(fileRequest.m_Output, fileRequest.m_EmitDepsPath))
    {
        return k_Fail("E0005", "executable and depfile destinations must differ");
    }
    if (!fileRequest.m_Output.parent_path().empty())
    {
        std::error_code dirEc;
        Fs::create_directories(fileRequest.m_Output.parent_path(), dirEc);
        if (dirEc)
        {
            return k_Fail("E9000", "cannot create output directory " + fileRequest.m_Output.parent_path().string() +
                                       ": " + dirEc.message());
        }
    }
    // Reported here, after the frontend and the output checks, as before the fast
    // path existed: the probes above only set the flags (a missing one also
    // disables the fast path, whose key would not match anyway).
    if (buildIdentity.m_LlvmMissing)
    {
        return k_Fail("E9000", "configured LLVM library is missing; reconfigure Agni with "
                               "LLVM " CRUX_LLVM_VERSION " or set AGNI_LLVM_LIBRARY to an absolute path");
    }
    if (buildIdentity.m_LinkerMissing && !fileRequest.m_EmitObj)
    {
        return k_Fail("E9000", "configured linker is missing; reconfigure the compiler or set "
                               "AGNI_LLD and AGNI_CLANG to absolute paths");
    }
    if (filePlan.m_Fuzzer && !FuzzTargetFunction(program, fileRequest.m_FuzzTarget))
    {
        // D83: the shim passes libFuzzer's bytes as one shared view and ignores no
        // result.
        return k_Fail("E0005", "--fuzz-target names no `fn " + fileRequest.m_FuzzTarget +
                                   "(data: Slice<u8>)` in the root module");
    }
    return true;
}
} // namespace Agni
